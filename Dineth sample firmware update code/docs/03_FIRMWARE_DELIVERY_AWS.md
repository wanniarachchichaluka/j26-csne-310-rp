# 03 Firmware delivery: Component 4 laptop -> AWS -> nodes

```
 LAPTOP (Component 4 release station)     AWS                                   NODE (own 4G modem)
 pipeline.py:                             S3 bucket (private)
  build -> gate on the bench board          + CloudFront (HTTPS)
  -> test signature                       fw/native_ota.bin
  -> review + release signature   upload  fw/native_ota.desc.txt
  -> publish ------------------------->
                                          EC2: MQTT broker + backend
                                           (later: Component 4 rollout controller)
                                           -- ota/cmd {"action":"check"} -->   1 trigger
                                                                               2 GET description (HTTPS)
                                                                               3 check both signatures, device,
                                                                                 freshness, version, floor
                                                                               4 GET image (HTTPS), size + SHA-256
                                                                               5 RSA check, first boot, self-test
                                           <-------- ota/result -----------    6 result
```

## What is sent
| File | Size | Protection |
|---|---|---|
| `native_ota.bin`: the application image only (not bootloader or partition table) | about 0.86 MB | RSA-3072 signature at its end, checked before the boot switch |
| `native_ota.desc.txt`: version, size, SHA-256, sequence number, expiry, test-evidence hash | about 460 bytes | two ECDSA signatures (test key + release key) |
| MQTT trigger | a few bytes | none needed |

## Who does what
- **Component 4**: builds, tests on the real board, signs (keys stay on the laptop), uploads to S3, later decides which boards are triggered when (rollout controller).
- **AWS**: stores and serves the two files over HTTPS; the broker carries the trigger and the result. If any of these is compromised, an attacker still cannot make a board accept an update; it can only hold updates back, which the description's expiry exposes.
- **Node**: pulls the files itself over its own 4G link (the cloud never pushes the image).
- **Component 2**: the MQTT topics (`02_MQTT_OTA_TOPICS.md`) and the backend forwarding `ota/result`.

## Data per update
About 0.86 MB per board per installed update, plus about 0.5 KB per check.
