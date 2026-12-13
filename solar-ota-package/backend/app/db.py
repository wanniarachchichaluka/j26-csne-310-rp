"""SQLite storage: schema, additive migration, and ingest/read helpers.

Tables (see README for the full description):
  commands      one row per command sent (used from Step 3 onward)
  device_state  one row per device; overwritten by each /state message
  device_link   one row per device; latest /status and latest /hb
  events        append-only log of received ack / event / status messages

Timestamps are UNIX seconds (UTC) from the backend clock.

The MQTT thread and the FastAPI threads both use SQLite, so each call opens
its own short-lived connection (connections are not shared across threads).
WAL mode lets readers and the single writer work at the same time.

Migrations are ADDITIVE ONLY: new tables / new nullable columns. Existing
tables, columns and rows are never dropped or rewritten.
"""
import json
import logging
import os
import sqlite3
from contextlib import contextmanager
from typing import Any, Dict, Iterator, List, Optional

from .config import settings

log = logging.getLogger(__name__)

SCHEMA = """
CREATE TABLE IF NOT EXISTS commands (
    id                INTEGER PRIMARY KEY AUTOINCREMENT,
    command_id        TEXT    NOT NULL UNIQUE,
    device_id         TEXT    NOT NULL,
    desired_state     TEXT    NOT NULL CHECK (desired_state IN ('ON','OFF')),
    issued_at         INTEGER NOT NULL,          -- UTC seconds, sent to device
    expires_at        INTEGER NOT NULL,          -- UTC seconds, sent to device
    status            TEXT    NOT NULL,          -- CREATED, PUBLISHED, PUBLISH_FAILED,
                                                 -- ACKNOWLEDGED, REJECTED, EXECUTED,
                                                 -- CONFIRMED, FAILED
    created_at        REAL    NOT NULL,          -- REST request received
    published_at      REAL,                      -- local MQTT publish call succeeded
    puback_at         REAL,                      -- broker QoS 1 PUBACK received
    acked_at          REAL,                      -- device ACK received
    executed_at       REAL,                      -- device EXECUTED event received
    confirmed_at      REAL,                      -- device CONFIRMED event received
    failed_at         REAL,                      -- device FAILED event received
    failure_reason    TEXT,                      -- device-reported reason
    updated_at        REAL    NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_commands_device_created
    ON commands (device_id, created_at DESC);

CREATE TABLE IF NOT EXISTS device_state (
    device_id         TEXT    PRIMARY KEY,
    raw_json          TEXT    NOT NULL,          -- latest /state payload, verbatim
    actual_state      TEXT,
    desired_state     TEXT,
    last_command_id   TEXT,
    last_result       TEXT,
    boot_count        INTEGER,
    reset_reason      TEXT,
    uptime_s          INTEGER,
    csq               INTEGER,
    rssi_dbm          INTEGER,
    received_at       REAL    NOT NULL,          -- backend clock, UTC seconds
    -- Step 1 columns below are NOT used (see device_link). Kept so that no
    -- existing database is altered destructively.
    mqtt_status       TEXT,
    mqtt_status_at    REAL,
    last_hb_json      TEXT,
    last_hb_at        REAL
);

CREATE TABLE IF NOT EXISTS events (
    id                INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id         TEXT    NOT NULL,
    command_id        TEXT,                      -- NULL when not applicable
    topic             TEXT    NOT NULL,
    event_type        TEXT,                      -- ack / event / status, or <type>_invalid
    payload           TEXT    NOT NULL,          -- raw payload, verbatim
    received_at       REAL    NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_events_device_received
    ON events (device_id, received_at DESC);
CREATE INDEX IF NOT EXISTS idx_events_command
    ON events (command_id);

-- OTA (firmware update) jobs. Separate from commands: a job is not a switching command.
-- Same lifecycle names as commands so the device's ack/event contract is unchanged.
CREATE TABLE IF NOT EXISTS ota_jobs (
    id                INTEGER PRIMARY KEY AUTOINCREMENT,
    command_id        TEXT    NOT NULL UNIQUE,   -- 'ota-' + 8 hex
    device_id         TEXT    NOT NULL,
    firmware_id       TEXT    NOT NULL,
    version           TEXT,                      -- version label given at upload
    size              INTEGER NOT NULL,
    sha256            TEXT    NOT NULL,
    issued_at         INTEGER NOT NULL,
    expires_at        INTEGER NOT NULL,
    status            TEXT    NOT NULL,          -- CREATED, PUBLISHED, PUBLISH_FAILED,
                                                 -- ACKNOWLEDGED, EXECUTED, CONFIRMED, FAILED
    created_at        REAL    NOT NULL,
    published_at      REAL,
    acked_at          REAL,
    executed_at       REAL,                      -- image downloaded, verified, boot slot set
    confirmed_at      REAL,                      -- NEW image running and healthy
    failed_at         REAL,
    failure_reason    TEXT,
    last_device_json  TEXT,                      -- latest ack/event payload from the device, verbatim
    downloaded_at     REAL,                      -- first time the image URL was fetched
    download_bytes    INTEGER,                   -- bytes served on the latest fetch
    payload           TEXT,                      -- exact JSON published to /cmd
    updated_at        REAL    NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_ota_jobs_device_created
    ON ota_jobs (device_id, created_at DESC);

-- Step 2: latest broker-level status and heartbeat. Separate from device_state
-- because /status or /hb can arrive before the first /state message.
CREATE TABLE IF NOT EXISTS device_link (
    device_id             TEXT PRIMARY KEY,
    mqtt_status           TEXT,                  -- 'online' / 'offline' (plain text on /status)
    mqtt_status_at        REAL,                  -- backend receive time
    mqtt_status_retained  INTEGER,               -- 1 if delivered as a retained message
    last_hb_json          TEXT,                  -- latest /hb payload, verbatim
    last_hb_at            REAL,
    last_hb_retained      INTEGER
);
"""

# (table, column, declaration) added after Step 1. Constants only - never user input.
ADDITIVE_COLUMNS = [
    ("events", "retained", "INTEGER"),          # MQTT retain flag of the received message
    ("events", "qos", "INTEGER"),               # QoS of the received message
    ("device_state", "retained", "INTEGER"),    # 1 = latest state was a retained delivery
    # Step 3: command audit and broker PUBACK details
    ("commands", "payload", "TEXT"),            # exact JSON text published to /cmd
    ("commands", "puback_reason", "TEXT"),      # broker PUBACK reason text, or why none arrived
    ("commands", "puback_code", "INTEGER"),     # broker PUBACK reason code (0 = Success)
    # Step 4: device-reported result details
    ("commands", "actual_state", "TEXT"),       # actual_state reported in the latest EXECUTED/CONFIRMED/FAILED
    ("commands", "failure_reason", "TEXT"),     # present in the Step 1 schema; re-checked for old DBs
]


@contextmanager
def get_conn() -> Iterator[sqlite3.Connection]:
    """Open a short-lived connection; commit on success, roll back on error."""
    conn = sqlite3.connect(settings.db_path, timeout=10)
    conn.row_factory = sqlite3.Row
    try:
        yield conn
        conn.commit()
    except Exception:
        conn.rollback()
        raise
    finally:
        conn.close()


def _add_column_if_missing(conn: sqlite3.Connection, table: str, column: str, decl: str) -> None:
    existing = {row["name"] for row in conn.execute(f"PRAGMA table_info({table})")}
    if column not in existing:
        conn.execute(f"ALTER TABLE {table} ADD COLUMN {column} {decl}")
        log.info("Database migration: added %s.%s", table, column)


def init_db() -> None:
    """Create the database file, folder and tables if missing, then migrate."""
    folder = os.path.dirname(os.path.abspath(settings.db_path))
    os.makedirs(folder, exist_ok=True)
    with get_conn() as conn:
        conn.execute("PRAGMA journal_mode=WAL")
        conn.executescript(SCHEMA)
        for table, column, decl in ADDITIVE_COLUMNS:
            _add_column_if_missing(conn, table, column, decl)
    log.info("Database ready at %s", os.path.abspath(settings.db_path))


def db_ok() -> bool:
    """Used by /api/health: True if a trivial query succeeds."""
    try:
        with get_conn() as conn:
            conn.execute("SELECT 1").fetchone()
        return True
    except Exception:
        log.exception("Database health check failed")
        return False


# ---------------------------------------------------------------------------
# Value coercion: device payload fields can be null or unexpected types.
# ---------------------------------------------------------------------------
def _as_str(value: Any) -> Optional[str]:
    return value if isinstance(value, str) else None


def _as_int(value: Any) -> Optional[int]:
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, float) and value.is_integer():
        return int(value)
    return None


# ---------------------------------------------------------------------------
# Ingest (called from the MQTT thread)
# ---------------------------------------------------------------------------
def insert_event(
    device_id: str,
    command_id: Optional[str],
    topic: str,
    event_type: str,
    payload: str,
    received_at: float,
    retained: bool,
    qos: int,
) -> None:
    """Append one received message to the events table."""
    with get_conn() as conn:
        conn.execute(
            "INSERT INTO events (device_id, command_id, topic, event_type, payload,"
            " received_at, retained, qos) VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
            (device_id, command_id, topic, event_type, payload,
             received_at, 1 if retained else 0, qos),
        )


def upsert_state(
    device_id: str, raw: str, obj: Dict[str, Any], received_at: float, retained: bool
) -> bool:
    """Store the latest /state. Returns False if the row was left unchanged.

    A retained delivery whose payload is identical to the stored one (typical
    after a reconnect re-subscribe) is ignored, so that a state we already saw
    live is not relabelled as "retained".
    """
    with get_conn() as conn:
        if retained:
            row = conn.execute(
                "SELECT raw_json FROM device_state WHERE device_id = ?", (device_id,)
            ).fetchone()
            if row is not None and row["raw_json"] == raw:
                return False
        conn.execute(
            """
            INSERT INTO device_state (device_id, raw_json, actual_state, desired_state,
                last_command_id, last_result, boot_count, reset_reason, uptime_s,
                csq, rssi_dbm, received_at, retained)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(device_id) DO UPDATE SET
                raw_json=excluded.raw_json, actual_state=excluded.actual_state,
                desired_state=excluded.desired_state,
                last_command_id=excluded.last_command_id,
                last_result=excluded.last_result, boot_count=excluded.boot_count,
                reset_reason=excluded.reset_reason, uptime_s=excluded.uptime_s,
                csq=excluded.csq, rssi_dbm=excluded.rssi_dbm,
                received_at=excluded.received_at, retained=excluded.retained
            """,
            (
                device_id, raw,
                _as_str(obj.get("actual_state")), _as_str(obj.get("desired_state")),
                _as_str(obj.get("last_command_id")), _as_str(obj.get("last_result")),
                _as_int(obj.get("boot_count")), _as_str(obj.get("reset_reason")),
                _as_int(obj.get("uptime_s")), _as_int(obj.get("csq")),
                _as_int(obj.get("rssi_dbm")),
                received_at, 1 if retained else 0,
            ),
        )
    return True


def upsert_status(device_id: str, status: str, received_at: float, retained: bool) -> bool:
    """Store the latest /status value ('online' / 'offline').

    Returns False if nothing changed: a retained delivery of the value we
    already hold (every reconnect re-delivers it) is ignored.
    """
    with get_conn() as conn:
        if retained:
            row = conn.execute(
                "SELECT mqtt_status FROM device_link WHERE device_id = ?", (device_id,)
            ).fetchone()
            if row is not None and row["mqtt_status"] == status:
                return False
        conn.execute(
            """
            INSERT INTO device_link (device_id, mqtt_status, mqtt_status_at, mqtt_status_retained)
            VALUES (?, ?, ?, ?)
            ON CONFLICT(device_id) DO UPDATE SET
                mqtt_status=excluded.mqtt_status,
                mqtt_status_at=excluded.mqtt_status_at,
                mqtt_status_retained=excluded.mqtt_status_retained
            """,
            (device_id, status, received_at, 1 if retained else 0),
        )
    return True


def upsert_heartbeat(device_id: str, raw: str, received_at: float, retained: bool) -> None:
    """Store the latest /hb payload (verbatim)."""
    with get_conn() as conn:
        conn.execute(
            """
            INSERT INTO device_link (device_id, last_hb_json, last_hb_at, last_hb_retained)
            VALUES (?, ?, ?, ?)
            ON CONFLICT(device_id) DO UPDATE SET
                last_hb_json=excluded.last_hb_json,
                last_hb_at=excluded.last_hb_at,
                last_hb_retained=excluded.last_hb_retained
            """,
            (device_id, raw, received_at, 1 if retained else 0),
        )


# ---------------------------------------------------------------------------
# Commands (Step 3)
#
# Status only moves FORWARD. Every UPDATE below is conditional, so a late
# PUBACK can never overwrite a status that came from the device (Step 4).
#   CREATED         row inserted, nothing published yet
#   PUBLISHED       handed to this backend's MQTT client (NOT sent/confirmed)
#   PUBLISH_FAILED  never published, or the broker refused it
# failure_reason holds the BACKEND-side reason for PUBLISH_FAILED, or the
# device's own "reason" field for FAILED (Step 4).
# ---------------------------------------------------------------------------
def insert_command(
    command_id: str,
    device_id: str,
    desired_state: str,
    issued_at: int,
    expires_at: int,
    payload: str,
    created_at: float,
) -> None:
    """Insert a new command as CREATED. Raises sqlite3.IntegrityError if the ID exists."""
    with get_conn() as conn:
        conn.execute(
            "INSERT INTO commands (command_id, device_id, desired_state, issued_at,"
            " expires_at, status, created_at, updated_at, payload)"
            " VALUES (?, ?, ?, ?, ?, 'CREATED', ?, ?, ?)",
            (command_id, device_id, desired_state, issued_at, expires_at,
             created_at, created_at, payload),
        )


def mark_command_published(command_id: str, published_at: float) -> None:
    """CREATED -> PUBLISHED (local publish call succeeded). No-op from any other status."""
    with get_conn() as conn:
        conn.execute(
            "UPDATE commands SET status='PUBLISHED', published_at=?, updated_at=?"
            " WHERE command_id=? AND status='CREATED'",
            (published_at, published_at, command_id),
        )


def mark_command_publish_failed(command_id: str, reason: str, at: float) -> None:
    """Record that the command was never published (e.g. MQTT not connected)."""
    with get_conn() as conn:
        conn.execute(
            "UPDATE commands SET status='PUBLISH_FAILED', failure_reason=?, updated_at=?"
            " WHERE command_id=? AND status IN ('CREATED','PUBLISHED')",
            (reason, at, command_id),
        )


def record_puback(command_id: str, at: float, reason_text: str, reason_code: int,
                  failed: bool) -> None:
    """Record the broker's PUBACK. This only says the BROKER accepted (or refused)
    the publish; it says nothing about the ESP32.

    A failure reason code (>= 0x80, e.g. 0x87 'Not authorized') moves the command
    to PUBLISH_FAILED, but only if no later status has been recorded.
    """
    failed_flag = 1 if failed else 0
    with get_conn() as conn:
        conn.execute(
            """
            UPDATE commands SET
                puback_at=?, puback_reason=?, puback_code=?, updated_at=?,
                status = CASE WHEN ? = 1 AND status IN ('CREATED','PUBLISHED')
                              THEN 'PUBLISH_FAILED' ELSE status END,
                failure_reason = CASE WHEN ? = 1 AND status IN ('CREATED','PUBLISHED')
                              THEN 'broker refused publish: ' || ? ELSE failure_reason END
            WHERE command_id=?
            """,
            (at, reason_text, reason_code, at, failed_flag, failed_flag, reason_text, command_id),
        )


def record_puback_lost(command_id: str, at: float, why: str) -> None:
    """The connection dropped before a PUBACK arrived and the message was dropped
    (never resent). Status stays as is: whether the broker got it is UNKNOWN."""
    with get_conn() as conn:
        conn.execute(
            "UPDATE commands SET puback_reason=?, updated_at=?"
            " WHERE command_id=? AND puback_at IS NULL",
            (why, at, command_id),
        )


# ---------------------------------------------------------------------------
# Device ACK / EVENT -> command lifecycle (Step 4)
#
# Forward-only. Rank of each status; FAILED and CONFIRMED are final and
# mutually exclusive (whichever arrives first wins; the other stays in events).
# ACK/EXECUTED/CONFIRMED timestamps are recorded the first time they are seen
# even when they arrive out of order (e.g. ACK after EXECUTED) without moving
# the status backward. Duplicates are idempotent.
# ---------------------------------------------------------------------------
_RANK = {"CREATED": 0, "PUBLISH_FAILED": 0, "PUBLISHED": 1, "ACKNOWLEDGED": 2,
         "EXECUTED": 3, "CONFIRMED": 4, "FAILED": 4}
_FINAL = ("CONFIRMED", "FAILED")
_STAGE_COL = {"ACKNOWLEDGED": "acked_at", "EXECUTED": "executed_at",
              "CONFIRMED": "confirmed_at", "FAILED": "failed_at"}


def apply_device_message(
    command_id: str,
    device_id: str,
    device_status: str,
    at: float,
    reason: Optional[str] = None,
    actual_state: Optional[str] = None,
) -> str:
    """Apply one validated device ACK/EVENT to its command.

    device_status is one of ACKNOWLEDGED, EXECUTED, CONFIRMED, FAILED.
    Returns one of: applied, duplicate, out_of_order_recorded, ignored_final,
    unknown_command, device_mismatch.
    """
    if device_status not in _STAGE_COL:
        return "ignored_status"
    col = _STAGE_COL[device_status]
    conn = sqlite3.connect(settings.db_path, timeout=10)
    conn.row_factory = sqlite3.Row
    try:
        conn.execute("BEGIN IMMEDIATE")
        row = conn.execute("SELECT * FROM commands WHERE command_id=?", (command_id,)).fetchone()
        if row is None:
            conn.rollback()
            return "unknown_command"
        if row["device_id"] != device_id:
            conn.rollback()
            return "device_mismatch"
        cur = row["status"]
        if device_status == "FAILED" and cur == "CONFIRMED":
            conn.rollback()
            return "ignored_final"
        if device_status == "CONFIRMED" and cur == "FAILED":
            conn.rollback()
            return "ignored_final"
        already = row[col] is not None
        advance = _RANK[device_status] > _RANK[cur] and cur not in _FINAL
        if already and not advance:
            conn.rollback()
            return "duplicate"
        sets, args = [], []
        if not already:
            sets.append(f"{col}=?"); args.append(at)
        if advance:
            sets.append("status=?"); args.append(device_status)
        if device_status == "FAILED":
            sets.append("failure_reason=?"); args.append(reason or "device reported FAILED without a reason")
        if actual_state is not None and device_status in ("EXECUTED", "CONFIRMED", "FAILED"):
            sets.append("actual_state=?"); args.append(actual_state)
        sets.append("updated_at=?"); args.append(at)
        args.append(command_id)
        conn.execute(f"UPDATE commands SET {', '.join(sets)} WHERE command_id=?", args)
        conn.commit()
        return "applied" if advance else "out_of_order_recorded"
    except Exception:
        conn.rollback()
        raise
    finally:
        conn.close()


def latest_command_reported_actual(device_id: str) -> Optional[Dict[str, Any]]:
    """Most recent actual_state the device reported in an EXECUTED/CONFIRMED/FAILED
    event (these carry the device's own read-back). /state is only published every
    ~30 s, so this is how the dashboard learns the result sooner."""
    with get_conn() as conn:
        row = conn.execute(
            "SELECT command_id, actual_state,"
            " MAX(COALESCE(confirmed_at,0), COALESCE(failed_at,0), COALESCE(executed_at,0)) AS at"
            " FROM commands WHERE device_id=? AND actual_state IS NOT NULL"
            " ORDER BY at DESC LIMIT 1", (device_id,)).fetchone()
    return dict(row) if row and row["at"] else None


def list_commands(device_id: str, limit: int) -> List[Dict[str, Any]]:
    with get_conn() as conn:
        rows = conn.execute(
            "SELECT * FROM commands WHERE device_id=? ORDER BY created_at DESC, id DESC LIMIT ?",
            (device_id, limit)).fetchall()
    return [dict(r) for r in rows]


def list_events(device_id: str, limit: int, event_type: Optional[str] = None) -> List[Dict[str, Any]]:
    q = "SELECT * FROM events WHERE device_id=?"
    args: List[Any] = [device_id]
    if event_type:
        q += " AND event_type=?"; args.append(event_type)
    q += " ORDER BY received_at DESC, id DESC LIMIT ?"
    args.append(limit)
    with get_conn() as conn:
        rows = conn.execute(q, args).fetchall()
    return [dict(r) for r in rows]


def get_command(command_id: str) -> Optional[Dict[str, Any]]:
    with get_conn() as conn:
        row = conn.execute(
            "SELECT * FROM commands WHERE command_id = ?", (command_id,)
        ).fetchone()
    return dict(row) if row else None


# ---------------------------------------------------------------------------
# Read (called from FastAPI)
# ---------------------------------------------------------------------------
def get_device_snapshot(device_id: str) -> Dict[str, Optional[Dict[str, Any]]]:
    """Latest stored state row and link row for a device (either may be None)."""
    with get_conn() as conn:
        state = conn.execute(
            "SELECT * FROM device_state WHERE device_id = ?", (device_id,)
        ).fetchone()
        link = conn.execute(
            "SELECT * FROM device_link WHERE device_id = ?", (device_id,)
        ).fetchone()
    return {
        "state": dict(state) if state else None,
        "link": dict(link) if link else None,
    }


def parse_json_or_none(text: Optional[str]) -> Optional[Any]:
    if text is None:
        return None
    try:
        return json.loads(text)
    except ValueError:
        return None


# ---------------------------------------------------------------------------
# OTA jobs
# ---------------------------------------------------------------------------
_OTA_RANK = {"CREATED": 0, "PUBLISHED": 1, "ACKNOWLEDGED": 2, "EXECUTED": 3,
             "CONFIRMED": 4, "FAILED": 4}
_OTA_COL = {"ACKNOWLEDGED": "acked_at", "EXECUTED": "executed_at",
            "CONFIRMED": "confirmed_at", "FAILED": "failed_at"}


def insert_ota_job(job: Dict[str, Any], payload: str, created_at: float) -> None:
    """Insert a new OTA job as CREATED. Raises sqlite3.IntegrityError if the ID exists."""
    with get_conn() as conn:
        conn.execute(
            "INSERT INTO ota_jobs (command_id, device_id, firmware_id, version, size, sha256,"
            " issued_at, expires_at, status, created_at, updated_at, payload)"
            " VALUES (?, ?, ?, ?, ?, ?, ?, ?, 'CREATED', ?, ?, ?)",
            (job["command_id"], job["device_id"], job["firmware_id"], job.get("version"),
             job["size"], job["sha256"], job["issued_at"], job["expires_at"],
             created_at, created_at, payload),
        )


def mark_ota_published(command_id: str, at: float) -> None:
    with get_conn() as conn:
        conn.execute(
            "UPDATE ota_jobs SET status='PUBLISHED', published_at=?, updated_at=?"
            " WHERE command_id=? AND status='CREATED'", (at, at, command_id))


def mark_ota_publish_failed(command_id: str, reason: str, at: float) -> None:
    with get_conn() as conn:
        conn.execute(
            "UPDATE ota_jobs SET status='PUBLISH_FAILED', failure_reason=?, updated_at=?"
            " WHERE command_id=? AND status IN ('CREATED','PUBLISHED')", (reason, at, command_id))


def record_ota_download(command_id: str, at: float, nbytes: int) -> None:
    with get_conn() as conn:
        conn.execute(
            "UPDATE ota_jobs SET downloaded_at=COALESCE(downloaded_at, ?), download_bytes=?,"
            " updated_at=? WHERE command_id=?", (at, nbytes, at, command_id))


def get_ota_job(command_id: str) -> Optional[Dict[str, Any]]:
    with get_conn() as conn:
        row = conn.execute("SELECT * FROM ota_jobs WHERE command_id=?", (command_id,)).fetchone()
    return dict(row) if row else None


def list_ota_jobs(device_id: str, limit: int = 20) -> List[Dict[str, Any]]:
    with get_conn() as conn:
        rows = conn.execute(
            "SELECT * FROM ota_jobs WHERE device_id=? ORDER BY created_at DESC LIMIT ?",
            (device_id, limit)).fetchall()
    return [dict(r) for r in rows]


def active_ota_job(device_id: str, now_epoch: float) -> Optional[Dict[str, Any]]:
    """A job that is still in flight (published, not final, not past its expiry + grace)."""
    with get_conn() as conn:
        row = conn.execute(
            "SELECT * FROM ota_jobs WHERE device_id=? AND status IN"
            " ('PUBLISHED','ACKNOWLEDGED','EXECUTED') AND expires_at + 900 > ?"
            " ORDER BY created_at DESC LIMIT 1", (device_id, now_epoch)).fetchone()
    return dict(row) if row else None


def apply_ota_message(command_id: str, device_id: str, device_status: str, at: float,
                      reason: Optional[str] = None, raw_json: Optional[str] = None) -> str:
    """Apply one device ACK/EVENT to its OTA job (same rules as apply_device_message).

    Returns: applied, duplicate, out_of_order_recorded, ignored_final, unknown_job,
    device_mismatch or ignored_status.
    """
    if device_status not in _OTA_COL:
        return "ignored_status"
    col = _OTA_COL[device_status]
    conn = sqlite3.connect(settings.db_path, timeout=10)
    conn.row_factory = sqlite3.Row
    try:
        conn.execute("BEGIN IMMEDIATE")
        row = conn.execute("SELECT * FROM ota_jobs WHERE command_id=?", (command_id,)).fetchone()
        if row is None:
            conn.rollback()
            return "unknown_job"
        if row["device_id"] != device_id:
            conn.rollback()
            return "device_mismatch"
        cur = row["status"]
        if (device_status == "FAILED" and cur == "CONFIRMED") or \
           (device_status == "CONFIRMED" and cur == "FAILED"):
            conn.rollback()
            return "ignored_final"
        already = row[col] is not None
        advance = _OTA_RANK[device_status] > _OTA_RANK.get(cur, 0) and cur not in ("CONFIRMED", "FAILED")
        if already and not advance:
            conn.rollback()
            return "duplicate"
        sets, args = [], []
        if not already:
            sets.append(f"{col}=?"); args.append(at)
        if advance:
            sets.append("status=?"); args.append(device_status)
        if device_status == "FAILED":
            sets.append("failure_reason=?"); args.append(reason or "device reported FAILED without a reason")
        if raw_json is not None:
            sets.append("last_device_json=?"); args.append(raw_json)
        sets.append("updated_at=?"); args.append(at)
        args.append(command_id)
        conn.execute(f"UPDATE ota_jobs SET {', '.join(sets)} WHERE command_id=?", args)
        conn.commit()
        return "applied" if advance else "out_of_order_recorded"
    except Exception:
        conn.rollback()
        raise
    finally:
        conn.close()
