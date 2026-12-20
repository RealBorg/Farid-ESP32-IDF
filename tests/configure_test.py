"""Offline provisioning tests with the activated ESP-IDF environment."""
from pathlib import Path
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
print("Provisioning tests passed")
