# Integrated firmware: cellular/MQTT project + physical SSR and sensors

## v2 changes after the 2026-12-04 review (read this first)
Three files changed: `components/edge_node/edge_node.c`, `components/edge_node/edge_node.h`,
`components/safety_manager/safety_manager.c`. Nothing else, no contract or topic change.
1. **OFF evidence on the bench.** "No grid" was judged from the voltage measured AFTER the cut. With the
   voltage module on the lamp side of the SSR (the bench), that reading is always 0 V, so every OFF with a
   lit lamp was classed "weak" and reported FAILED `off_not_verifiable`. It is now judged from the voltage
   BEFORE the cut (`voltage_before_v`). Weak still means: current already ~0 A, or 0 V before the cut.
2. **Stale OFF record after an expiry.** The boot "migration" re-created an OFF intent from the old
   last-confirmed record after every reboot (that record is not cleared when an OFF expires). The SSR then
   stayed OFF until SNTP trusted the time, for ever without coverage. The migration block was removed;
   the persisted OFF-intent record is the only source of an OFF decision at boot.
3. Verification: these two behaviours were reproduced and fixed with a host-side test using stub HAL, NVS
   and network code (7 safety scenarios plus 3 evidence scenarios). That is **logic only**: v2 has NOT been
   compiled with ESP-IDF and NOT run on hardware.

(The text below is the original handover. Where it says weak evidence = "grid reads 0 V", read "grid read 0 V
before the cut".)

## Status of each claim (read this first)
| Item | Status |
|---|---|
| Friend's standalone ESP-IDF code works | **Not verified by me.** His README states it was "not yet compiled against ESP-IDF 6.1 or run on hardware". Treated as his responsibility. |
| Combined project compiles | **Done** in my sandbox: ESP-IDF v6.1.1, target esp32, 0 compiler warnings, app 0xC6D00 bytes (22 % of the 1 MB app partition free). `managed_components` were replaced by GitHub copies of esp-mqtt, esp-modem, cJSON (latest versions), so rebuild on your machine to confirm. |
| Static review against the requirements | Done by reading the code (see "Safety rules" below). |
| Boot, PPP, MQTT, cloud commands on the combined firmware | **NOT tested yet.** Needs your hardware. |
| Physical SSR/sensor behaviour | **NOT tested yet.** Needs your hardware and your explicit decision to switch. |

## What changed
Retained unchanged: `net`, `mqtt_link`, root `CMakeLists.txt`, all topics, payloads, backend.

Replaced (friend's real versions): `actuator_hal`, `sensor_hal`. Added (friend's): `edge_node`.

Modified: `actuator_hal` (init is idempotent), `sensor_hal` (unicore guard; mock modes refused unless `SENSOR_ALLOW_MOCK_MODES`), `edge_node` (trip limit/count/status interval in menuconfig, pre-trip hook, `sensor_error` flag, stack 6144), `state_store` (additive: trip latch, OFF intent, maintenance token), `cmd_manager` (mock execution/verification replaced by `safety_manager`; extra evidence fields in CONFIRMED/FAILED events; physical actual state; debug topic default off), `main` (SSR LOW first, old mock restore removed, hardware start task, extra /state fields, prompt /state after changes).

New: `safety_manager` (owner of every switching decision).

## Hardware assumptions
SSR GPIO13 (HIGH = ON), current clamp GPIO34, voltage module GPIO35 (verified in his Kconfig/source). Modem UART GPIO17/18 and the optional modem power GPIO are checked at compile time: any overlap stops the build. **Wire a pull-down (about 10 kOhm) on the SSR input** so the load is open before the firmware starts.
The voltage module's position is **not assumed** to be on the load side (see `SAFETY_VOLTAGE_SENSOR_LOAD_SIDE`).

## Safety rules as implemented
* Boot: SSR LOW first; sensor noise floors measured (about 7 s) with the SSR OFF, before the modem starts; then: trip latched -> OFF; OFF intent present and time untrusted -> OFF; trusted and unexpired -> OFF; trusted and expired -> ON; none -> ON.
* OFF: intent saved to NVS first, then cut (up to 4 attempts, current < 0.10 A). Strong evidence = current was flowing before; weak = it was already ~0 A or the grid reads 0 V. Default: weak -> `FAILED` `off_not_verifiable` (SSR still OFF). Bench setting `SAFETY_WEAK_OFF_CONFIRMS=y` reports `CONFIRMED` with `"evidence":"weak"`.
* ON: refused (`FAILED safety_trip_latched`) while a trip is latched. Otherwise SSR HIGH, settle, then: load-side mode -> `CONFIRMED` if voltage >= `SAFETY_ON_MIN_VOLTAGE_V`; default mode -> `CONFIRMED` only if current > 0.10 A, else `FAILED on_not_verifiable` (output stays ON). Zero current alone never fails ON in load-side mode.
* Trip: 253 V (menuconfig), 3 readings in a row, only while ON. Latched in RAM and NVS **before** the cut; reboots, voltage recovery and cloud ON cannot clear it. Local event `LOCAL_TRIP` (id `local-trip-...`) is published if MQTT is up; `/state` always shows `trip_latched`.
* Runtime expiry: a 1 s task restores ON only if the persisted OFF intent exists, no trip is latched, time is trusted and `now >= expires_at`; it re-checks under the same lock used by commands, so a newer command always wins. Event `AUTO_RESTORE`.
* Note: dashboard commands are valid for 300 s, so an OFF **returns to ON by itself after about 5 minutes** (existing project rule).
* Reporting: ACK is still published before execution. `EXECUTED` is published after the physical switch and measurements finish, immediately followed by `CONFIRMED`/`FAILED`. `/state` gains `sensors_valid, voltage_v, current_a, trip_latched, trip_count, off_active, off_expires_at, cut_fault`.

## Clearing a latched trip (maintenance, no reset button)
`idf.py menuconfig` -> Safety manager -> maintenance token: enter a NEW value (e.g. `clear-2026-12-02-a`), build, flash once. The latch is cleared at that boot only if the token differs from the last one used. Use another value next time.

## Build, flash, monitor (Windows PowerShell, ESP-IDF v6.1)
```
cd C:\Users\user\Desktop\esp32_ppp_cellular
# keep your own copy first
Copy-Item -Recurse . ..\esp32_ppp_cellular_backup
# then copy the files from the ZIP over the project (main\, components\, sdkconfig.defaults)
# production setting: mock debug topic OFF in YOUR existing sdkconfig
(Get-Content sdkconfig) -replace '^CONFIG_CMD_DEBUG_TOPIC=y','# CONFIG_CMD_DEBUG_TOPIC is not set' | Set-Content sdkconfig
idf.py reconfigure
idf.py menuconfig        # check Safety manager and Component 1 menus; set the load-side option only if wiring proves it
idf.py build
idf.py -p COM5 flash monitor   # use your COM port
```
Your existing sdkconfig keeps your broker, credentials and APN. If the build says the app is too large, the default 1 MB partition is almost full (22 % free).

## One focused validation
1. **Boot** (serial): `SSR output` first, noise floors, `SAFETY MANAGER READY`, `STARTUP DECISION`, then the usual PPP / SNTP / MQTT lines. Check the `Edge node` status lines show plausible voltage/current.
2. **Cloud, read-only**: dashboard shows ONLINE with heartbeat; after login open `https://solarguard.duckdns.org/api/devices/8857212f1440/state`: `payload` must contain `voltage_v`, `current_a`, `trip_latched:false`.
3. **Authorized switching** (only after you approve it, with a safe load): send OFF then ON from the dashboard. Expect ACK, EXECUTED and CONFIRMED (strong evidence needs a load drawing current). Look at the events for `evidence`, `current_before_a`, `current_after_a`. A `FAILED` with `on_not_verifiable` or `off_not_verifiable` is the designed honest outcome when the evidence is missing.
4. **Local safety independence** (optional, only with a safe test setup): disable cloud access, confirm serial shows the local logic running; never create real over-voltage.

Not changed: the backend and dashboard (they ignore/keep the extra fields; the dashboard does not display voltage/current).
