"""MQTT 5 connection to the existing EMQX broker, device-message ingestion and
command publishing.

Step 2: connect, subscribe, receive and store.
Step 3: publish_command() sends one command to /cmd. It is the ONLY place in the
        backend that publishes, and it is only called from the REST POST handler.

Threading: paho runs its own network thread (loop_start). All callbacks run in
that thread, so FastAPI is never blocked. SQLite access uses short-lived
connections (see db.py), so it is safe alongside FastAPI request threads.

Three different things must never be confused:
  1. a successful local publish() call   -> status PUBLISHED, published_at
     (the message was only handed to this process's MQTT client),
  2. the broker's QoS 1 PUBACK (on_publish) -> puback_at / puback_reason
     (the BROKER accepted it; says nothing about the ESP32),
  3. the ESP32's application-level ACK on the /ack topic (Step 4).

NO AUTOMATIC REPUBLISH
  paho re-sends an unacknowledged QoS 1 publish after a reconnect (with the DUP
  flag), and it even queues a publish() made while disconnected (returning
  MQTT_ERR_NO_CONN) and sends it after the next reconnect. For an actuator
  command that would be a stale command arriving later. Both were reproduced
  against a real broker. The fix is paho's public drop_out_messages(), called in
  on_disconnect and again FIRST in on_connect: a command that was not PUBACKed
  before the connection dropped is dropped, never resent; its delivery is
  recorded as UNKNOWN.

LOCKING RULE
  paho invokes on_publish while holding its internal _out_message_mutex. So no
  lock of ours may be held while calling client.publish(), or two threads could
  deadlock. _map_lock below only protects tiny dictionary operations.
"""
import json
import logging
import threading
import time
from dataclasses import dataclass, field
from typing import Any, Dict, Optional, Tuple

import paho.mqtt.client as mqtt
from paho.mqtt.packettypes import PacketTypes
from paho.mqtt.properties import Properties
from paho.mqtt.subscribeoptions import SubscribeOptions

from . import db
from .config import settings

log = logging.getLogger(__name__)

# Topic suffixes the backend subscribes to (exact topics, no wildcards).
# /cmd is deliberately NOT here: it is publish-only.
SUBSCRIBE_SUFFIXES = ("state", "status", "hb", "ack", "event")

# Values of MQTT_HOST that mean "not filled in yet".
PLACEHOLDER_HOSTS = {"", "YOUR_CURRENT_EC2_PUBLIC_IP"}

QOS = 1
COMMAND_RETAIN = False  # commands are NEVER retained

# CONNACK reason codes that retrying cannot fix: 134 bad user name or password,
# 135 not authorized, 138 banned, 140 bad authentication method.
PERMANENT_REFUSALS = {134, 135, 138, 140}

# PUBACK reason code 16: the broker accepted the message but no subscriber matched.
PUBACK_NO_MATCHING_SUBSCRIBERS = 16


def _parse_json_object(text: str) -> Optional[Dict[str, Any]]:
    """Return the JSON object in text, or None if it is not a JSON object."""
    try:
        obj = json.loads(text)
    except ValueError:
        return None
    return obj if isinstance(obj, dict) else None


@dataclass
class _PendingPublish:
    command_id: str
    event: threading.Event = field(default_factory=threading.Event)


@dataclass
class PublishOutcome:
    """Result of handing a command to the MQTT client (stage 1 only)."""
    handed_off: bool
    error: Optional[str] = None
    topic: Optional[str] = None
    mid: Optional[int] = None
    # Set when the broker's PUBACK has been processed (or the message was dropped).
    puback_event: Optional[threading.Event] = None


class MqttService:
    def __init__(self) -> None:
        self._client: Optional[mqtt.Client] = None
        self._lock = threading.Lock()  # protects the status fields below
        # "disabled" | "not_configured" | "running"
        self._mode = "disabled"
        self._stopping = False
        self._connected = False
        self._connect_failures = 0
        self._last_error: Optional[str] = None
        # suffix -> "pending" | "ok" | "denied"
        self._subs: Dict[str, str] = {s: "pending" for s in SUBSCRIBE_SUFFIXES}
        # SUBSCRIBE message id -> suffix (so SUBACK reason codes map to a topic)
        self._sub_mids: Dict[int, str] = {}

        # Command publishing: publish message id -> pending command.
        # _map_lock protects only these two dicts; NEVER hold it across a paho call.
        self._map_lock = threading.Lock()
        self._pending: Dict[int, _PendingPublish] = {}
        # PUBACKs that arrived before publish_command() registered its mid.
        self._early_pubacks: Dict[int, Tuple[Any, float]] = {}

    # ------------------------------------------------------------------ setup
    def start(self) -> None:
        if not settings.mqtt_enabled:
            log.info("MQTT is disabled (MQTT_ENABLED=false)")
            self._mode = "disabled"
            return

        if settings.mqtt_host in PLACEHOLDER_HOSTS:
            log.error(
                "MQTT_HOST is not set. Edit .env and set MQTT_HOST to the current "
                "EC2 public IP. MQTT will not start."
            )
            self._mode = "not_configured"
            return

        if not settings.mqtt_password:
            log.warning("MQTT_PASSWORD is empty; the broker will probably refuse the login")

        # Never log the password - only whether one is set.
        log.info(
            "MQTT config: host=%s port=%d user=%s client_id=%s keepalive=%ds "
            "clean_start=%s session_expiry=%ds password=%s",
            settings.mqtt_host, settings.mqtt_port, settings.mqtt_username,
            settings.mqtt_client_id, settings.mqtt_keepalive,
            settings.mqtt_clean_start, settings.mqtt_session_expiry,
            "set" if settings.mqtt_password else "NOT SET",
        )

        client = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2,
            client_id=settings.mqtt_client_id,
            protocol=mqtt.MQTTv5,
        )
        if settings.mqtt_username:
            client.username_pw_set(settings.mqtt_username, settings.mqtt_password)
        client.reconnect_delay_set(min_delay=1, max_delay=30)

        client.on_connect = self._on_connect
        client.on_connect_fail = self._on_connect_fail
        client.on_disconnect = self._on_disconnect
        client.on_subscribe = self._on_subscribe
        client.on_publish = self._on_publish
        client.on_message = self._on_message

        props = Properties(PacketTypes.CONNECT)
        props.SessionExpiryInterval = settings.mqtt_session_expiry

        self._client = client
        self._mode = "running"

        # connect_async + loop_start: returns immediately; the network thread
        # connects and keeps retrying (with backoff) if the broker is unreachable.
        client.connect_async(
            settings.mqtt_host,
            settings.mqtt_port,
            keepalive=settings.mqtt_keepalive,
            clean_start=settings.mqtt_clean_start,
            properties=props,
        )
        client.loop_start()
        log.info("MQTT client started; connecting to %s:%d ...",
                 settings.mqtt_host, settings.mqtt_port)

    def stop(self) -> None:
        client = self._client
        if client is None:
            return
        self._stopping = True
        try:
            client.disconnect()
            client.loop_stop()
        except Exception:
            log.exception("Error while stopping MQTT client")
        self._client = None
        with self._lock:
            self._connected = False
        self._stopping = False
        log.info("MQTT client stopped")

    # ----------------------------------------------------------------- status
    def is_connected(self) -> bool:
        return self._mode == "running" and self._connected

    def command_topic(self) -> str:
        """The topic commands are published to: <prefix>/<DEVICE_ID>/cmd"""
        return self._topic("cmd")

    def status(self) -> Dict[str, Any]:
        """Truthful snapshot for /api/health (contains no secrets)."""
        with self._lock:
            if self._mode == "disabled":
                mqtt_state = "disabled"
            elif self._mode == "not_configured":
                mqtt_state = "not_configured"
            else:
                mqtt_state = "connected" if self._connected else "disconnected"

            values = set(self._subs.values())
            if self._mode != "running":
                summary = "n/a"
            elif "denied" in values:
                summary = "denied"
            elif values == {"ok"}:
                summary = "ok"
            else:
                summary = "pending"

            return {
                "mqtt": mqtt_state,
                "subscriptions": summary,
                "subscription_detail": dict(self._subs),
                "last_error": self._last_error,
            }

    # --------------------------------------------------------------- publish
    def publish_command(self, command_id: str, payload: str) -> PublishOutcome:
        """Hand one command to the MQTT client (QoS 1, never retained).

        Success here means ONLY that paho accepted the message. The broker's
        PUBACK arrives later via _on_publish; the device's ACK via /ack.
        Never call this from anywhere except the REST POST handler.
        """
        client = self._client
        if client is None or self._mode != "running":
            return PublishOutcome(False, "mqtt_not_running")
        # Refuse while disconnected: paho would queue the message and send it
        # after the next reconnect (a stale actuator command).
        if not self._connected:
            return PublishOutcome(False, "mqtt_not_connected")

        topic = self.command_topic()
        # NOTE: no lock may be held across this call (see module docstring).
        info = client.publish(topic, payload, qos=QOS, retain=COMMAND_RETAIN)
        if info.rc != mqtt.MQTT_ERR_SUCCESS:
            # paho may still hold the message internally: remove it so it is
            # never sent later.
            self._drop_unacked(client, "publish refused locally; message dropped, not resent")
            return PublishOutcome(False, f"mqtt_publish_rc_{int(info.rc)}")

        pending = _PendingPublish(command_id)
        with self._map_lock:
            early = self._early_pubacks.pop(info.mid, None)
            if early is None:
                self._pending[info.mid] = pending
        if early is not None:
            # The PUBACK beat us here; process it now.
            self._complete_puback(pending, early[0], early[1])

        log.info("PUBLISH handed to MQTT client: command_id=%s topic=%s qos=%d retain=%s mid=%d "
                 "(NOT yet acknowledged by the broker, and not known to the device)",
                 command_id, topic, QOS, COMMAND_RETAIN, info.mid)
        return PublishOutcome(True, topic=topic, mid=info.mid, puback_event=pending.event)

    def _complete_puback(self, pending: _PendingPublish, reason_code, at: float) -> None:
        """Record the broker's PUBACK for a command. Broker-level only."""
        try:
            code = int(reason_code.value)
            text = str(reason_code)
            db.record_puback(pending.command_id, at, text, code, bool(reason_code.is_failure))
            if reason_code.is_failure:
                log.error("PUBACK REFUSED for command %s: %s. The broker did NOT accept the "
                          "publish (0x87 'Not authorized' = the broker's authorization rules "
                          "deny user '%s' publishing to the /cmd topic).",
                          pending.command_id, text, settings.mqtt_username)
            elif code == PUBACK_NO_MATCHING_SUBSCRIBERS:
                log.warning("PUBACK for command %s: '%s'. The broker accepted the message but "
                            "NO client is subscribed to the topic: the device is probably "
                            "offline or not subscribed, so the command reached nobody.",
                            pending.command_id, text)
            else:
                log.info("PUBACK for command %s: %s (the BROKER accepted it; this does not "
                         "mean the device received it)", pending.command_id, text)
        except Exception:
            log.exception("Failed to record PUBACK for command %s", pending.command_id)
        finally:
            pending.event.set()

    def _drop_unacked(self, client, why: str) -> None:
        """Drop every message paho still holds un-PUBACKed, so none is ever resent."""
        dropped = client.drop_out_messages()
        if not dropped:
            return
        now = time.time()
        for m in dropped:
            with self._map_lock:
                pending = self._pending.pop(m.mid, None)
            if pending is not None:
                try:
                    db.record_puback_lost(pending.command_id, now, why)
                except Exception:
                    log.exception("Failed to record dropped publish for %s", pending.command_id)
                pending.event.set()
                log.warning("Command %s: %s Delivery to the broker is UNKNOWN.",
                            pending.command_id, why)
        log.warning("Dropped %d unacknowledged publish(es): %s", len(dropped), why)

    # -------------------------------------------------------------- callbacks
    def _topic(self, suffix: str) -> str:
        return f"{settings.device_topic}/{suffix}"

    def _on_connect(self, client, userdata, flags, reason_code, properties):
        if reason_code.is_failure:
            # e.g. "Bad user name or password" / "Not authorized"
            with self._lock:
                self._connected = False
                self._last_error = f"broker refused connection: {reason_code}"
            if reason_code.value in PERMANENT_REFUSALS:
                # Retrying cannot succeed and a retry loop can get the client
                # banned by the broker's flapping protection. Stop and say why.
                with self._lock:
                    self._last_error = (f"broker refused connection: {reason_code}; "
                                        "not retrying - fix credentials in .env and restart")
                log.error("MQTT connection REFUSED by broker: %s. Check MQTT_USERNAME / "
                          "MQTT_PASSWORD (and that the account exists in EMQX). NOT retrying: "
                          "fix .env and restart the backend.", reason_code)
                client.disconnect()
            else:
                log.error("MQTT connection REFUSED by broker: %s. Retrying automatically.",
                          reason_code)
            return

        # FIRST, before anything can be re-sent: drop any publish that paho still
        # holds from before this (re)connect. Commands are never replayed.
        self._drop_unacked(client, "connection re-established; unacknowledged publish "
                                   "dropped, never resent.")

        with self._lock:
            self._connected = True
            self._last_error = None
            self._connect_failures = 0
            self._subs = {s: "pending" for s in SUBSCRIBE_SUFFIXES}
            self._sub_mids = {}

        log.info("MQTT CONNECTED to %s:%d as '%s' (client_id=%s, session_present=%s)",
                 settings.mqtt_host, settings.mqtt_port, settings.mqtt_username,
                 settings.mqtt_client_id, flags.session_present)

        # Subscribe on every (re)connect. Retained /state and /status are
        # delivered by the broker right after each SUBSCRIBE.
        options = SubscribeOptions(
            qos=QOS,
            noLocal=False,
            retainAsPublished=False,  # so msg.retain is True ONLY for retained delivery
            retainHandling=SubscribeOptions.RETAIN_SEND_ON_SUBSCRIBE,
        )
        for suffix in SUBSCRIBE_SUFFIXES:
            topic = self._topic(suffix)
            result, mid = client.subscribe(topic, options=options)
            if result != mqtt.MQTT_ERR_SUCCESS:
                log.error("SUBSCRIBE request failed for %s (paho result=%s)", topic, result)
                continue
            with self._lock:
                self._sub_mids[mid] = suffix
            log.info("SUBSCRIBE sent: %s (QoS %d, mid=%d)", topic, QOS, mid)

    def _on_connect_fail(self, client, userdata):
        with self._lock:
            self._connected = False
            self._connect_failures += 1
            failures = self._connect_failures
            self._last_error = "cannot reach broker"
        log.warning(
            "MQTT connection attempt #%d failed (cannot reach %s:%d). Check MQTT_HOST "
            "(current EC2 public IP), and that the EC2 security group allows TCP %d "
            "from this PC's public IP. Retrying automatically.",
            failures, settings.mqtt_host, settings.mqtt_port, settings.mqtt_port,
        )

    def _on_disconnect(self, client, userdata, disconnect_flags, reason_code, properties):
        with self._lock:
            was_connected = self._connected
            self._connected = False
            self._subs = {s: "pending" for s in SUBSCRIBE_SUFFIXES}
            self._sub_mids = {}
            if was_connected:
                self._last_error = f"disconnected: {reason_code}"
        if was_connected:
            log.warning("MQTT DISCONNECTED: %s%s", reason_code,
                        "" if self._stopping else ". Reconnecting automatically.")
        try:
            self._drop_unacked(client, "connection lost before the broker's PUBACK; message "
                                       "dropped, never resent.")
        except Exception:
            log.exception("Error while dropping unacknowledged publishes on disconnect")

    def _on_publish(self, client, userdata, mid, reason_code, properties):
        """The broker's PUBACK for one of our QoS 1 publishes.

        Runs inside paho's network thread while paho holds its internal publish
        mutex: keep it short and never call back into the client from here.
        """
        try:
            now = time.time()
            with self._map_lock:
                pending = self._pending.pop(mid, None)
                if pending is None:
                    # PUBACK arrived before publish_command() registered the mid.
                    self._early_pubacks[mid] = (reason_code, now)
                    while len(self._early_pubacks) > 100:
                        self._early_pubacks.pop(next(iter(self._early_pubacks)))
                    return
            self._complete_puback(pending, reason_code, now)
        except Exception:
            log.exception("Error while processing PUBACK for mid=%s", mid)

    def _on_subscribe(self, client, userdata, mid, reason_code_list, properties):
        with self._lock:
            suffix = self._sub_mids.pop(mid, None)
        if suffix is None:
            log.warning("SUBACK for unknown mid=%s", mid)
            return
        topic = self._topic(suffix)
        rc = reason_code_list[0] if reason_code_list else None
        if rc is None or rc.is_failure:
            with self._lock:
                self._subs[suffix] = "denied"
                self._last_error = f"subscription refused for {suffix}: {rc}"
            log.error("SUBACK REFUSED for %s: %s  (0x87 'Not authorized' means the "
                      "broker's authorization rules deny this user subscribing to it)",
                      topic, rc)
            return
        with self._lock:
            self._subs[suffix] = "ok"
        if rc.value < QOS:
            log.warning("SUBACK for %s granted only QoS %d (requested %d)",
                        topic, rc.value, QOS)
        else:
            log.info("SUBACK OK: %s (granted QoS %d)", topic, rc.value)

    def _on_message(self, client, userdata, msg):
        # Never let an exception escape into paho's network thread.
        try:
            self._dispatch(msg)
        except Exception:
            log.exception("Error while processing message on topic %s", msg.topic)

    # --------------------------------------------------------------- handlers
    def _dispatch(self, msg) -> None:
        prefix = settings.device_topic + "/"
        if not msg.topic.startswith(prefix):
            log.warning("Ignoring message on unexpected topic %s", msg.topic)
            return
        suffix = msg.topic[len(prefix):]
        text = msg.payload.decode("utf-8", errors="replace")
        received_at = time.time()
        retained = bool(msg.retain)
        origin = "RETAINED" if retained else "live"

        if suffix == "state":
            self._handle_state(msg.topic, text, received_at, retained, origin)
        elif suffix == "status":
            self._handle_status(msg.topic, text, received_at, retained, msg.qos, origin)
        elif suffix == "hb":
            self._handle_hb(msg.topic, text, received_at, retained, origin)
        elif suffix in ("ack", "event"):
            self._handle_ack_or_event(suffix, msg.topic, text, received_at, retained, msg.qos, origin)
        else:
            log.warning("Ignoring message on unhandled topic %s", msg.topic)

    def _handle_state(self, topic, text, received_at, retained, origin) -> None:
        obj = _parse_json_object(text)
        if obj is None:
            log.warning("STATE (%s) is not a JSON object; stored in events only: %.200s",
                        origin, text)
            db.insert_event(settings.device_id, None, topic, "state_invalid",
                            text, received_at, retained, QOS)
            return
        stored = db.upsert_state(settings.device_id, text, obj, received_at, retained)
        log.info("STATE %s%s: actual=%s desired=%s last_result=%s boot_count=%s uptime_s=%s",
                 origin, "" if stored else " (identical to stored, unchanged)",
                 obj.get("actual_state"), obj.get("desired_state"),
                 obj.get("last_result"), obj.get("boot_count"), obj.get("uptime_s"))

    def _handle_status(self, topic, text, received_at, retained, qos, origin) -> None:
        # /status is plain text: "online" or "offline" (not JSON).
        status = text.strip()
        if status not in ("online", "offline"):
            log.warning("STATUS has unexpected value %r (stored as received)", status[:50])
        changed = db.upsert_status(settings.device_id, status, received_at, retained)
        if changed:
            db.insert_event(settings.device_id, None, topic, "status",
                            text, received_at, retained, qos)
        log.info("STATUS %s%s: %s", origin,
                 "" if changed else " (identical to stored, unchanged)", status)

    def _handle_hb(self, topic, text, received_at, retained, origin) -> None:
        obj = _parse_json_object(text)
        if obj is None:
            log.warning("HB (%s) is not a JSON object; stored in events only: %.200s",
                        origin, text)
            db.insert_event(settings.device_id, None, topic, "hb_invalid",
                            text, received_at, retained, QOS)
            return
        db.upsert_heartbeat(settings.device_id, text, received_at, retained)
        log.info("HB %s: uptime_s=%s csq=%s rssi_dbm=%s ppp_up=%s",
                 origin, obj.get("uptime_s"), obj.get("csq"),
                 obj.get("rssi_dbm"), obj.get("ppp_up"))

    def _handle_ack_or_event(self, suffix, topic, text, received_at, retained, qos, origin) -> None:
        """Store the message in events, then apply it to its command (Step 4).

        ACK   : {command_id, device_id, status:"ACKNOWLEDGED", t_ms}
        EVENT : {command_id, device_id, status: EXECUTED|CONFIRMED|FAILED, t_ms,
                 actual_state?, reason?}   (failure details are in "reason")
        Unknown commands, malformed payloads and unexpected status values are kept
        in events only and never create or change a command.
        """
        obj = _parse_json_object(text)
        if obj is None:
            log.warning("%s (%s) is not a JSON object; raw payload stored: %.200s",
                        suffix.upper(), origin, text)
            db.insert_event(settings.device_id, None, topic, f"{suffix}_invalid",
                            text, received_at, retained, qos)
            return
        command_id = obj.get("command_id")
        if not isinstance(command_id, str):
            command_id = None
        db.insert_event(settings.device_id, command_id, topic, suffix,
                        text, received_at, retained, qos)
        status = obj.get("status")
        reason = obj.get("reason") if isinstance(obj.get("reason"), str) else None
        actual = obj.get("actual_state") if isinstance(obj.get("actual_state"), str) else None
        log.info("%s %s: command_id=%s status=%s actual_state=%s reason=%s",
                 suffix.upper(), origin, command_id, status, actual, reason)

        allowed = ("ACKNOWLEDGED",) if suffix == "ack" else ("EXECUTED", "CONFIRMED", "FAILED")
        if command_id is None or status not in allowed:
            log.warning("%s not applied: needs a string command_id and status in %s",
                        suffix.upper(), allowed)
            return
        payload_dev = obj.get("device_id")
        if payload_dev is not None and payload_dev != settings.device_id:
            log.warning("%s not applied: payload device_id %r != topic device %r",
                        suffix.upper(), payload_dev, settings.device_id)
            return
        result = db.apply_device_message(command_id, settings.device_id, status,
                                         received_at, reason=reason, actual_state=actual)
        if result == "unknown_command" and command_id.startswith("ota-"):
            # Firmware-update job (same ack/event contract, separate table).
            ota_result = db.apply_ota_message(command_id, settings.device_id, status,
                                              received_at, reason=reason, raw_json=text)
            if ota_result == "unknown_job":
                log.warning("%s for unknown OTA job %s: stored in events only",
                            suffix.upper(), command_id)
            else:
                log.info("OTA job %s <- device %s: %s", command_id, status, ota_result)
        elif result == "unknown_command":
            log.warning("%s for unknown command_id %s: stored in events only",
                        suffix.upper(), command_id)
        else:
            log.info("Command %s <- device %s: %s", command_id, status, result)


# Single shared instance used by main.py
mqtt_service = MqttService()
