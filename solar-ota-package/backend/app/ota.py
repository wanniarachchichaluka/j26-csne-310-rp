"""Firmware-update (OTA) delivery: store an image, hand the device a signed download URL.

Design (see docs/OTA.md):
  * The image lives on the backend (data/firmware/). The device downloads it over HTTPS
    from  <base>/ota/dl/<command_id>/image?e=<expiry>&s=<signature>  (served by this backend,
    through the existing Caddy/Let's Encrypt site). The MQTT message only carries the URL,
    the expected size and the expected SHA-256. Swapping the storage for S3 later means
    changing build_download_url() only; the device does not care where the URL points.
  * The OTA command travels on the existing /cmd topic with  "type":"OTA". It uses the same
    ack/event topics and the same status names (ACKNOWLEDGED, EXECUTED, CONFIRMED, FAILED)
    as switching commands. No new topic, no new status.
  * EXECUTED = image downloaded, SHA-256 and image checks passed, boot slot switched, device
    about to reboot. CONFIRMED = the NEW image is running and healthy (reported by the new
    image after it connected to MQTT). FAILED carries a reason (also "rolled_back").
  * Publishing uses the same COMMAND_PUBLISH_ENABLED kill switch as switching commands.
"""
import hashlib
import hmac
import json
import logging
import os
import re
import secrets
import sqlite3
import struct
import time
from typing import Any, Dict, Optional

from fastapi import APIRouter, Depends, HTTPException, Query, Request
from fastapi.responses import FileResponse, JSONResponse
from pydantic import BaseModel, ConfigDict

from . import db
from .config import settings
from .mqtt_service import mqtt_service

log = logging.getLogger(__name__)

FIRMWARE_DIR = os.path.join(os.path.dirname(os.path.abspath(settings.db_path)), "firmware")
_FWID_RE = re.compile(r"^fw-[0-9a-f]{12}$")
_JOBID_RE = re.compile(r"^ota-[0-9a-f]{8}$")
_VERSION_RE = re.compile(r"^[A-Za-z0-9._+-]{1,31}$")
_SHA_RE = re.compile(r"^[0-9a-fA-F]{64}$")
MAX_MANIFEST_BYTES = 2048
_MIN_PLAUSIBLE_EPOCH = 1704067200  # 2024-01-01


# --------------------------------------------------------------------------- storage
def _paths(firmware_id: str) -> Dict[str, str]:
    base = os.path.join(FIRMWARE_DIR, firmware_id)
    return {"bin": base + ".bin", "meta": base + ".json", "manifest": base + ".manifest"}


def _read_meta(firmware_id: str) -> Optional[Dict[str, Any]]:
    if not _FWID_RE.match(firmware_id):
        return None
    try:
        with open(_paths(firmware_id)["meta"], "r", encoding="utf-8") as fh:
            return json.load(fh)
    except (OSError, ValueError):
        return None


def _write_meta(meta: Dict[str, Any]) -> None:
    path = _paths(meta["firmware_id"])["meta"]
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(meta, fh, indent=2)
    os.replace(tmp, path)


def parse_app_descriptor(path: str) -> Dict[str, Optional[str]]:
    """Read version / project name from an ESP-IDF app image (esp_app_desc_t at offset 32).
    Informational only; returns Nones if the file has no recognisable descriptor."""
    out: Dict[str, Optional[str]] = {"image_version": None, "image_project": None,
                                     "image_idf": None}
    try:
        with open(path, "rb") as fh:
            head = fh.read(32 + 144)
    except OSError:
        return out
    if len(head) < 32 + 144 or head[0] != 0xE9:
        return out
    magic = struct.unpack_from("<I", head, 32)[0]
    if magic != 0xABCD5432:
        return out

    def cstr(off: int, n: int) -> str:
        return head[32 + off:32 + off + n].split(b"\0", 1)[0].decode("utf-8", "replace")

    out["image_version"] = cstr(16, 32)
    out["image_project"] = cstr(48, 32)
    out["image_idf"] = cstr(112, 32)
    return out


# --------------------------------------------------------------------------- signed URLs
def _dl_key() -> bytes:
    """Download-URL signing key, derived from secrets already in .env (nothing new to configure)."""
    return hashlib.sha256(
        f"solar-ota-dl|{settings.api_key}|{settings.dashboard_password}".encode("utf-8")
    ).digest()


def _sign(command_id: str, kind: str, expiry: int) -> str:
    msg = f"{command_id}|{kind}|{expiry}".encode("utf-8")
    return hmac.new(_dl_key(), msg, hashlib.sha256).hexdigest()[:32]


def build_download_url(command_id: str, kind: str, expiry: int) -> str:
    """URL the DEVICE fetches. To use S3 instead, return a pre-signed S3 URL here."""
    base = settings.ota_public_base_url
    return f"{base}/ota/dl/{command_id}/{kind}?e={expiry}&s={_sign(command_id, kind, expiry)}"


def new_job_id() -> str:
    return "ota-" + secrets.token_hex(4)


# --------------------------------------------------------------------------- command builder
def build_ota_command(meta: Dict[str, Any], device_id: str, now: Optional[float] = None
                      ) -> Dict[str, Any]:
    """The exact message published on /cmd. Must stay below the device's 1024-byte limit."""
    issued = int(time.time() if now is None else now)
    expires = issued + int(settings.ota_validity_seconds)
    command_id = new_job_id()
    # The download link must outlive the command: give it its own TTL, never shorter.
    dl_expiry = issued + max(int(settings.ota_download_ttl_seconds), settings.ota_validity_seconds)
    msg: Dict[str, Any] = {
        "type": "OTA",
        "command_id": command_id,
        "device_id": device_id,
        "issued_at": issued,
        "expires_at": expires,
        "version": meta.get("version") or "unknown",
        "size": meta["size"],
        "sha256": meta["sha256"],
        "url": build_download_url(command_id, "image", dl_expiry),
    }
    if meta.get("manifest_size"):
        msg["manifest_url"] = build_download_url(command_id, "manifest", dl_expiry)
    return msg


def validate_ota_command(msg: Dict[str, Any]) -> None:
    if not _JOBID_RE.match(msg["command_id"]):
        raise ValueError("bad command_id")
    if not msg["url"].startswith("https://") and not msg["url"].startswith("http://"):
        raise ValueError("OTA_PUBLIC_BASE_URL / SITE_ADDRESS is not set, so no download URL can be built")
    if msg["issued_at"] < _MIN_PLAUSIBLE_EPOCH:
        raise ValueError("backend clock looks wrong (before 2024); fix the system time")
    if len(json.dumps(msg, separators=(",", ":"))) > 900:
        raise ValueError("OTA message would exceed the device's payload limit")


# --------------------------------------------------------------------------- views
def _fmt(ts: Optional[float]) -> Optional[str]:
    if ts is None:
        return None
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(ts))


def job_view(row: Dict[str, Any]) -> Dict[str, Any]:
    dev = None
    if row.get("last_device_json"):
        try:
            dev = json.loads(row["last_device_json"])
        except ValueError:
            dev = row["last_device_json"]
    return {
        "command_id": row["command_id"],
        "device_id": row["device_id"],
        "firmware_id": row["firmware_id"],
        "version": row["version"],
        "size": row["size"],
        "sha256": row["sha256"],
        "status": row["status"],
        "failure_reason": row["failure_reason"],
        "issued_at": row["issued_at"],
        "expires_at": row["expires_at"],
        "stages": {
            "created": _fmt(row["created_at"]),
            "published": _fmt(row["published_at"]),
            "image_first_downloaded": _fmt(row["downloaded_at"]),
            "device_ack": _fmt(row["acked_at"]),
            "device_executed": _fmt(row["executed_at"]),
            "device_confirmed": _fmt(row["confirmed_at"]),
            "device_failed": _fmt(row["failed_at"]),
        },
        "image_size_at_last_download_request": row["download_bytes"],
        "last_device_message": dev,
        "meaning": ("CONFIRMED = the new image is running and reported healthy. EXECUTED = image "
                    "downloaded and verified, device rebooting. Neither is proven by the PUBLISHED "
                    "stage."),
    }


class OtaRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")
    firmware_id: str


# --------------------------------------------------------------------------- router
def make_router(require_api_key) -> APIRouter:
    router = APIRouter()
    auth = [Depends(require_api_key)]

    @router.put("/api/ota/firmware", dependencies=auth, status_code=201)
    async def upload_firmware(request: Request,
                              version: str = Query(..., description="label, e.g. 1.0.1"),
                              expected_sha256: Optional[str] = Query(None)):
        """Raw body = the .bin file. Stores it under data/firmware/ and returns its ID.
        Same file again -> same ID (the ID is derived from the SHA-256)."""
        if not _VERSION_RE.match(version):
            raise HTTPException(400, "version must be 1-31 chars from [A-Za-z0-9._+-]")
        if expected_sha256 is not None and not _SHA_RE.match(expected_sha256):
            raise HTTPException(400, "expected_sha256 must be 64 hex characters")
        os.makedirs(FIRMWARE_DIR, exist_ok=True)
        tmp = os.path.join(FIRMWARE_DIR, f".upload-{secrets.token_hex(6)}.tmp")
        h = hashlib.sha256()
        total = 0
        try:
            with open(tmp, "wb") as fh:
                async for chunk in request.stream():
                    total += len(chunk)
                    if total > settings.ota_max_image_bytes:
                        raise HTTPException(413, f"image larger than OTA_MAX_IMAGE_BYTES "
                                                 f"({settings.ota_max_image_bytes})")
                    h.update(chunk)
                    fh.write(chunk)
            if total < 1024:
                raise HTTPException(400, "image is empty or implausibly small")
            with open(tmp, "rb") as fh:
                if fh.read(1) != b"\xe9":
                    raise HTTPException(400, "not an ESP32 app image (first byte is not 0xE9)")
            digest = h.hexdigest()
            if expected_sha256 and expected_sha256.lower() != digest:
                raise HTTPException(422, f"SHA-256 mismatch: file is {digest}, "
                                         f"expected {expected_sha256.lower()}")
            firmware_id = "fw-" + digest[:12]
            paths = _paths(firmware_id)
            os.replace(tmp, paths["bin"])
            os.chmod(paths["bin"], 0o644)
            prev = _read_meta(firmware_id) or {}
            meta = {
                "firmware_id": firmware_id, "version": version, "size": total, "sha256": digest,
                "uploaded_at": int(time.time()),
                "manifest_size": prev.get("manifest_size"),
                "manifest_sha256": prev.get("manifest_sha256"),
            }
            meta.update(parse_app_descriptor(paths["bin"]))
            _write_meta(meta)
        finally:
            if os.path.exists(tmp):
                os.unlink(tmp)
        log.info("Firmware stored: %s version=%s size=%d sha256=%s", firmware_id, version, total, digest)
        return meta

    @router.put("/api/ota/firmware/{firmware_id}/manifest", dependencies=auth, status_code=201)
    async def upload_manifest(firmware_id: str, request: Request):
        """Raw body = the descriptor text that accompanies the image (kept verbatim)."""
        meta = _read_meta(firmware_id)
        if meta is None:
            raise HTTPException(404, "Unknown firmware_id")
        body = await request.body()
        if not body or len(body) > MAX_MANIFEST_BYTES:
            raise HTTPException(400, f"manifest must be 1..{MAX_MANIFEST_BYTES} bytes")
        with open(_paths(firmware_id)["manifest"], "wb") as fh:
            fh.write(body)
        meta["manifest_size"] = len(body)
        meta["manifest_sha256"] = hashlib.sha256(body).hexdigest()
        _write_meta(meta)
        return meta

    @router.get("/api/ota/firmware", dependencies=auth)
    def list_firmware() -> Dict[str, Any]:
        items = []
        if os.path.isdir(FIRMWARE_DIR):
            for name in sorted(os.listdir(FIRMWARE_DIR)):
                if name.endswith(".json"):
                    m = _read_meta(name[:-5])
                    if m:
                        items.append(m)
        return {"firmware": items}

    @router.post("/api/devices/{device_id}/ota", status_code=202, dependencies=auth)
    def create_ota(device_id: str, body: OtaRequest):
        """Create an OTA job and publish it to the device's /cmd topic."""
        if device_id != settings.device_id:
            raise HTTPException(404, "Unknown device")
        meta = _read_meta(body.firmware_id)
        if meta is None or not os.path.exists(_paths(body.firmware_id)["bin"]):
            raise HTTPException(404, "Unknown firmware_id (upload it first)")
        try:
            msg = build_ota_command(meta, settings.device_id)
            validate_ota_command(msg)
        except ValueError as exc:
            raise HTTPException(500, f"Cannot build OTA command: {exc}")
        payload = json.dumps(msg, separators=(",", ":"))

        if not settings.command_publish_enabled:
            return JSONResponse(status_code=403, content={
                "error": "command_publish_disabled",
                "detail": "Publishing is disabled (COMMAND_PUBLISH_ENABLED=false). "
                          "Nothing was published and nothing was stored.",
                "published": False, "stored": False,
                "would_publish": {"topic": mqtt_service.command_topic(), "qos": 1,
                                  "retain": False, "payload": msg,
                                  "payload_bytes": len(payload.encode("utf-8"))},
            })

        busy = db.active_ota_job(settings.device_id, time.time())
        if busy:
            return JSONResponse(status_code=409, content={
                "error": "ota_in_progress",
                "detail": f"Job {busy['command_id']} is still in flight ({busy['status']}). "
                          "Wait for it to finish or expire.",
            })

        job = {"command_id": msg["command_id"], "device_id": msg["device_id"],
               "firmware_id": meta["firmware_id"], "version": meta.get("version"),
               "size": meta["size"], "sha256": meta["sha256"],
               "issued_at": msg["issued_at"], "expires_at": msg["expires_at"]}
        try:
            db.insert_ota_job(job, payload, time.time())
        except sqlite3.IntegrityError:
            raise HTTPException(500, "Could not generate a unique job ID; try again")

        outcome = mqtt_service.publish_command(msg["command_id"], payload)
        if not outcome.handed_off:
            db.mark_ota_publish_failed(msg["command_id"], outcome.error or "publish_failed", time.time())
            view = job_view(db.get_ota_job(msg["command_id"]))
            view["error"] = outcome.error
            return JSONResponse(status_code=503, content=view)
        db.mark_ota_published(msg["command_id"], time.time())
        if outcome.puback_event is not None:
            outcome.puback_event.wait(timeout=2.0)
        log.info("OTA job %s published: firmware=%s version=%s size=%d",
                 msg["command_id"], meta["firmware_id"], meta.get("version"), meta["size"])
        return JSONResponse(status_code=202, content=job_view(db.get_ota_job(msg["command_id"])))

    @router.get("/api/ota/jobs/{command_id}", dependencies=auth)
    def get_job(command_id: str) -> Dict[str, Any]:
        row = db.get_ota_job(command_id)
        if row is None:
            raise HTTPException(404, "Unknown OTA job")
        return job_view(row)

    @router.get("/api/devices/{device_id}/ota", dependencies=auth)
    def list_jobs(device_id: str, limit: int = Query(10, ge=1, le=100)) -> Dict[str, Any]:
        if device_id != settings.device_id:
            raise HTTPException(404, "Unknown device")
        return {"jobs": [job_view(r) for r in db.list_ota_jobs(device_id, limit)]}

    # ---- Device download: NOT behind the API key (the ESP32 has none); protected by the
    # ---- per-job HMAC signature and an expiry, and only for an existing job.
    @router.get("/ota/dl/{command_id}/{kind}", include_in_schema=False)
    def download(command_id: str, kind: str, e: int = Query(...), s: str = Query(...)):
        if kind not in ("image", "manifest") or not _JOBID_RE.match(command_id):
            raise HTTPException(404, "Not found")
        if e < int(time.time()):
            raise HTTPException(403, "Download link expired")
        if not hmac.compare_digest(s, _sign(command_id, kind, e)):
            raise HTTPException(403, "Bad signature")
        job = db.get_ota_job(command_id)
        if job is None:
            raise HTTPException(404, "Not found")
        paths = _paths(job["firmware_id"])
        path = paths["bin"] if kind == "image" else paths["manifest"]
        if not os.path.exists(path):
            raise HTTPException(404, "Not found")
        size = os.path.getsize(path)
        if kind == "image":
            db.record_ota_download(command_id, time.time(), size)
            log.info("OTA image served: job=%s bytes=%d", command_id, size)
        return FileResponse(path, media_type="application/octet-stream",
                            headers={"Cache-Control": "no-store"})

    return router
