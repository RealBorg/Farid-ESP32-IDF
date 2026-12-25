"""Offline CSV conversion tests."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
template = (root / "example.csv").read_text()
static = template.replace("ip,data,string,", "ip,data,string,192.168.1.107").replace(
    "ssid,data,string,", 'ssid,data,string,"test,ssid"'
).replace("i32,0", "i32,-1200")


def check(data, valid):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "device.csv"
        path.write_text(data)
        result = subprocess.run([sys.executable, root / "configure.py", "--check", path],
                                capture_output=True)
        assert (result.returncode == 0) == valid, result.stderr


check(template, True)
check(template.replace("115200", "9600"), True)
check(static, True)
check(static.replace("gateway,data,string,192.168.1.1", "gateway,data,string,"), True)
check(static.replace("192.168.1.107", "192.168.2.106"), False)
check(static.replace("115200", "0"), False)
check(static.replace("u8,1", "u8,2"), False)
check(static + "ssid,data,string,extra\n", False)
check(static.replace("password,data", "password,file"), False)
old = template.split("home_latitude,")[0]
check(old, True)
check(old + "home_latitude,data,string,48.2\n", False)
for lat, lon, valid in (("48.2082", "16.3738", True), ("0", "0", True),
                        ("-90", "-180", True), ("90", "180", True),
                        ("", "12", False), ("0", "", False),
                        ("90.1", "0", False), ("0", "-181", False),
                        ("nan", "0", False), ("10", "inf", False)):
    check(old + f"home_latitude,data,string,{lat}\nhome_longitude,data,string,{lon}\n", valid)
for key, encoding, default, low, high in [
    ("lora_channel", "u8", 18, 0, 80), ("lora_bw", "u8", 0, 0, 2),
    ("lora_sf", "u8", 7, 7, 12), ("lora_cr", "u8", 1, 1, 4),
    ("lora_pwr", "u8", 22, 10, 22), ("lora_netid", "u8", 0, 0, 255),
    ("lora_addr", "u16", 0, 0, 65535),
    ("tracking_autosave", "u32", 0, 0, 4294967295),
    ("beacon_interval", "u32", 0, 0, 4294967295),
]:
    prefix = f"{key},data,{encoding},"
    for val in (low-1, low, high, high+1):
        check(template.replace(prefix + str(default), prefix + str(val)), low <= val <= high)

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "config.csv"
    path.write_text(static.replace("password,data,string,", "password,data,string,abcdefgh")
                    .replace("home_latitude,data,string,", "home_latitude,data,string,48.2")
                    .replace("home_longitude,data,string,", "home_longitude,data,string,-16.3"))
    command = [sys.executable, root / "configure.py", path]
    subprocess.run(command, cwd=tmp, check=True)
    target = Path(tmp) / "config.json"
    assert target.stat().st_mode & 0o077 == 0
    data = json.loads(target.read_text())
    assert data["net"]["ssid"] == "test,ssid" and data["net"]["psk"] == "abcdefgh"
    assert data["home"] == {"latitude": 48.2, "longitude": -16.3}
    assert "home_latitude" not in data["net"]
    assert data["gnss"] == {"baud": 115200, "pps": 1, "calibration_us": -1200}
    assert data["lora"]["channel"] == 18 and data["lora"]["beacon"] == 0
    assert data["tracking"]["autosave"] == 0
    assert subprocess.run(command, cwd=tmp, capture_output=True).returncode
print("CSV conversion tests passed")
