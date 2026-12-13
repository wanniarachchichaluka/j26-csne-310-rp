"""FastAPI application entry point.

Phase 1: SQLite + MQTT ingestion + REST command creation/publishing (kill-switch
protected) + ACK/EVENT lifecycle processing + command history + browser dashboard.

Run with a SINGLE worker (no --workers N): each worker would open its own MQTT
connection with the same client ID and the broker would disconnect them in turn.
"""
import hashlib
import hmac
import logging
import os
import secrets
import sqlite3
import time
from collections import defaultdict, deque
from contextlib import asynccontextmanager
from datetime import datetime, timezone
from typing import Any, Dict, List, Literal, Optional

from fastapi import Depends, FastAPI, Header, HTTPException, Query, Request, Response
from fastapi.responses import FileResponse, JSONResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel, ConfigDict

from . import commands, db, ota
from .config import configure_logging, settings
from .mqtt_service import PUBACK_NO_MATCHING_SUBSCRIBERS, mqtt_service

configure_logging()
log = logging.getLogger(__name__)

# How long the POST waits for the broker's PUBACK so the response can show it.
# If it does not arrive in time the request still returns; the PUBACK is
# recorded whenever it arrives.
PUBACK_WAIT_SECONDS = 2.0

STAGE_NOTE = (
    "PUBLISHED means only that this backend's MQTT client accepted the message. "
    "broker_puback means the BROKER accepted it. Neither means the ESP32 received or "
    "executed the command: only device_ack / device_executed / device_confirmed do."
)


@asynccontextmanager
async def lifespan(app: FastAPI):
    db.init_db()
    log.info(
        "Backend starting for device %s (topic base %s)",
        settings.device_id,
        settings.device_topic,
    )
    if not settings.api_key or settings.api_key == "CHANGE_ME":
        log.warning("API_KEY is not set; protected endpoints will refuse requests "
                    "until it is set in .env")
    if settings.command_publish_enabled:
        log.warning("COMMAND PUBLISHING IS ENABLED: POST /commands will publish to '%s' "
                    "(QoS 1, not retained). Check that this is the intended device.",
                    mqtt_service.command_topic())
    else:
        log.info("Command publishing is DISABLED (COMMAND_PUBLISH_ENABLED=false): "
                 "POST /commands only returns a preview; nothing is published or stored.")
    mqtt_service.start()
    yield
    mqtt_service.stop()
    log.info("Backend stopped")


app = FastAPI(title="Solar Disconnect Backend", version="1.0.0", lifespan=lifespan)


SESSION_COOKIE = "solar_session"


def _session_key() -> bytes:
    """Key for signing session cookies, derived from secrets already in .env."""
    return hashlib.sha256(
        f"solar-session|{settings.api_key}|{settings.dashboard_password}".encode("utf-8")
    ).digest()


def _make_session_token(now: Optional[float] = None) -> str:
    expiry = int((now or time.time()) + settings.session_ttl_seconds)
    sig = hmac.new(_session_key(), str(expiry).encode(), hashlib.sha256).hexdigest()
    return f"{expiry}.{sig}"


def _session_valid(token: Optional[str]) -> bool:
    if not token or "." not in token or not settings.dashboard_password:
        return False
    expiry_s, sig = token.split(".", 1)
    if not expiry_s.isdigit() or int(expiry_s) < time.time():
        return False
    good = hmac.new(_session_key(), expiry_s.encode(), hashlib.sha256).hexdigest()
    return hmac.compare_digest(sig, good)


def require_api_key(request: Request, x_api_key: Optional[str] = Header(default=None)) -> None:
    """Authenticate a request by EITHER:
      * the X-API-Key header (scripts / curl / tools), or
      * a signed, HttpOnly session cookie obtained from POST /api/auth/login
        (the browser dashboard). The permanent API key is never sent to the browser.
    Fails closed: if the server has no API key configured it refuses everything.
    """
    configured = settings.api_key
    if not configured or configured == "CHANGE_ME":
        raise HTTPException(status_code=503, detail="API key is not configured on the server")
    if x_api_key:
        if secrets.compare_digest(x_api_key.encode("utf-8"), configured.encode("utf-8")):
            return
        raise HTTPException(status_code=401, detail="Invalid or missing API key")
    if _session_valid(request.cookies.get(SESSION_COOKIE)):
        return
    raise HTTPException(status_code=401, detail="Invalid or missing API key")


# Firmware-update (OTA) delivery endpoints (see app/ota.py, docs/OTA.md).
app.include_router(ota.make_router(require_api_key))


# ---------------------------------------------------------------------------
# Browser login (cookie session). Simple per-client throttle against guessing.
# ---------------------------------------------------------------------------
_login_failures: Dict[str, deque] = defaultdict(deque)
LOGIN_MAX_FAILURES = 5
LOGIN_WINDOW_S = 300


class LoginRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")
    password: str


@app.post("/api/auth/login")
def auth_login(body: LoginRequest, request: Request, response: Response):
    if not settings.dashboard_password:
        raise HTTPException(status_code=503, detail="DASHBOARD_PASSWORD is not set on the server")
    if not settings.api_key or settings.api_key == "CHANGE_ME":
        raise HTTPException(status_code=503, detail="API key is not configured on the server")
    client = request.client.host if request.client else "?"
    now = time.time()
    q = _login_failures[client]
    while q and now - q[0] > LOGIN_WINDOW_S:
        q.popleft()
    if len(q) >= LOGIN_MAX_FAILURES:
        raise HTTPException(status_code=429, detail="Too many failed logins; wait a few minutes")
    if not secrets.compare_digest(body.password.encode("utf-8"),
                                  settings.dashboard_password.encode("utf-8")):
        q.append(now)
        time.sleep(0.5)
        raise HTTPException(status_code=401, detail="Wrong password")
    q.clear()
    response.set_cookie(SESSION_COOKIE, _make_session_token(), max_age=settings.session_ttl_seconds,
                        httponly=True, samesite="strict", secure=settings.cookie_secure, path="/")
    return {"authenticated": True}


@app.post("/api/auth/logout")
def auth_logout(response: Response):
    response.delete_cookie(SESSION_COOKIE, path="/")
    return {"authenticated": False}


@app.get("/api/auth/session")
def auth_session(request: Request, x_api_key: Optional[str] = Header(default=None)):
    """Public: tells the dashboard whether to show the login form."""
    try:
        require_api_key(request, x_api_key)
        ok = True
    except HTTPException:
        ok = False
    return {"authenticated": ok, "login_enabled": bool(settings.dashboard_password)}


def _iso(ts: Optional[float]) -> Optional[str]:
    if ts is None:
        return None
    return datetime.fromtimestamp(ts, tz=timezone.utc).isoformat(timespec="seconds")


def _age(ts: Optional[float], now: float) -> Optional[int]:
    return None if ts is None else max(0, int(now - ts))


# ---------------------------------------------------------------------------
# Health
# ---------------------------------------------------------------------------
@app.get("/api/health")
def health():
    """Unauthenticated health check (contains no secrets)."""
    database = "ok" if db.db_ok() else "error"
    m = mqtt_service.status()

    healthy = database == "ok" and m["mqtt"] in ("connected", "disabled") \
        and m["subscriptions"] in ("ok", "n/a")
    return {
        "status": "ok" if healthy else "degraded",
        "backend": "ok",
        "database": database,
        "mqtt": m["mqtt"],  # connected | disconnected | disabled | not_configured
        "mqtt_subscriptions": m["subscriptions"],  # ok | pending | denied | n/a
        "mqtt_subscription_detail": m["subscription_detail"],
        "mqtt_last_error": m["last_error"],
        "device_id": settings.device_id,
        # Shows where commands WOULD go, so you can check it before enabling.
        "commands": {
            "publish_enabled": settings.command_publish_enabled,
            "target_topic": mqtt_service.command_topic(),
            "validity_seconds": settings.command_validity_seconds,
        },
    }


# ---------------------------------------------------------------------------
# Device state (Step 2)
# ---------------------------------------------------------------------------
def _check_device(device_id: str) -> None:
    if device_id != settings.device_id:
        raise HTTPException(status_code=404, detail="Unknown device")


def _build_state(device_id: str) -> Dict[str, Any]:
    now = time.time()
    snap = db.get_device_snapshot(device_id)
    st, link = snap["state"], snap["link"]

    state_out: Optional[Dict[str, Any]] = None
    freshness = "no_data"
    if st is not None:
        retained = bool(st["retained"])
        age = _age(st["received_at"], now)
        if retained:
            freshness = "retained_last_known"
            # The backend receive time is NOT when the device published this
            # state, so an age computed from it would falsely imply freshness.
            age = None
        elif age is not None and age > settings.state_stale_seconds:
            freshness = "stale"
        else:
            freshness = "live"
        state_out = {
            "received_at": st["received_at"],
            "received_at_iso": _iso(st["received_at"]),
            "age_s": age,
            "retained": retained,
            "actual_state": st["actual_state"],
            "desired_state": st["desired_state"],
            "last_command_id": st["last_command_id"],
            "last_result": st["last_result"],
            "boot_count": st["boot_count"],
            "reset_reason": st["reset_reason"],
            "uptime_s": st["uptime_s"],
            "csq": st["csq"],
            "rssi_dbm": st["rssi_dbm"],
            "payload": db.parse_json_or_none(st["raw_json"]),  # complete original JSON
        }

    link_out: Dict[str, Any] = {
        "mqtt_status": None, "mqtt_status_at": None, "mqtt_status_at_iso": None,
        "mqtt_status_retained": None, "last_heartbeat": None,
    }
    if link is not None:
        link_out["mqtt_status"] = link["mqtt_status"]
        link_out["mqtt_status_at"] = link["mqtt_status_at"]
        link_out["mqtt_status_at_iso"] = _iso(link["mqtt_status_at"])
        link_out["mqtt_status_retained"] = (
            None if link["mqtt_status_retained"] is None else bool(link["mqtt_status_retained"])
        )
        if link["last_hb_at"] is not None:
            link_out["last_heartbeat"] = {
                "received_at": link["last_hb_at"],
                "received_at_iso": _iso(link["last_hb_at"]),
                "age_s": _age(link["last_hb_at"], now),
                "payload": db.parse_json_or_none(link["last_hb_json"]),
            }

    # Best available "actual state": the newer of the last /state and the last
    # device-reported result (EXECUTED/CONFIRMED/FAILED carry the read-back).
    reported: Dict[str, Any] = {"value": None, "source": None, "at": None, "command_id": None}
    if state_out is not None and state_out["actual_state"] is not None:
        reported = {"value": state_out["actual_state"], "source": "state",
                    "at": state_out["received_at"], "command_id": None}
    ev = db.latest_command_reported_actual(device_id)
    if ev is not None and (reported["at"] is None or ev["at"] > reported["at"]):
        reported = {"value": ev["actual_state"], "source": "command_event",
                    "at": ev["at"], "command_id": ev["command_id"]}

    return {
        "device_id": device_id,
        "server_time": now,
        "state_freshness": freshness,
        "reported_actual_state": reported,
        "state": state_out,
        "link": link_out,  # broker connectivity only; NOT proof the disconnect works
    }


@app.get("/api/devices", dependencies=[Depends(require_api_key)])
def list_devices() -> Dict[str, Any]:
    """The single configured device (Phase 1 supports one device)."""
    return {"devices": [{"device_id": settings.device_id}]}


@app.get("/api/devices/{device_id}", dependencies=[Depends(require_api_key)])
def get_device(device_id: str) -> Dict[str, Any]:
    """Device information: identity, MQTT topics, command settings, latest state."""
    _check_device(device_id)
    base = settings.device_topic
    return {
        "device_id": device_id,
        "topics": {s: f"{base}/{s}" for s in
                   ("cmd", "ack", "event", "state", "status", "hb")},
        "commands": {
            "publish_enabled": settings.command_publish_enabled,
            "validity_seconds": settings.command_validity_seconds,
        },
        "state_stale_seconds": settings.state_stale_seconds,
        **_build_state(device_id),
    }


@app.get("/api/devices/{device_id}/state", dependencies=[Depends(require_api_key)])
def get_device_state(device_id: str) -> Dict[str, Any]:
    """Latest ingested state, status and heartbeat. Read-only.

    Nothing is invented: missing data is null, and `state_freshness` says how
    much the state can be trusted:
      no_data             no /state has ever been received
      retained_last_known only a retained /state delivery so far: it may be
                          hours old (the backend receive time is NOT when the
                          device published it, so age_s is null)
      live                a live /state arrived within STATE_STALE_SECONDS
      stale               the last live /state is older than STATE_STALE_SECONDS
    """
    _check_device(device_id)
    return _build_state(device_id)


@app.get("/api/devices/{device_id}/events", dependencies=[Depends(require_api_key)])
def get_device_events(device_id: str, limit: int = Query(50, ge=1, le=200),
                      type: Optional[str] = Query(None, max_length=40)) -> Dict[str, Any]:
    """Recent received messages (ack / event / status / *_invalid), newest first."""
    _check_device(device_id)
    out = []
    for r in db.list_events(device_id, limit, type):
        out.append({
            "id": r["id"], "type": r["event_type"], "command_id": r["command_id"],
            "topic": r["topic"], "received_at": r["received_at"],
            "received_at_iso": _iso(r["received_at"]),
            "retained": None if r["retained"] is None else bool(r["retained"]),
            "payload": db.parse_json_or_none(r["payload"]) if r["event_type"] != "status"
            else r["payload"],
            "raw": r["payload"],
        })
    return {"device_id": device_id, "events": out}


# ---------------------------------------------------------------------------
# Commands
# ---------------------------------------------------------------------------
class CommandRequest(BaseModel):
    """Only desired_state is accepted. The backend generates the command ID and
    timestamps; a client cannot supply them (extra fields are rejected)."""
    model_config = ConfigDict(extra="forbid")
    desired_state: Literal["ON", "OFF"]  # exactly these; lowercase is rejected


def _stage(at: Optional[float]) -> Dict[str, Any]:
    return {"received": at is not None, "at": at, "at_iso": _iso(at)}


def _expiry_label(row: Dict[str, Any], now: float) -> Optional[Dict[str, str]]:
    """VIEW-ONLY label for a command that passed expires_at without a final result.
    The stored status is never changed by this."""
    if now <= row["expires_at"] or row["status"] in ("CONFIRMED", "FAILED", "PUBLISH_FAILED"):
        return None
    if row["acked_at"] is None and row["executed_at"] is None:
        return {"label": "no_device_response_by_expiry",
                "note": "No ACK or result arrived before the command expired. A rejected "
                        "command sends nothing, so silence cannot tell rejection, loss or "
                        "an offline device apart."}
    return {"label": "no_final_result_by_expiry",
            "note": "The device acknowledged but no CONFIRMED/FAILED result arrived before "
                    "the command expired."}


def _command_view(row: Dict[str, Any], warnings: Optional[List[str]] = None,
                  include_note: bool = True) -> Dict[str, Any]:
    """Lifecycle view of one command. Every stage is separate; nothing implies success."""
    warns = list(warnings or [])
    if row["puback_code"] == PUBACK_NO_MATCHING_SUBSCRIBERS:
        warns.append("The broker accepted the publish but reports NO subscriber for the "
                     "command topic: the device is probably offline or not subscribed and "
                     "the command reached nobody.")
    if row["puback_at"] is None and row["puback_reason"]:
        warns.append(f"No broker PUBACK: {row['puback_reason']}")
    return {
        "command_id": row["command_id"],
        "device_id": row["device_id"],
        "desired_state": row["desired_state"],
        "issued_at": row["issued_at"],
        "expires_at": row["expires_at"],
        "status": row["status"],
        "failure_reason": row["failure_reason"],
        "actual_state": row["actual_state"],
        "expiry": _expiry_label(row, time.time()),
        "topic": f"{settings.topic_prefix}/{row['device_id']}/cmd",
        "stages": {
            "rest_request_received": _stage(row["created_at"]),
            "mqtt_publish_handed_off": _stage(row["published_at"]),
            "broker_puback": {
                **_stage(row["puback_at"]),
                "reason": row["puback_reason"],
                "reason_code": row["puback_code"],
            },
            "device_ack": _stage(row["acked_at"]),
            "device_executed": _stage(row["executed_at"]),
            "device_confirmed": _stage(row["confirmed_at"]),
            "device_failed": _stage(row["failed_at"]),
        },
        "payload": db.parse_json_or_none(row["payload"]),
        "note": STAGE_NOTE if include_note else None,
        "warnings": warns,
    }


def _send_warnings() -> List[str]:
    """Information about the device at send time. Never blocks sending."""
    warns: List[str] = []
    snap = db.get_device_snapshot(settings.device_id)
    link, st = snap["link"], snap["state"]
    status = link["mqtt_status"] if link else None
    if status != "online":
        warns.append(f"Last known broker status of the device is {status!r}, not 'online'. "
                     "Delivery to an offline device is not guaranteed: depending on the "
                     "device's MQTT session mode the broker may drop the command or deliver "
                     "it later; the ESP32 rejects it (silently) once it has expired.")
    if st is None or bool(st["retained"]) or \
            (time.time() - st["received_at"]) > settings.state_stale_seconds:
        warns.append("No live device state received recently; the device may be offline.")
    return warns


@app.post("/api/devices/{device_id}/commands", status_code=202,
          dependencies=[Depends(require_api_key)])
def create_command(device_id: str, body: CommandRequest):
    """Create a command and publish it to the device's /cmd topic.

    202 = accepted for asynchronous processing. It does NOT mean the device
    received, executed or confirmed anything. 403 = publishing is disabled
    (preview only). 503 = MQTT not connected (nothing published). 502 = the
    broker refused the publish.
    """
    if device_id != settings.device_id:
        raise HTTPException(status_code=404, detail="Unknown device")

    # ---- Kill switch: build and show the exact command, publish/store nothing.
    if not settings.command_publish_enabled:
        try:
            cmd = commands.build_command(body.desired_state, settings.device_id,
                                         settings.command_validity_seconds)
        except ValueError as exc:
            raise HTTPException(status_code=500, detail=f"Cannot build command: {exc}")
        return JSONResponse(status_code=403, content={
            "error": "command_publish_disabled",
            "detail": "Command publishing is disabled (COMMAND_PUBLISH_ENABLED=false). "
                      "Nothing was published and nothing was stored.",
            "published": False,
            "stored": False,
            "would_publish": {
                "topic": mqtt_service.command_topic(),
                "qos": 1,
                "retain": False,
                "payload": cmd,
                "payload_json": commands.to_payload(cmd),
            },
        })

    # ---- Build the command and store it as CREATED (ID collisions regenerate the ID).
    cmd = None
    payload = ""
    for _ in range(5):
        try:
            cmd = commands.build_command(body.desired_state, settings.device_id,
                                         settings.command_validity_seconds)
        except ValueError as exc:
            raise HTTPException(status_code=500, detail=f"Cannot build command: {exc}")
        payload = commands.to_payload(cmd)
        try:
            db.insert_command(cmd["command_id"], cmd["device_id"], cmd["desired_state"],
                              cmd["issued_at"], cmd["expires_at"], payload, time.time())
            break
        except sqlite3.IntegrityError:
            cmd = None
    if cmd is None:
        raise HTTPException(status_code=500, detail="Could not generate a unique command ID")

    command_id = cmd["command_id"]
    warnings = _send_warnings()
    log.info("Command %s created: desired_state=%s issued_at=%d expires_at=%d",
             command_id, cmd["desired_state"], cmd["issued_at"], cmd["expires_at"])

    # ---- Stage 1: hand to the MQTT client.
    outcome = mqtt_service.publish_command(command_id, payload)
    if not outcome.handed_off:
        db.mark_command_publish_failed(command_id, outcome.error or "publish_failed", time.time())
        log.error("Command %s NOT published: %s", command_id, outcome.error)
        view = _command_view(db.get_command(command_id), warnings)
        view["error"] = outcome.error
        return JSONResponse(status_code=503, content=view)

    db.mark_command_published(command_id, time.time())

    # ---- Stage 2: wait briefly for the broker's PUBACK so the response can show it.
    if outcome.puback_event is not None:
        outcome.puback_event.wait(timeout=PUBACK_WAIT_SECONDS)

    row = db.get_command(command_id)
    view = _command_view(row, warnings)
    if row["status"] == "PUBLISH_FAILED":
        view["error"] = row["failure_reason"]
        return JSONResponse(status_code=502, content=view)
    return JSONResponse(status_code=202, content=view)


@app.get("/api/commands/{command_id}", dependencies=[Depends(require_api_key)])
def get_command(command_id: str) -> Dict[str, Any]:
    """Stored lifecycle of one command, including device ACK/EXECUTED/CONFIRMED/FAILED."""
    row = db.get_command(command_id)
    if row is None:
        raise HTTPException(status_code=404, detail="Unknown command")
    return _command_view(row)


@app.get("/api/devices/{device_id}/commands", dependencies=[Depends(require_api_key)])
def list_device_commands(device_id: str, limit: int = Query(50, ge=1, le=200)) -> Dict[str, Any]:
    """Command history, newest first."""
    _check_device(device_id)
    rows = db.list_commands(device_id, limit)
    return {"device_id": device_id,
            "commands": [_command_view(r, include_note=False) for r in rows]}


# ---------------------------------------------------------------------------
# Dashboard (static files; the page itself holds no secrets)
# ---------------------------------------------------------------------------
_STATIC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")


@app.get("/", include_in_schema=False)
def dashboard_index():
    return FileResponse(os.path.join(_STATIC, "index.html"),
                        headers={"Cache-Control": "no-store"})


app.mount("/static", StaticFiles(directory=_STATIC), name="static")
