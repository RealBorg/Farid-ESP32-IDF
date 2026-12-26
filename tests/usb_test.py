"""Run faridctl and the C responder together on a POSIX pseudo-terminal."""
import io
import json
import os
from pathlib import Path
import pty
import runpy
import struct
import serial
import subprocess
import tempfile
import termios
import tty
from unittest.mock import patch
from types import SimpleNamespace

root = Path(__file__).resolve().parents[1]
cjson = Path(os.environ["IDF_PATH"]).resolve() / "components/json/cJSON"


def serial_lines():
    # A PTY cannot emulate the ESP32-S3 reset circuitry. Check that the
    # control-line transition is one ioctl clearing the two bits together.
    ctl = runpy.run_path(str(root / "faridctl"))
    with patch("fcntl.ioctl") as ioctl, patch("termios.tcgetattr", return_value=[0, 0, termios.HUPCL]), \
            patch("termios.tcsetattr") as setattr, patch("serial.Serial") as serial:
        port = serial.return_value
        port.fileno.return_value = 10
        def opened():
            assert port.dtr is True and port.rts is True
        port.open.side_effect = opened
        with patch.dict(ctl["run"].__globals__, {"exchange": lambda *args: None}):
            ctl["run"](SimpleNamespace(port="test"), "ls", output=io.BytesIO())
        port.open.assert_called_once()
        port.close.assert_called_once()
        ioctl.assert_called_once_with(10, termios.TIOCMBIC, struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS))
        setattr.assert_called_once_with(10, termios.TCSANOW, [0, 0, 0])


def build():
    for name in ("freertos/FreeRTOS.h", "freertos/task.h", "esp_log.h", "esp_rom_crc.h",
                 "driver/usb_serial_jtag.h", "driver/usb_serial_jtag_vfs.h", "esp_timer.h",
                 "driver/uart.h", "driver/uart_vfs.h", "lwip/inet.h"):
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
    flags = ["-DCONFIG_FARID_V3"] if os.getenv("V3") else []
    subprocess.run(["cc", *flags, "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-I.", "-I", root / "main", "-I", root / "components/timing/include",
                    "-I", cjson, root / "tests/usb_host.c", root / "main/track_file.c",
                    cjson / "cJSON.c", "-lz", "-lm", "-o", "device"], check=True)


def cli(*args, ok=True, error=None):
    result = subprocess.run([root / "faridctl", "-p", os.ttyname(slave), *args],
                            capture_output=True, timeout=18)
    assert (result.returncode == 0) == ok, (args, result.stderr)
    if error:
        assert error in result.stderr, result.stderr
    return result.stdout


serial_lines()
with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    build()
    master, slave = pty.openpty()
    tty.setraw(slave)
    storage = Path("storage")
    storage.mkdir()
    track = storage / "nav_track.csv"
    header = b"unix,latitude,longitude,altitude_m\r\n"
    (storage / ".farid-upload.tmp").write_bytes(b"interrupted upload")
    ctl = runpy.run_path(str(root / "faridctl"))
    Path("local").mkdir()
    with subprocess.Popen(["./device"], stdin=master, stdout=master) as device:
        try:
            assert cli("ls") == b""
            assert not (storage / ".farid-upload.tmp").exists()
            cli("cat", "nav_track.csv", ok=False, error=b"File not found")
            cli("rm", "nav_track.csv", ok=False, error=b"File not found")
            track.write_bytes(header + b"123,1,2,3\r\n" * 1500)
            assert cli("ls") == b"nav_track.csv\n"
            assert not termios.tcgetattr(slave)[2] & termios.HUPCL
            template = (root / "example.json").read_bytes()
            for name in ("example.json", "example-v3.json"):
                cli("check", root / name)
            Path("unmounted").touch()
            cli("cp", root / "example.json", ":config.json", ok=False, error=b"not mounted")
            Path("unmounted").unlink()
            (storage / "config.json").mkdir()
            cli("cp", root / "example.json", ":config.json", ok=False, error=b"checkpoint failed")
            assert not (storage / "config.json.tmp").exists()
            (storage / "config.json").rmdir()
            static = json.loads(template)
            static["net"].update(ip="192.168.1.104", netmask="255.255.255.0")
            Path("static.json").write_text(json.dumps(static))
            cli("check", "static.json")
            cli("cp", "static.json", ":config.json")
            for bad_gateway in ("192.168.2.1", "192.168.1.104", "192.168.1.255", "invalid"):
                static["net"]["gateway"] = bad_gateway
                Path("static.json").write_text(json.dumps(static))
                cli("check", "static.json", ok=False, error=b"gateway")
                cli("cp", "static.json", ":config.json", ok=False, error=b"rejected by firmware")
            assert json.loads(cli("cat", "config.json"))["net"]["gateway"] == ""
            static["net"]["gateway"] = "192.168.1.1"
            Path("static.json").write_text(json.dumps(static))
            cli("check", "static.json")
            Path("local/config.json").write_bytes(template.ljust(4096))
            cli("cp", "local/config.json", ":")
            assert cli("cat", "config.json") == template.ljust(4096)
            valid = template.replace(b'"latitude": 0', b'"latitude": 48.2').replace(
                b'"longitude": 0', b'"longitude": -16.3')
            valid = valid.replace(b'"ntp_server": ""', b'"ntp_server": "ntp.example.org"')
            valid = valid.replace(b'"ntp_broadcast": 0', b'"ntp_broadcast": 16')
            valid = valid.replace(b'"ntp_listen": 0', b'"ntp_listen": 1')
            Path("local/config.json").write_bytes(valid)
            cli("cp", "local/config.json", ":")
            cli("cp", "local/config.json", ":")
            assert set(cli("ls").splitlines()) == {b"config.json", b"nav_track.csv"}
            for bad in (valid.replace(b'"rx": 1', b'"rx": 2'),
                        valid.replace(b'"tx": 0', b'"tx": -1'),
                        valid.replace(b'"ntp_broadcast": 16', b'"ntp_broadcast": -1'),
                        valid.replace(b'"ntp_listen": 1', b'"ntp_listen": 2'),
                        valid.replace(b'48.2', b'91'), valid.replace(b'"longitude"', b'"missing"'),
                        b"{}", b"{" * 300, valid.replace(b'"sf": 7', b'"sf": 13'),
                        valid.replace(b'"pps": 1', b'"pps": 1,"pps": 0')):
                Path("bad.json").write_bytes(bad)
                cli("check", "bad.json", ok=False)
                cli("cp", "bad.json", ":config.json", ok=False)
            cli("cp", ":config.json", "local")
            assert Path("local/config.json").read_bytes() == valid
            assert cli("cat", "nav_track.csv") == track.read_bytes()
            cli("cp", ":nav_track.csv", "local")
            assert Path("local/nav_track.csv").read_bytes() == track.read_bytes()
            # Older clients are also disk-only (no synthesized CSV header).
            output = io.BytesIO()
            args = SimpleNamespace(port=os.ttyname(slave))
            ctl["run"](args, "track", output=output)
            assert output.getvalue() == track.read_bytes()
            cli("rm", "nav_track.csv")
            assert not track.exists() and b"nav_track.csv" not in cli("ls").splitlines()
            cli("cat", "nav_track.csv", ok=False, error=b"File not found")
            track.write_bytes(header)
            ctl["run"](args, "clear")
            assert not track.exists()
            cli("cp", "local/nav_track.csv", ":")
            assert cli("cat", "nav_track.csv") == Path("local/nav_track.csv").read_bytes()
            cli("rm", "nav_track.csv")
            assert not track.exists()

            # Direct binary files are streamed in both directions. Include
            # zero bytes, all byte values, multiple protocol chunks, and a
            # final partial chunk. The storage root contains no virtual files.
            data = bytes(range(256)) * 150 + b"\0\xff"
            Path("image.bin").write_bytes(data)
            cli("cp", "image.bin", ":")
            assert (storage / "image.bin").read_bytes() == data
            assert b"image.bin" in cli("ls").splitlines()
            assert cli("cat", ":image.bin") == data
            cli("cp", ":image.bin", "local")
            assert Path("local/image.bin").read_bytes() == data
            cli("cp", "image.bin", ":notes with spaces.bin")
            assert cli("cat", "notes with spaces.bin") == data
            cli("rm", ":notes with spaces.bin")
            assert not (storage / "notes with spaces.bin").exists()

            Path("empty").touch()
            cli("cp", "empty", ":image.bin")
            assert (storage / "image.bin").read_bytes() == b""
            assert cli("cat", "image.bin") == b""
            cli("cp", "image.bin", ":image.bin")
            assert cli("cat", "image.bin") == data

            # Abort after one chunk. The existing destination is not replaced,
            # and the upload staging file is cleaned up.
            with serial.Serial(os.ttyname(slave), 115200, timeout=5) as port:
                tag = b"@12345678"
                frame = ctl["frame"]
                port.reset_input_buffer()
                port.write(frame(tag + b" put " + b"image.bin".hex().encode()))
                assert port.readline() == frame(tag + b" 0 ready ")
                port.write(frame(tag + b" chunk 0 00ff"))
                assert port.readline() == frame(tag + b" 1 ready ")
                port.write(frame(tag + b" chunk 0 00"))
                assert b" 2 error " in port.readline()
            assert (storage / "image.bin").read_bytes() == data
            assert not (storage / ".farid-upload.tmp").exists()

            # A disconnected/stalled sender is also cleaned up by the timeout.
            with serial.Serial(os.ttyname(slave), 115200, timeout=5) as port:
                tag = b"@12345679"
                port.reset_input_buffer()
                port.write(frame(tag + b" put " + b"image.bin".hex().encode()))
                assert port.readline() == frame(tag + b" 0 ready ")
                port.write(frame(tag + b" chunk 0 00ff"))
                assert port.readline() == frame(tag + b" 1 ready ")
                assert b" 2 error " in port.readline()
            assert (storage / "image.bin").read_bytes() == data
            assert not (storage / ".farid-upload.tmp").exists()

            cli("rm", "image.bin")
            assert b"image.bin" not in cli("ls").splitlines()
            # Exercise multi-frame directory listings and ignore directories.
            names = [f"file{i:02d}_" + "x" * 230 for i in range(12)]
            for name in names:
                (storage / name).touch()
            (storage / "subdir").mkdir()
            assert set(cli("ls").splitlines()) == {b"config.json", *(n.encode() for n in names)}
            for name in names:
                (storage / name).unlink()
            (storage / "subdir").rmdir()
            cli("cat", "../image.bin", ok=False)
            cli("cp", "image.bin", ":../outside", ok=False)
            for cmd in ("cat", "rm", "put"):
                try:
                    ctl["run"](args, cmd, b"../image.bin")
                except ValueError as exc:
                    assert "Invalid file name" in str(exc)
                else:
                    raise AssertionError("firmware accepted a traversal name")
            Path("unmounted").touch()
            cli("ls", ok=False, error=b"not mounted")
            cli("cat", "nav_track.csv", ok=False, error=b"not mounted")
            cli("rm", "nav_track.csv", ok=False, error=b"not mounted")
            cli("cp", "image.bin", ":generic.bin", ok=False, error=b"not mounted")
            Path("unmounted").unlink()
            cli("sendmessage", "hello §")
            cli("sendbeacon")
            if os.getenv("V3"):
                for query in ("pps", "nav-dop", "nav-clock", "tim-tp", "cfg-tmode"):
                    cli("gnss", query, ok=False, error=b"no GNSS on this board")
            else:
                assert json.loads(cli("gnss","version")) == {"software":"FW","hardware":"HW"}
                assert json.loads(cli("gnss","rate")) == {"position_interval_ms":1000}
                tp=json.loads(cli("gnss","pps"))
                assert (tp["interval_us"],tp["width_us"],tp["mode"])==(1000000,100000,3)
                assert json.loads(cli("gnss", "NAV-DOP"))["tdop"] == 1
                assert len(bytes.fromhex(json.loads(cli("gnss", "clock"))["raw"])) == 64
                assert json.loads(cli("gnss", "tim-tp"))["utc_valid"] == 3
                assert json.loads(cli("gnss", "tmode"))["mode_name"] == "fixed"
                cli("gnss","set",ok=False)
            (storage / "clockstate.json").write_bytes(b'{"baud":')
            cli("reboot")
            assert device.wait(timeout=2) == 0
            assert (storage / "config.json").read_bytes() == valid
            state = json.loads((storage / "clockstate.json").read_text())
            offsets = state.pop("offsets")
            assert offsets["ns2"] == -3456789 and offsets["ns6"] == 751
            assert state == {
                "baud": 115200, "delay_us": 1234, "ppb": -123, "checkpoints": 1}
        finally:
            device.kill()
    with subprocess.Popen(["./device"], stdin=master, stdout=master) as device:
        try:
            assert b"clockstate.json" in cli("ls")
            assert cli("cat", "clockstate.json") == (storage / "clockstate.json").read_bytes()
            cli("cp", ":clockstate.json", "local")
            assert Path("local/clockstate.json").read_bytes() == (storage / "clockstate.json").read_bytes()
            cli("poweroff")
            assert device.wait(timeout=2) == 0
        finally:
            device.kill()
    os.close(master)
    os.close(slave)
print("FARID USB tests passed")
