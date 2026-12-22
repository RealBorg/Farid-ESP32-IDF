"""Run faridctl and the C responder together on a POSIX pseudo-terminal."""
import json
import os
from pathlib import Path
import pty
import subprocess
import tempfile
import tty

root = Path(__file__).resolve().parents[1]
cjson = Path(os.environ["IDF_PATH"]).resolve() / "components/json/cJSON"


def build():
    for name in ("freertos/FreeRTOS.h", "freertos/task.h", "esp_log.h", "esp_rom_crc.h",
                 "driver/usb_serial_jtag.h", "driver/usb_serial_jtag_vfs.h", "esp_timer.h",
                 "lwip/inet.h"):
        Path(name).parent.mkdir(exist_ok=True)
        Path(name).touch()
    Path("esp_netif.h").write_text("""
#include <stdint.h>
#define ESP_IPADDR_TYPE_V4 0
typedef struct { uint32_t addr; } ip4_t;
typedef struct { ip4_t ip, netmask, gw; } esp_netif_ip_info_t;
typedef struct { struct {int type; union {ip4_t ip4;} u_addr;} ip; } esp_netif_dns_info_t;
#define esp_netif_str_to_ip4(s,p) (inet_pton(AF_INET,s,p)!=1)
""")
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-I.", "-I", root / "main", "-I", root / "components/timing/include",
                    "-I", cjson, root / "tests/usb_host.c", root / "main/track_file.c",
                    cjson / "cJSON.c", "-lz", "-lm", "-o", "device"], check=True)


def cli(*args, ok=True):
    result = subprocess.run([root / "faridctl", "-p", os.ttyname(slave), *args],
                            capture_output=True, timeout=18)
    assert (result.returncode == 0) == ok, (args, result.stderr)
    return result.stdout


with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    build()
    master, slave = pty.openpty()
    tty.setraw(slave)
    track = Path("nav_track.csv")
    header = b"unix,latitude,longitude,altitude_m\r\n"
    track.write_bytes(header + b"123,1,2,3\r\n" * 1500)
    Path("local").mkdir()
    with subprocess.Popen(["./device"], stdin=master, stdout=master) as device:
        try:
            assert cli("ls") == b"nav_track.csv\n"
            valid = (root / "example.json").read_bytes().ljust(4096)
            Path("local/config.json").write_bytes(valid)
            cli("cp", "local/config.json", ":")
            assert cli("ls") == b"config.json\nnav_track.csv\n"
            for bad in (b"{}", b"{" * 300, valid.replace(b'"sf": 7', b'"sf": 13'),
                        valid.replace(b'"pps": 1', b'"pps": 1,"pps": 0')):
                Path("bad.json").write_bytes(bad)
                cli("cp", "bad.json", ":config.json", ok=False)
            cli("cp", ":config.json", "local")
            assert Path("local/config.json").read_bytes() == valid
            assert cli("cat", "nav_track.csv") == track.read_bytes()
            cli("rm", "nav_track.csv")
            assert cli("cat", "nav_track.csv") == header
            cli("sendmessage", "hello §")
            cli("sendbeacon")
            cli("reboot")
            assert device.wait(timeout=2) == 0
            assert json.loads(Path("config.json").read_text())["clock"]["ppb"] == -123
        finally:
            device.kill()
    with subprocess.Popen(["./device"], stdin=master, stdout=master) as device:
        try:
            cli("poweroff")
            assert device.wait(timeout=2) == 0
        finally:
            device.kill()
    os.close(master)
    os.close(slave)
print("FARID USB tests passed")
