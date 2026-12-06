# 01 Integration guide: Component 4 in the unified Component 1+2 firmware

Based on the Component 1+2 project `esp32_ppp_cellular` (integration v2, 4 Dec 2026), read only.

## 1. What Component 4 needs from the unified firmware
| Need | Provided by | Notes |
|---|---|---|
| Switch the relay during the first-boot self-test | `safety_manager` (Component 1) | One new function, section 4. Component 4 never drives GPIO13 directly |
| Read back the real relay state | voltage module GPIO35 (load side) + current clamp GPIO34 | Voltage on the load side proves ON/OFF even with no current (night) |
| IP connection for HTTPS downloads | `net` (A7670, PPP) | Download only when `net_is_up()` |
| Trusted time for the freshness check | `net_time_is_trusted()`, `net_get_trusted_utc_time()` | Component 4 stops starting its own SNTP client (two SNTP clients cannot run) |
| Update trigger and result reporting | `mqtt_link` | Two new topics, see `02_MQTT_OTA_TOPICS.md` |
| Persistent storage | `state_store_init()` (NVS, never erased) | Component 4 keeps its own NVS namespace `c4rec`; its old erase-on-error code is removed |

## 2. New component `components/c4_ota`
Component 4 moves out of `main/` into its own ESP-IDF component with this interface:

```c
/* c4_ota.h */
esp_err_t   c4_boot(void);             /* after state_store_init(): boot event, update record,
                                          interrupted-probation detection. Never switches. */
esp_err_t   c4_probation(void);        /* after safety_manager_startup_restore(), before net_start():
                                          only for a new image (PENDING_VERIFY): guard + self-test ->
                                          CONFIRMED (keep) or ROLLBACK (return to previous image) */
esp_err_t   c4_update_start(void);     /* after mqtt_link_start(): subscribe ota/cmd, start update task */
void        c4_handle_mqtt(const char *topic, const char *payload, size_t len);  /* from mqtt_message_callback */
const char *c4_fw_version(void);       /* for the retained state message */
uint32_t    c4_fw_floor(void);         /* lowest version this board may still install */
```

| Bench code (`native_ota_example.c`) | Goes to | Change |
|---|---|---|
| update record, retry, freshness floors (`rec_*`, `retry_*`, `fresh_*`) | `c4_ota/c4_record.c` | none |
| description fetch and checks (`desc_stage`), download, size/hash checks (`ota_example_task`) | `c4_ota/c4_update.c` | HTTPS with the certificate bundle (`esp_crt_bundle_attach`, as `net_selftest` does); trigger from MQTT; time from `net` |
| `c4_desc.c/.h` | `c4_ota/` | none |
| probation guard, boot classification (`probation_guard_task`, `reset_cause`, app_main boot part) | `c4_ota/c4_boot.c` | none |
| actuation self-test (`relay_*`, `actuation_*`) | **replaced** by `safety_manager_selftest()` | section 4 |
| BOOT-button check, `CURTAIL` serial command, mutants, fault switches | not moved | bench only |
| `example_connect()` (Wi-Fi), Wi-Fi settings | not moved | the unified firmware uses 4G |

## 3. Start-up order
```
app_main
 |- actuator_hal_init()                  SSR OFF first (existing)
 |- state_store_init()                   NVS (existing)
 |- c4_boot()                         <- Component 4, no switching
 '- hardware_start_task
     |- cmd_manager_init()               sensors + noise-floor calibration (existing)
     |- edge_node_init(), safety_manager_init(), safety_manager_startup_restore()   (existing)
     |- c4_probation()                <- Component 4: self-test of a NEW image through the safety manager
     |- net_start()                      4G / PPP (existing)
     '- stage6_start_task -> mqtt_link_start() ... -> c4_update_start()   <- Component 4
```
The update decision must not depend on 4G (PPP can take up to 180 s) and must finish before any command can
switch the relay, so it runs before `net_start()`.

## 4. The one function Component 4 needs in `safety_manager`
```c
typedef enum {
    SM_SELFTEST_PASS = 0,
    SM_SELFTEST_CMD_FAULT,        /* actuator_hal did not take the commanded state (firmware fault) */
    SM_SELFTEST_NO_OFF,           /* commanded OFF, sensors still show ON                         */
    SM_SELFTEST_NO_ON,            /* commanded ON, sensors still show OFF                          */
    SM_SELFTEST_NOT_ALLOWED,      /* trip latched or OFF intent active: switching ON is forbidden  */
    SM_SELFTEST_SENSORS_INVALID,  /* no valid readings / no grid voltage: cannot decide            */
} sm_selftest_result_t;

/* Switch OFF and ON `cycles` times under the safety manager's lock, check each step with the sensors
 * (load-side voltage first, current as supporting evidence), restore the state found before the test.
 * Never runs while a trip is latched or an OFF intent is active. Blocks about 1-3 s. */
sm_selftest_result_t safety_manager_selftest(int cycles, int *duration_ms);
```
Component 4 maps the result to its events: PASS -> CONFIRMED; CMD_FAULT / NO_OFF / NO_ON -> ROLLBACK;
NOT_ALLOWED / SENSORS_INVALID -> not counted as a bad image (retry later, like an interrupted probation).

## 5. Configuration (see `firmware/proposed_config/`)
- Partition table: two OTA slots of 1.94 MB, no factory slot (`partitions.csv`). The current single-app table cannot be updated over the air.
- Bootloader app rollback ON; signed updates ON (RSA, without hardware secure boot); version from config; `-Os`.
- The bootloader and the partition table cannot change over the air: **every board needs one USB flash** of the first OTA-capable firmware. That first image must be a signed release build from Component 4 (the board takes its trusted key from the running image).
- Development builds by other members: unsigned, flashed over USB, as today.
- Device type in the description: `solargrid-node-esp32` (the bench uses `solargrid-c4-esp32`), so bench descriptions are refused by field boards.

## 6. Decisions for the team
| # | Question | Component 4 proposal |
|---|---|---|
| 1 | A curtailment (OFF intent) or a latched trip is active when an update is offered | Do not install: `UPDATE_REFUSED reason=CURTAILED`, try again later. If a new image boots while one is active: self-test NOT_ALLOWED -> retry, never "bad image" |
| 2 | Probation guard (30 s) vs sensor calibration (about 7 s) before the self-test | Start the guard at `c4_probation()`; measure on the board |
| 3 | Download deadline (120 s, set for Wi-Fi) | Measure an 856 KB download over the A7670 and set it with margin |
| 4 | MQTT contract change v1.0 -> v1.1 | Component 2 owns the contract; Component 4 supplies `02_MQTT_OTA_TOPICS.md` |
| 5 | Number of self-test cycles on the real SSR and inverter | 1-2 cycles; settle times measured on the unified board |
| 6 | Broker on `mqtt://...:1883` (no TLS) | Not needed for updates (the trigger carries no trust), but ON/OFF commands travel unencrypted: worth moving to 8883 with TLS |

## 7. Integration steps
1. Component 1+2 v2 runs on the hardware (its own document says it is not yet compiled or run).
2. Agree the decisions in section 6 and the configuration in section 5.
3. Component 4 creates `components/c4_ota` and the `safety_manager_selftest()` proposal; build; one USB flash.
4. Gate and key attack scenarios re-run on the unified board; then AWS delivery end to end (integration test IT-08).
