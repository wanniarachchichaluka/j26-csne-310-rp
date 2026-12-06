# Component 4 (Secure OTA Fleet Management and Rollback): files for integration

From: Dineth (Component 4). For: Component 2 (Chaluka). Date: 6 Dec 2026.

Component 4 updates the node firmware over the air, safely: a new image is installed only if it is signed,
complete and fresh, and it is kept only if it proves on its first boot that it can still switch the relay.
Otherwise the board returns to the previous image by itself.

## Read in this order
1. `docs/01_INTEGRATION_GUIDE.md`: how Component 4 fits into the unified Component 1+2 firmware
   (start-up order, new component `c4_ota`, the one safety-manager function it needs, configuration).
2. `docs/02_MQTT_OTA_TOPICS.md`: the two new MQTT topics and their payloads (contract v1.0 -> v1.1).
3. `docs/03_FIRMWARE_DELIVERY_AWS.md`: how a release goes from the Component 4 laptop through AWS to the boards.
4. `evidence/E1_report.md`: measured result of the actuation self-test on the real board (364 runs).

## Folder contents
| Path | What it is |
|---|---|
| `firmware/main/native_ota_example.c` | Current Component 4 firmware (bench version, ESP-IDF 6.1). Contains test switches (fault injection, mutants) that are OFF by default |
| `firmware/main/c4_desc.c`, `c4_desc.h` | Parser and ECDSA (PSA) check of the signed update description; portable C |
| `firmware/main/CMakeLists.txt`, `Kconfig.projbuild`, `idf_component.yml` | Build files of the bench project |
| `firmware/main/keys/*.bin`, `*.pem` | **Public** keys embedded in the firmware (release key fingerprint 07b319044ae30d86, test key b2eec70f193583f9). Public keys are safe to share |
| `firmware/proposed_config/partitions.csv` | Proposed two-OTA-slot partition table for the unified firmware |
| `firmware/proposed_config/sdkconfig.component4.defaults` | The configuration options Component 4 needs |

## Not included, on purpose
- Private keys and the RSA image signing key (they never leave the Component 4 release station).
- The bench `sdkconfig` (it contains local network credentials).
- The bench and release tools (`bench.py`, `pipeline.py`, ...): they run on the Component 4 laptop; ask if you want to see them.

## Status of this code
- Tested on the Component 4 bench ESP32 (GPIO loopback in place of the relay): attack bench with 33 scenarios
  and 18 mutants all passed; E1 comparison done; first release v65 built, gated, signed, published and installed over OTA.
- **Not yet integrated** with the Component 1+2 firmware: the integration steps are in `docs/01_INTEGRATION_GUIDE.md`.
- The bench file is one large example program; for integration it is split into an ESP-IDF component `c4_ota` (Component 4 does this).
