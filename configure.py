#!/usr/bin/env python3
"""Validate a FARID CSV and provision only the farid_cfg partition."""
import argparse
import csv
import ipaddress
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

SCHEMA = dict.fromkeys("ssid password ip netmask gateway dns".split(), "string")
HOME = {"home_latitude": 90, "home_longitude": 180}
SCHEMA.update(dict.fromkeys(HOME, "string"))
SCHEMA.update(gps_baud="u32", pps="u8", calibration_us="i32")


OPTIONS = {
    # Encoding, minimum, maximum, default
    "beacon_interval": ("u32", 0, 4294967295, 0),
    "lora_channel": ("u8", 0, 80, 18),
    "lora_bw": ("u8", 0, 2, 0),
    "lora_sf": ("u8", 7, 12, 7),
    "lora_cr": ("u8", 1, 4, 1),
    "lora_pwr": ("u8", 10, 22, 22),
    "lora_netid": ("u8", 0, 255, 0),
    "lora_addr": ("u16", 0, 65535, 0),
    "tracking_autosave": ("u32", 0, 4294967295, 0),
}
SCHEMA.update({k: spec[0] for k, spec in OPTIONS.items()})


def validate(path):
    with path.open(encoding="utf-8", newline="") as stream:
        rows = csv.reader(stream, strict=True)
        if next(rows, []) != ["key", "type", "encoding", "value"] or next(rows, []) != [
            "farid", "namespace", "", ""
        ]:
            raise ValueError("use the header and namespace from example.csv")
        values = {}
        for key, kind, encoding, value in rows:
            if key in values or kind != "data" or SCHEMA.get(key) != encoding:
                raise ValueError(f"invalid or duplicate field on line {rows.line_num}")
            if any(c in value for c in "\0\r\n"):
                raise ValueError(f"invalid character in {key}")
            values[key] = value
    if not values.keys() & HOME.keys():  # Pre-HOME CSV
        values.update(dict.fromkeys(HOME, ""))
    for key, (_, low, high, default) in OPTIONS.items():
        v = values.setdefault(key, str(default))
        if not re.fullmatch("[0-9]+", v) or not low <= int(v) <= high:
            raise ValueError(f"{key} must be {low}..{high}")
        values[key] = str(int(v))
    if values.keys() != SCHEMA.keys():
        raise ValueError("missing fields: " + ", ".join(SCHEMA.keys() - values.keys()))
    if any(values[key] for key in HOME):
        for key, limit in HOME.items():
            value = values[key]
            if (len(value) > 31 or not re.fullmatch(r"[+-]?[0-9]+(?:[.][0-9]+)?", value)
                    or not -limit <= float(value) <= limit):
                raise ValueError(f"set both HOME coordinates in decimal degrees ({key} ±{limit})")
    if len(values["ssid"].encode()) > 32:
        raise ValueError("SSID exceeds 32 bytes")
    password = values["password"]
    if password and not (8 <= len(password.encode()) <= 63 or re.fullmatch("[0-9a-fA-F]{64}", password)):
        raise ValueError("expected a Wi-Fi passphrase, 64 hex digits, or an empty password")
    for key, low, high in (("gps_baud", 4800, 115200), ("pps", 0, 1),
                           ("calibration_us", -250000, 250000)):
        if not re.fullmatch("-?[0-9]+", values[key]) or not low <= int(values[key]) <= high:
            raise ValueError(f"{key} must be {low}..{high}")
    if values["ip"]:
        address = ipaddress.IPv4Address(values["ip"])
        mask = ipaddress.IPv4Address(values["netmask"])
        net = ipaddress.IPv4Network((address, str(mask)), strict=False)
        gateway = ipaddress.IPv4Address(values["gateway"])
        if mask != net.netmask or not net.prefixlen or address == gateway:
            raise ValueError("invalid netmask or gateway")
        for host in (address, gateway):
            if host not in net or host in (net.network_address, net.broadcast_address) or host.is_multicast:
                raise ValueError("IP and gateway must be usable addresses on the same subnet")
        if values["dns"]:
            ipaddress.IPv4Address(values["dns"])

    return values


def prepare(path, target):
    values = validate(path)
    with target.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["key", "type", "encoding", "value"])
        writer.writerow(["farid", "namespace", "", ""])
        for key, encoding in SCHEMA.items():
            # NVS allows 15 bytes per key.
            name = "track_autosave" if key == "tracking_autosave" else key
            writer.writerow([name, "data", encoding, values[key]])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", nargs="?", help="serial device, e.g. /dev/ttyACM0")
    parser.add_argument("csv", type=Path)
    parser.add_argument("--check", action="store_true", help="generate and discard image offline")
    args = parser.parse_args()
    if not args.check and not args.port:
        parser.error("supply a serial port or --check")
    if "IDF_PATH" not in os.environ:
        parser.error("activate ESP-IDF with export.sh first")
    tool = Path(os.environ["IDF_PATH"]) / "components/partition_table/parttool.py"
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / "settings.csv"
        image = Path(tmp) / "config.bin"
        prepare(args.csv, source)
        subprocess.run([sys.executable, "-m", "esp_idf_nvs_partition_gen", "generate",
                        str(source), str(image), "0x6000"], check=True)
        if image.stat().st_size != 0x6000:
            raise ValueError("unexpected NVS image size")
        if not args.check:
            subprocess.run([sys.executable, str(tool), "--port", args.port, "write_partition",
                            "--partition-name=farid_cfg", "--input", str(image)], check=True)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, csv.Error, OSError, subprocess.CalledProcessError) as exc:
        sys.exit(f"configure: {exc}")
