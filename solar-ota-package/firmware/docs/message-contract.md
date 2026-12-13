# Phase 1, Stage 6: MQTT Message and Hardware Interface Contract

**Project:** ESP32 Cellular Solar Disconnect  
**Firmware:** `esp32_ppp_cellular`  
**MQTT protocol:** MQTT 5.0  
**Contract version:** 1.0  
**Device topic prefix:** `solar/v1/<device_id>/`

## 1. Purpose

This contract defines the command lifecycle, MQTT topic structure, payload formats, and hardware abstraction interface for the basic command loop.

The ESP32 receives a command, validates it, acknowledges it, drives the actuator, verifies the physical state using a sensor, and reports the outcome.

During Phase 1, the actuator and sensor are simulated. The mock implementation will later be replaced by the real hardware implementation without changing the MQTT message contract.

Command deduplication, command expiry enforcement, retries, and cloud/device reconciliation are deferred to Phase 2.

## 2. MQTT topics

All topics use QoS 1.

The device identifier is derived from the device's unique identity.

| Topic suffix | Direction | Retained | Purpose |
|---|---|---|---|
| `cmd` | Cloud to device | No | Requested state change |
| `ack` | Device to cloud | No | Command acknowledgement or rejection |
| `event` | Device to cloud | No | Command execution and verification results |
| `state` | Device to cloud | Yes | Current state, latest command result, and heartbeat |
| `status` | Device to cloud | Yes | Online/offline connection status |
| `debug` | Cloud to device | No | Phase 1 mock-sensor test controls |

The `status` topic retains the existing Stage 5 behavior.

The `state` topic replaces the earlier heartbeat topic for Stage 6 application-state reporting. The firmware publishes it when MQTT connects, after command processing, and periodically every 30 seconds.

The `debug` topic is for testing the mock sensor only. It must be disabled in production firmware.

## 3. Command payload

Topic:

`solar/v1/<device_id>/cmd`

Example:

```json
{
  "command_id": "cmd-0001",
  "desired_state": "OFF"
}
```

Fields:

- `command_id`: Required string, 1–39 characters. Permitted characters are `A-Z`, `a-z`, `0-9`, hyphen (`-`), underscore (`_`), and period (`.`).
- `desired_state`: Required string. Allowed values are `ON` and `OFF`.
- `device_id`: Optional string. If supplied, it must match the receiving device's ID.
- `issued_at`: Optional field reserved for future use.
- `expires_at`: Optional field reserved for future use.

For Phase 1, `issued_at` and `expires_at` are accepted as future-use fields but are not enforced. Phase 2 will define their precise formats and validation rules.

`ON` means solar connected. `OFF` means solar disconnected.

A valid command requests a state change; it does not by itself prove that the physical state changed.

## 4. Acknowledgement payload

Topic:

`solar/v1/<device_id>/ack`

Successful validation:

```json
{
  "command_id": "cmd-0001",
  "device_id": "8857212f1440",
  "status": "ACKNOWLEDGED",
  "t_ms": 123456
}
```

Rejected command:

```json
{
  "command_id": "cmd-0001",
  "device_id": "8857212f1440",
  "status": "REJECTED",
  "reason": "invalid_desired_state",
  "t_ms": 123456
}
```

`t_ms` is the device's uptime in milliseconds. It is not wall-clock time.

Defined rejection reasons:

- `missing_desired_state`
- `invalid_desired_state`
- `wrong_device_id`

A malformed payload or unusable `command_id` may be ignored because the firmware cannot safely construct a correlated rejection.

`ACKNOWLEDGED` means the command passed validation and the device accepted it for processing. It does not mean the actuator has moved or the sensor has confirmed the result.

## 5. Command lifecycle events

Topic:

`solar/v1/<device_id>/event`

A successfully processed command produces the following lifecycle:

1. `ACKNOWLEDGED`: The command is valid and accepted.
2. `EXECUTED`: The actuator output has been driven to the requested state.
3. `CONFIRMED`: The sensor reports the requested physical state.

If the actuator operation fails or the sensor cannot confirm the requested state, the command produces `FAILED` instead of `CONFIRMED`.

Example execution event:

```json
{
  "command_id": "cmd-0001",
  "device_id": "8857212f1440",
  "status": "EXECUTED",
  "t_ms": 123600
}
```

Example confirmation event:

```json
{
  "command_id": "cmd-0001",
  "device_id": "8857212f1440",
  "status": "CONFIRMED",
  "actual_state": "OFF",
  "t_ms": 123800
}
```

Example failure event:

```json
{
  "command_id": "cmd-0001",
  "device_id": "8857212f1440",
  "status": "FAILED",
  "actual_state": "ON",
  "reason": "sensor_mismatch",
  "t_ms": 124600
}
```

Defined failure reasons:

- `sensor_mismatch`
- `actuator_error`

The device must never report `CONFIRMED` unless the sensor reading agrees with the requested state.

`EXECUTED` confirms that the output operation was attempted successfully. It is not proof that the physical disconnect reached its requested state.

## 6. Retained state payload

Topic:

`solar/v1/<device_id>/state`

The state message is published with QoS 1 and retained.

Example:

```json
{
  "device_id": "8857212f1440",
  "actual_state": "OFF",
  "desired_state": "OFF",
  "last_command_id": "cmd-0001",
  "last_result": "CONFIRMED",
  "boot_count": 3,
  "reset_reason": 3,
  "uptime_s": 512,
  "csq": 27,
  "rssi_dbm": -59,
  "heap": 238000
}
```

Fields:

- `device_id`: Device identifier.
- `actual_state`: Latest sensor-derived state.
- `desired_state`: Most recently requested state.
- `last_command_id`: Identifier of the latest processed command, or an empty string if none exists.
- `last_result`: Latest command result, or `NONE` before any command has completed.
- `boot_count`: Persistent boot counter stored in NVS.
- `reset_reason`: Reset reason reported by ESP-IDF.
- `uptime_s`: Device uptime in seconds.
- `csq`: Cellular signal quality, when available.
- `rssi_dbm`: Estimated RSSI in dBm, or JSON `null` when unavailable.
- `heap`: Free heap memory in bytes.

The initial state of a new device is intended to be `ON` (solar connected), subject to the boot-state decision in Section 9.

The retained state is the most recently reported state, not a substitute for live sensor telemetry or a transactional command history.

## 7. Mock sensor debug interface

Topic:

`solar/v1/<device_id>/debug`

This topic is enabled only for Phase 1 testing.

Supported payloads:

- `stuck_on`: Force the mock sensor to report `ON`.
- `stuck_off`: Force the mock sensor to report `OFF`.
- `normal`: Restore normal mock-sensor behavior.

The mock sensor normally reports the actuator's commanded state. The forced modes simulate a sensor or actuator disagreement so that the firmware's failure path can be tested.

Debug messages do not represent production commands and must not be exposed as an enabled control mechanism in production.

## 8. Hardware abstraction interface

Component 1 will implement the real hardware behind the same interface used by the Phase 1 mock.

### Actuator

```c
esp_err_t actuator_init(void);
esp_err_t actuator_set(phys_state_t state);
```

The `phys_state_t` values are:

- `PHYS_STATE_ON`: Solar connected.
- `PHYS_STATE_OFF`: Solar disconnected.
- `PHYS_STATE_UNKNOWN`: Invalid or unknown state; not a valid actuator target.

`actuator_set()` returns `ESP_OK` when the requested output operation succeeds, or an error when it fails.

The implementation must not silently treat `PHYS_STATE_UNKNOWN` as a valid target.

### Sensor

```c
esp_err_t sensor_init(void);
phys_state_t sensor_read_physical_state(void);
```

The sensor returns `PHYS_STATE_ON`, `PHYS_STATE_OFF`, or `PHYS_STATE_UNKNOWN` when a reading is invalid or unavailable.

The target read time is well under 50 ms.

The Phase 1 mock sensor reads the actuator's commanded state unless the debug interface forces a different reading.

The Phase 2 hardware sensor must report the measured physical state, not simply mirror the commanded output.

## 9. Decisions requiring agreement

The following decisions must be discussed with the project supervisor and Component 1 before the real actuator is integrated.

### 9.1 State after reboot

Proposed Phase 1 behavior: restore the last confirmed state from NVS and apply it on boot.

Question: Does the real SSR preserve its physical state when the ESP32 resets, and is restoring the previous state compatible with Component 1's requirement that the device never restores itself automatically?

The real hardware must not be integrated until this behavior is agreed and the electrical fail-safe behavior is documented.

### 9.2 Initial state of a new device

Proposed default: `ON` (solar connected).

Question: Is this the agreed safe default for a newly commissioned device, including the behavior during reset, brownout, and firmware startup?

The physical default must be approved by the hardware and safety design, not inferred solely from the mock LED behavior.

### 9.3 Meaning of execution and confirmation

Proposed definitions:

- `EXECUTED`: The actuator output operation succeeded.
- `CONFIRMED`: The sensor agrees with the requested state.
- `FAILED`: The actuator operation failed or the sensor did not confirm the requested state.

Component 3 must use these definitions when interpreting device events.

### 9.4 Sensor fault behavior

Question: What should the real system do if the sensor returns `UNKNOWN`, remains unavailable, or disagrees with the actuator output?

The Phase 1 behavior is to report `FAILED` rather than claim success.

### 9.5 Command timing fields

Phase 1 does not enforce `issued_at` or `expires_at`. Phase 2 will define expiry enforcement, stale-command handling, duplicate detection, retries, and reconciliation.

## 10. Phase 1 scope and limitations

Phase 1 demonstrates the basic command lifecycle with a mock actuator and mock sensor.

It does not yet guarantee:

- Exactly-once command execution.
- Duplicate-command suppression.
- Reliable recovery of commands after an offline period.
- Rejection of expired commands.
- Reconciliation between backend intent and measured device state.
- Safe physical behavior during reset or power failure.

Those topics require further protocol, firmware, and hardware work in Phase 2.

## 11. Acceptance criteria

This contract is ready for implementation when:

1. Component 1 and Component 3 have reviewed the topic and payload definitions.
2. The meanings of `ACKNOWLEDGED`, `EXECUTED`, `CONFIRMED`, and `FAILED` are agreed.
3. The initial and reboot state decisions have been raised with the supervisor and hardware teammate.
4. The mock implementation and tests are understood to be a Phase 1 simulation, not proof of real SSR behavior.

## Addendum: firmware update (OTA) messages

Additive; switching commands are unchanged. See `OTA.md` for the full description.

- `cmd` may carry `{"type":"OTA", ...}` instead of a switching command (fields: `command_id`
  `ota-xxxxxxxx`, `device_id`, `issued_at`, `expires_at`, `version`, `size`, `sha256`, `url`, optional
  `manifest_url`). The device expiry rules are the same (trusted time required).
- Replies use the existing `ack` and `event` topics and the existing status names:
  `ACKNOWLEDGED`, `EXECUTED` (downloaded and verified, rebooting), `CONFIRMED` (new image healthy),
  `FAILED` + `reason`. OTA replies carry `"type":"OTA"` and extra fields (`version`, `fw_old`, `slot`,
  `bytes`, `evidence`).
- `state` gains `fw` (running version), `ota` (idle/downloading/verifying/rebooting) and `ota_pct`.
