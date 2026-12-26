"""Read-only smoke test for an already provisioned FARID board."""
import argparse
import functools
import json
import operator
import socket
import urllib.request
import urllib.error

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("host")
host = parser.parse_args().host


def fetch(path):
    with urllib.request.urlopen(f"http://{host}/{path}", timeout=5) as response:
        return response.read()


pages = ("time time_stat sys_stat sys_log lora lora_stat nav nav_ecef "
         "nav_eci nav_stat nav_sky nav_track astro_sun astro_moon").split()
for page in ["", *pages, "lora_send"]:
    html = fetch(page)
    assert b"<head>" in html and b"</head><body><nav>" in html, page
    assert html.endswith(b"</body></html>"), page
    if page == "lora_send":
        assert b"<button type=button id=tb>Send text beacon</button>" in html
        assert b"<button type=button id=nb>Send ntp beacon</button>" in html
        assert b"Both beacons use Net ID and TX power above." in html
for page in pages:
    screen = fetch(page + "?screen")
    assert screen.count(b"\n") in (2, 8), page
for page in ["sys_stat_2", "sys_perf", "crash"]:
    try:
        fetch(page + ".json")
    except urllib.error.HTTPError as error:
        assert error.code == 404
    else:
        raise AssertionError(f"obsolete {page} endpoint still active")
for page in pages + ["gnss"]:
    data = json.loads(fetch(page + ".json"))
    assert isinstance(data, dict), page
    if page == "sys_stat":
        assert data["uptime"].endswith("s")
        assert len(data["version"]) == 20 and data["version"].endswith("Z")
    if page == "sys_log":
        assert len(data["events"]) <= 7
        assert not any(e.startswith("IP ") or e == "Wi-Fi connecting" for e in data["events"])
    if page == "nav":
        assert set(data) == set(("source latitude longitude altitude velocity course time fix "
                                  "fix_time satellites satellites_received satellites_used "
                                  "hdop pdop vdop").split())
        assert data["source"] == "NMEA" and data["fix"] in ("NONE", "2D", "3D")
    if page in ("astro_sun", "astro_moon"):
        moon = page == "astro_moon"
        keys = {"latitude", "longitude", "altitude", "now", "rise", "transit", "set"}
        assert set(data) == (keys | {"new", "full"} if moon else keys)
        for key in ("latitude", "longitude", "altitude"):
            assert data[key] is None or type(data[key]) in (int, float)
        for key in ("now", "rise", "transit", "set"):
            event = data[key]
            fields = {"time", "azimuth", "elevation"}
            assert set(event) == (fields | {"distance"} if key == "now" else fields)
            assert event["time"] is None or type(event["time"]) is int
            for field in set(event) - {"time"}:
                assert event[field] is None or type(event[field]) in (int, float)
        if moon:
            for key in ("new", "full"):
                assert set(data[key]) == {"time"}
                assert data[key]["time"] is None or type(data[key]["time"]) is int
    if page == "nav_track":
        assert 0 <= data["unsaved"] == data["points"] <= 1440
        assert data["mounted"]
        assert data["interval_s"] == 60 and len(data["recent"]) <= 6
    if page == "lora":
        assert set(data) == {"messages"}
    if page in ("time_stat", "gnss", "nav_stat"):
        assert not {"uart_bytes", "valid_nmea"}.intersection(data)
    if page == "gnss" and "block_start_us" in data:
        assert "GNGGA" in data
        assert all(key.isupper() for key, obj in data.items() if isinstance(obj, dict))
        assert data["block_start_us"] <= data["block_end_us"]
        assert isinstance(data["GNGSV"], dict)
        for key, sat in data["GNGSV"].items():
            assert key[:2].isupper() and key[2:].isdigit()
            assert set(sat) == {"elevation", "azimuth", "snr", "used"}
            assert type(sat["used"]) is int and sat["used"] in (0, 1)
        if "GNGSA" in data:
            assert set(data["GNGSA"]) == {"fix", "pdop", "hdop", "vdop"}
    if page == "nav_sky":
        signals = [s["snr"] for s in data["satellites"]]
        assert signals == sorted(signals, reverse=True)
        assert all(isinstance(s["used"], bool) for s in data["satellites"])
    if page == "time_stat":
        assert set(data["clocks"]) == {"NMEA_RTC","NMEA_SAT","NMEA_2D","NMEA_3D","NMEA_PPS","lora","ntp"}
        assert data["selected_clock"] in {*data["clocks"], "none"}
        assert isinstance(data["lora_peers"],dict)
        assert data["reference_id"] in ("PPS", "NMEA", "LCL", "LoRa", "NTP")
        assert data["pps_age_us"] >= -1 and data["nmea_baseline_us"] >= 0
        assert data["rate_walk_ppm2_s"] >= 0
        assert data["comparison_tick_us"] >= data["selection_tick_us"]
        assert "nmea_minus_pps" in data["comparisons_ns"]
        assert data["pps_input_sigma_ns"] in (None, 10)
        assert abs(data["nmea_correction_us"]) < 250000
        print({k: data[k] for k in ("source", "gps_baud", "precision", "dispersion_us")})
for path in ("nav_track.csv", "track.csv"):
    track = fetch(path)
    assert track.startswith(b"unix,") and track.count(b"unix,") == 1
print("HTTP pages passed")
with socket.create_connection((host, 2947), timeout=10) as sock:
    with sock.makefile("rb") as stream:
        for _ in range(10):
            line = stream.readline(251)
            assert line.startswith(b"$") and line.endswith(b"\n"), line
            payload, check = line[1:].strip().split(b"*")
            assert functools.reduce(operator.xor, payload) == int(check, 16), line
print("NMEA stream passed")

with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
    sock.settimeout(4)
    for version in (3, 4):
        request = bytes([(version << 3) | 3]) + bytes(39) + b"FARIDtest"[:8]
        sock.sendto(request, (host, 123))
        packet = sock.recv(512)
        assert len(packet) == 48 and packet[24:32] == request[40:]
        assert packet[0] & 63 == (version << 3) | 4
        assert packet[12:16] in (b"PPS\0", b"NMEA", b"LCL\0")
        assert packet[1] == (16 if packet[12:15] == b"LCL" else 1)
print("NTP replies passed")
