# Study copy of the Component 4 firmware image

`native_ota_study.bin` (856,064 bytes, SHA-256 in `native_ota_study.sha256.txt`) is built from exactly the same
source and settings as release v65, with every test switch at its normal value. Two differences:
- the bench Wi-Fi name and password are empty (they are compiled into every bench image, so a real release
  cannot be shared as it is);
- the version is the text `65-study`, not a number, so no board will ever install it as an update (BAD_VERSION).

It is the **bench** firmware (Wi-Fi, GPIO26/GPIO27 test wiring), not firmware for the 4G node. Do not flash it
on the Component 1+2 board. The node firmware will be the unified build after integration.

`example_v65.desc.txt` is the real signed update description of release v65. It shows the format; it belongs to
v65, not to this study file (its size and SHA-256 lines do not match the study image).

## File layout (measured from this exact file)
```
offset     size        part
0x000000   24 B        image header: magic 0xE9, 7 segments, SPI DIO, entry 0x400819E8, chip rev 3.01-3.99,
                       "hash appended" = 1
0x000018   8 B + 136,552 B   segment 0  DROM  read-only data, mapped from flash      (load 0x3F400020)
0x000020     256 B     app description (inside segment 0): magic 0xABCD5432, version "65-study",
                       project "native_ota", build date/time, ESP-IDF v6.1, ELF SHA-256
0x021588   8 B + 17,592 B    segment 1  DRAM  data copied into RAM                    (load 0x3FFB0000)
0x025A48   8 B + 42,440 B    segment 2  IRAM  code copied into RAM                    (load 0x40080000)
0x030018   8 B + 595,928 B   segment 3  IROM  program code, mapped from flash         (load 0x400D0020)
0x0C17F8   8 B + 41,260 B    segment 4  IRAM  code copied into RAM                    (load 0x4008A5C8)
0x0CB92C   8 B + 40 B        segment 5  RTC slow memory                               (load 0x50000000)
0x0CB95C   8 B + 18,028 B    segment 6  padding, so the signature starts on a 4 KB boundary
0x0CFFDF   1 B         checksum (XOR of all segment data)
0x0CFFE0   32 B        SHA-256 of everything before it (bytes 0x000000-0x0CFFDF)
0x0D0000   4,096 B     signature sector (secure boot v2 format):
                         magic 0xE7, version 2, SHA-256 of the image (bytes 0x000000-0x0CFFFF),
                         RSA-3072 public key (exponent 65537), RSA-PSS signature (384 B), CRC32,
                         rest of the sector 0xFF
total      856,064 B   (unsigned image 851,968 B + 4,096 B signature sector)
```
All internal values were checked: the appended SHA-256 matches, the image digest in the signature sector
matches, the signature block's CRC32 matches.

## How a board on Component 4 firmware checks an image like this
| Order | Check | Uses | Refusal event |
|---|---|---|---|
| 1 | Description: format, release + test ECDSA signatures, device type, expiry, sequence number | `.desc.txt` | DESC_FORMAT, SIG, WRONG_TARGET, EXPIRED, SEQ_OLD |
| 2 | Version rules: newer than running, not below the floor, not failed before | `version=` line | DOWNGRADE, BELOW_FLOOR, FAILED_BEFORE, SAME_VERSION |
| 3 | Announced size = signed size; byte counter stops at the signed size; download deadline | `size=` line | SIZE_MISMATCH, TOO_BIG, DEADLINE, INCOMPLETE |
| 4 | Version in the image header (app description) = signed version | app description | MISMATCH |
| 5 | SHA-256 of all downloaded bytes = signed SHA-256 (before the boot switch) | `sha256=` line | HASH_MISMATCH |
| 6 | ESP-IDF image check + RSA signature against the key of the running firmware | segments, signature sector | VALIDATION |
| 7 | First boot: probation guard + actuation self-test; otherwise the bootloader returns to the old image | new image | ROLLBACK |

## Description format (`example_v65.desc.txt`)
```
c4m=1                      format version
device=solargrid-c4-esp32  board type it is for
version=65                 must equal the version inside the image
size=856064                exact image size in bytes
sha256=...                 SHA-256 of the whole image file
seq=12                     release counter; the board refuses anything lower than the highest it has seen
issued=... expires=...     Unix time; valid 30 days
tests=...                  SHA-256 of the release gate evidence (5 first-boot runs on the real board)
sig_release=...            ECDSA P-256 (raw r||s, hex) over all lines above: release manager approval
sig_test=...               ECDSA P-256 over the same lines: proof the image passed the gate
```
