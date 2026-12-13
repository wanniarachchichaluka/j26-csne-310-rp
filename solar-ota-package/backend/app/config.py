"""Central configuration, loaded once from environment variables / .env.

All settings live here so nothing else in the code reads os.environ directly.
The MQTT broker address is MQTT_HOST: the single value to edit when the EC2
public IP changes (while the backend runs off the EC2 instance).
"""
import logging
import os
from dataclasses import dataclass

from dotenv import load_dotenv

# Reads ".env" from the current working directory if present.
# Real environment variables (e.g. from Docker Compose) take precedence.
load_dotenv()

# Allowed range for COMMAND_VALIDITY_SECONDS.
MIN_COMMAND_VALIDITY_S = 10
MAX_COMMAND_VALIDITY_S = 86400


def _int(name: str, default: int) -> int:
    raw = os.getenv(name)
    if raw is None or raw.strip() == "":
        return default
    try:
        return int(raw)
    except ValueError as exc:
        raise ValueError(f"Environment variable {name} must be an integer, got {raw!r}") from exc


def _bool(name: str, default: bool) -> bool:
    raw = os.getenv(name)
    if raw is None or raw.strip() == "":
        return default
    return raw.strip().lower() in ("1", "true", "yes", "on")


@dataclass(frozen=True)
class Settings:
    # MQTT
    mqtt_enabled: bool
    mqtt_host: str
    mqtt_port: int
    mqtt_username: str
    mqtt_password: str
    mqtt_client_id: str
    mqtt_keepalive: int
    mqtt_clean_start: bool
    mqtt_session_expiry: int

    # Device / topics
    device_id: str
    topic_prefix: str
    state_stale_seconds: int

    # Commands
    command_validity_seconds: int
    command_publish_enabled: bool  # safety interlock; default False

    # Firmware update (OTA) delivery
    ota_validity_seconds: int     # how long a published OTA command stays valid
    ota_download_ttl_seconds: int # how long a signed download URL stays valid
    ota_public_base_url: str      # base URL the DEVICE uses to download, e.g. https://name.duckdns.org
    ota_max_image_bytes: int      # upload size limit (must fit the device's OTA partition)

    # REST / dashboard
    api_key: str
    dashboard_password: str   # browser login; empty = dashboard login disabled
    session_ttl_seconds: int
    cookie_secure: bool       # set true only when served over HTTPS

    # Storage / logging
    db_path: str
    log_level: str

    @property
    def device_topic(self) -> str:
        """Base topic for the configured device, e.g. solar/v1/8857212f1440"""
        return f"{self.topic_prefix}/{self.device_id}"


def load_settings() -> Settings:
    validity = _int("COMMAND_VALIDITY_SECONDS", 300)
    if not MIN_COMMAND_VALIDITY_S <= validity <= MAX_COMMAND_VALIDITY_S:
        raise ValueError(
            f"COMMAND_VALIDITY_SECONDS must be between {MIN_COMMAND_VALIDITY_S} and "
            f"{MAX_COMMAND_VALIDITY_S}, got {validity}"
        )
    return Settings(
        mqtt_enabled=_bool("MQTT_ENABLED", True),
        mqtt_host=os.getenv("MQTT_HOST", "host.docker.internal").strip(),
        mqtt_port=_int("MQTT_PORT", 1883),
        mqtt_username=os.getenv("MQTT_USERNAME", "backend"),
        mqtt_password=os.getenv("MQTT_PASSWORD", ""),
        mqtt_client_id=os.getenv("MQTT_CLIENT_ID", "solar-backend-8857212f1440"),
        mqtt_keepalive=_int("MQTT_KEEPALIVE", 60),
        mqtt_clean_start=_bool("MQTT_CLEAN_START", False),
        mqtt_session_expiry=_int("MQTT_SESSION_EXPIRY", 3600),
        device_id=os.getenv("DEVICE_ID", "8857212f1440"),
        topic_prefix=os.getenv("TOPIC_PREFIX", "solar/v1").strip("/"),
        state_stale_seconds=_int("STATE_STALE_SECONDS", 90),
        command_validity_seconds=validity,
        command_publish_enabled=_bool("COMMAND_PUBLISH_ENABLED", False),
        ota_validity_seconds=_int("OTA_VALIDITY_SECONDS", 900),
        ota_download_ttl_seconds=_int("OTA_DOWNLOAD_TTL_SECONDS", 3600),
        ota_public_base_url=(os.getenv("OTA_PUBLIC_BASE_URL", "").strip().rstrip("/")
                             or (("https://" + os.getenv("SITE_ADDRESS", "").strip())
                                 if os.getenv("SITE_ADDRESS", "").strip() else "")),
        ota_max_image_bytes=_int("OTA_MAX_IMAGE_BYTES", 1769472),
        api_key=os.getenv("API_KEY", ""),
        dashboard_password=os.getenv("DASHBOARD_PASSWORD", ""),
        session_ttl_seconds=_int("SESSION_TTL_SECONDS", 28800),
        cookie_secure=_bool("COOKIE_SECURE", False),
        db_path=os.getenv("DB_PATH", "data/solar.db"),
        log_level=os.getenv("LOG_LEVEL", "INFO").upper(),
    )


settings = load_settings()


def configure_logging() -> None:
    logging.basicConfig(
        level=getattr(logging, settings.log_level, logging.INFO),
        format="%(asctime)s %(levelname)-7s %(name)s: %(message)s",
    )
