"""One-time helper: switch an EXISTING sdkconfig to the OTA layout.

Your sdkconfig keeps all your own settings (broker URI, APN, pins, ...). This script only
changes the lines that decide flash size, partition table and bootloader rollback:

    flash size 4 MB, custom partition table "partitions.csv" (two OTA slots), app rollback ON.

Run it from the project folder (the one that contains sdkconfig), then reconfigure:

    python tools\\ota_enable_config.py
    idf.py reconfigure

A backup is written to sdkconfig.before-ota. Running it twice is harmless.
"""
import os
import re
import shutil
import sys

PATH = "sdkconfig"

# Option names (without CONFIG_) whose lines are replaced.
DROP = re.compile(
    r"^(?:# )?CONFIG_(ESPTOOLPY_FLASHSIZE(?:_[0-9A-Z]+)?|PARTITION_TABLE_(?:SINGLE_APP|TWO_OTA|"
    r"CUSTOM|FILENAME|CUSTOM_FILENAME|OFFSET|MD5)|BOOTLOADER_APP_ROLLBACK_ENABLE)\b"
)

WANT = [
    "CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y",
    'CONFIG_ESPTOOLPY_FLASHSIZE="4MB"',
    "CONFIG_PARTITION_TABLE_CUSTOM=y",
    'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"',
    "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y",
]


def main():
    if not os.path.exists(PATH):
        sys.exit("No sdkconfig here. Run this from the project folder (or just run "
                 "'idf.py reconfigure' - a new sdkconfig will use sdkconfig.defaults).")
    if not os.path.exists("partitions.csv"):
        sys.exit("partitions.csv is missing from this folder.")
    shutil.copyfile(PATH, PATH + ".before-ota")
    with open(PATH, "r", encoding="utf-8", newline="") as fh:
        raw = fh.read()
    nl = "\r\n" if "\r\n" in raw else "\n"     # keep the file's own line endings
    lines = raw.splitlines()
    kept = [ln for ln in lines if not DROP.match(ln)]
    removed = len(lines) - len(kept)
    kept += ["", "# --- set by tools/ota_enable_config.py (OTA layout) ---"] + WANT
    with open(PATH, "w", encoding="utf-8", newline="") as fh:
        fh.write(nl.join(kept) + nl)
    print(f"sdkconfig updated ({removed} old lines replaced). Backup: {PATH}.before-ota")
    print("Next:  idf.py reconfigure   then   idf.py build")


if __name__ == "__main__":
    main()
