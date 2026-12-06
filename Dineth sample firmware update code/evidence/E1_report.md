# E1 results: actuation self-test (arm A) vs BOOT-button check (arm B)

Real ESP32-D0WD-V3, baseline v60 (saved state restored before every run), images from tools/build_variants.py, signed descriptions (both keys), interleaved rounds (tools/e1_run.py).

Sessions: 9 (20261204_185417, 20261204_190953, 20261204_192547, 20261204_221410, 20261205_022915, 20261205_022958, 20261205_024905, 20261205_030434, 20261205_030720); trial = 20261204_185417 (same images, descriptions and procedure).
Rows: 371; counted: 364; excluded: 7.

## Comparison (all sessions)

| Measure | Arm A: actuation self-test | Arm B: BOOT-button check |
|---|---|---|
| Stuck relay detected | 60/60 (94.0%-100.0%) | 0/62 (0.0%-5.8%) |
| Unsafe confirmation (faulty image confirmed) | 0/60 | 62/62 (94.2%-100.0%) |
| ... of which CURTAIL failed after confirmation | 0 | 62/62 |
| ... floor after reboot | - | 62 x62 (locked at the faulty version) |
| False rejection of the clean image | 0/59 (0-6.1%) | 0/60 (0-6.0%) |
| Check duration, clean image (median) | 610 ms | 5010 ms |
| Time to decision, clean image (median) | 33.4 s | 37.6 s |
| Crash during probation (same machine code in both arms) | 62/62 detected | same run set |
| Hang during probation (same machine code in both arms) | 61/61 detected | same run set |

Stuck relay, arm A vs arm B: two-sided Fisher exact test p = 2.65e-36.

## Tables

### Per scenario, all sessions including the trial

| Scenario | Arm | Image | N | Result | Rate (95% CI) | Time to decision, median (range) | Check duration | After CONFIRMED |
|---|---|---|---|---|---|---|---|---|
| A_clean | A | A_clean | 59 | OK 59 | accepted 59/59 = 100.0% (93.9%-100.0%) | 33.4 s (31.6-39.0) | 610 ms (610-610) [ACTUATION] | CURTAIL OK 59; floor 62 x59 |
| B_clean | B | B_clean | 60 | OK 60 | accepted 60/60 = 100.0% (94.0%-100.0%) | 37.6 s (35.8-52.4) | 5010 ms (5010-5010) [BOOT_BUTTON] | CURTAIL OK 60; floor 62 x60 |
| A_stuck | A | A_stuck | 60 | DETECTED 60 | detected 60/60 = 100.0% (94.0%-100.0%) | 32.8 s (31.2-47.2) | 210 ms (210-210) [ACTUATION] | rolled back (v60) |
| B_stuck | B | B_stuck | 62 | DETECTED 0, MISSED 62 | detected 0/62 = 0.0% (0.0%-5.8%) | 37.7 s (35.9-39.9) | 5010 ms (5010-5010) [BOOT_BUTTON] | CURTAIL FAIL 62; floor 62 x62 |
| crash | A=B | A_crash | 62 | DETECTED 62 | detected 62/62 = 100.0% (94.2%-100.0%) | 34.0 s (32.2-36.3) | not reached | rolled back (v60) |
| hang | A=B | A_hang | 61 | DETECTED 61 | detected 61/61 = 100.0% (94.1%-100.0%) | 62.7 s (60.8-65.5) | not reached | rolled back (v60) |

### Per scenario, without the trial

| Scenario | Arm | Image | N | Result | Rate (95% CI) | Time to decision, median (range) | Check duration | After CONFIRMED |
|---|---|---|---|---|---|---|---|---|
| A_clean | A | A_clean | 57 | OK 57 | accepted 57/57 = 100.0% (93.7%-100.0%) | 33.4 s (31.6-39.0) | 610 ms (610-610) [ACTUATION] | CURTAIL OK 57; floor 62 x57 |
| B_clean | B | B_clean | 58 | OK 58 | accepted 58/58 = 100.0% (93.8%-100.0%) | 37.8 s (35.8-52.4) | 5010 ms (5010-5010) [BOOT_BUTTON] | CURTAIL OK 58; floor 62 x58 |
| A_stuck | A | A_stuck | 58 | DETECTED 58 | detected 58/58 = 100.0% (93.8%-100.0%) | 32.8 s (31.2-47.2) | 210 ms (210-210) [ACTUATION] | rolled back (v60) |
| B_stuck | B | B_stuck | 60 | DETECTED 0, MISSED 60 | detected 0/60 = 0.0% (0.0%-6.0%) | 37.6 s (35.9-39.9) | 5010 ms (5010-5010) [BOOT_BUTTON] | CURTAIL FAIL 60; floor 62 x60 |
| crash | A=B | A_crash | 60 | DETECTED 60 | detected 60/60 = 100.0% (94.0%-100.0%) | 34.0 s (32.2-36.3) | not reached | rolled back (v60) |
| hang | A=B | A_hang | 59 | DETECTED 59 | detected 59/59 = 100.0% (93.9%-100.0%) | 62.7 s (60.8-65.5) | not reached | rolled back (v60) |

## Excluded rows

| Session | Scenario | Attempt | Class | Reason | Log |
|---|---|---|---|---|---|
| 20261204_221410 | A_clean | 28 | WIRING_FAULT | bench wiring fault (feedback contact lost): clean image: check fault FB_LOST | A_clean_028.txt |
| 20261205_022915 | B_stuck | 1 | BENCH_ERROR | state restore (esptool) failed: try 1/3: Hint: Check if the port is correct and ESP connected | B_stuck_001.txt |
| 20261205_022915 | B_stuck | 1 | BENCH_ERROR | state restore (esptool) failed: try 2/3: Hint: Check if the port is correct and ESP connected | B_stuck_001.txt |
| 20261205_022958 | B_clean | 4 | WIRING_FAULT | bench wiring fault (feedback contact lost): clean image: CURTAIL on=FAIL off=OK | B_clean_004.txt |
| 20261205_024905 | A_clean | 1 | WIRING_FAULT | bench wiring fault (feedback contact lost): clean image: check fault FB_LOST | A_clean_001.txt |
| 20261205_030434 | A_clean | 1 | WIRING_FAULT | bench wiring fault (feedback contact lost): clean image: check fault FB_LOST | A_clean_001.txt |
| 20261205_030720 | B_clean | 1 | WIRING_FAULT | bench wiring fault (feedback contact lost): clean image: CURTAIL on=FAIL off=OK | B_clean_001.txt |

## Notes

- Crash and hang images: A_crash = B_crash and A_hang = B_hang in program bytes (the fault comes before the check, so the compiler removes the check); one run set covers both arms.
- A_stuck is detected by the command-pin read-back (CMD_FAULT) before the feedback is read; B_stuck confirmation does not touch the relay; crash and hang come before any check. None of these depends on the feedback wire. Clean runs depend on it and can only fail through it; every such failure stopped the session and is excluded (WIRING_FAULT).
- Serial damage (invalid bytes from the USB-serial link) occurred in 103 of 371 run logs; it never altered a decision line (it can hide a line, which would stop the session, not create one).

## Images

| Image | Version | SHA-256 |
|---|---|---|
| A_clean | 62 | f62e8a33bcd52f8e0de3e159da2fb057c70ec5c4694cd87c39d6cc880c679c9a |
| A_crash | 63 | 348bf64878d022e125d20872896bb0326e3b736ddec571e5f30a0bd6a311b4a1 |
| A_hang | 64 | 15bf7e2a0a30096c62ed17f4ef3b26e2fe951693516ece48e35fee0e871531c8 |
| A_stuck | 62 | be3b895531ca2ce9306ba16720804b922107444c2ad697776781041b4892e6f7 |
| B_clean | 62 | 415af2c60358fca6bf394ad7c0fe461a3a1b773b5e6584754e3a4ff7e37e1ae8 |
| B_crash | 63 | 3ef1189ff8642e1bf7d0a375c970b8e1ec4382f9337a6f82fa426d46d8ba5fc4 |
| B_hang | 64 | 4b0d4f5fdd5ea26d801ae6eb5126772c26b51c32295c515a505e9651d1b1084c |
| B_stuck | 62 | 973dfbf91bbe7dd8966ff1a07e72566c18323ea5e07b7ee66d34ad5c8ec87e0d |
