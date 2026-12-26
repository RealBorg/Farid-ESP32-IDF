"""Exercise CASIC diagnostic decoding and CLI routing without a serial device."""
import io
import json
import math
from pathlib import Path
import runpy
import struct
import sys
from contextlib import redirect_stdout
from unittest.mock import patch, Mock

root = Path(__file__).resolve().parents[1]
with patch.dict(sys.modules, {"serial": Mock()}):
    ctl = runpy.run_path(str(root / "faridctl"))
decode = ctl["decode_gnss"]

dop = struct.pack("<I6f", 1234, 2.5, 1.5, 2, 0.5, 1.25, 0.75)
clock = struct.pack("<I3f", 5678, -3, 36, 4) + b"".join(
    struct.pack("<dfHbB", *record) for record in
    ((123456.5, 0.125, 2450, 18, 7), (123457, -0.5, 1050, 4, 3), (0, 0, 0, -1, 0)))
tp = struct.pack("<IfdHBBI", 9012, -2e-8, 345678.125, 2450, 0x11, 3, 0)
tmode = struct.pack("<I3dfIf", 2, 1234567.25, -2345678.5, 3456789.75, 4, 600, 9)
samples = {"nav-dop": dop, "nav-clock": clock, "tim-tp": tp, "cfg-tmode": tmode}

assert decode("nav-dop", dop) == dict(runtime_ms=1234, pdop=2.5, hdop=1.5, vdop=2,
                                    ndop=0.5, edop=1.25, tdop=0.75, raw=dop.hex())
decoded = decode("nav-clock", clock)
assert decoded["runtime_ms"] == 5678
assert decoded["frequency_bias_raw"] == -3 and decoded["time_accuracy_raw"] == 36
assert math.isclose(decoded["frequency_bias_ppb"], -3e9 / 299792458)
assert math.isclose(decoded["time_sigma_ns_assuming_m2"], 6e9 / 299792458)
assert decoded["time_sigma_ns_assuming_s2"] == 6e9
assert math.isclose(decoded["frequency_sigma_ppb"], 2e9 / 299792458)
assert decoded["systems"]["gps"] == dict(tow_ms=123456.5, utc_fraction_s=0.125,
                                          week=2450, leap_seconds=18, valid=7)
assert decoded["systems"]["beidou"]["utc_fraction_s"] == -0.5
assert decoded["systems"]["glonass"]["leap_seconds"] == -1
decoded = decode("tim-tp", tp)
assert decoded["runtime_ms"] == 9012 and decoded["tow_s"] == 345678.125
assert math.isclose(decoded["quantization_error_ns"], -20, rel_tol=1e-6)
assert (decoded["time_base"], decoded["time_source"], decoded["utc_valid"]) == (1, 1, 3)
assert decode("cfg-tmode", tmode) == dict(payload_length=40, mode=2, mode_name="fixed",
                                         fixed_pos_x_m=1234567.25, fixed_pos_y_m=-2345678.5,
                                         fixed_pos_z_m=3456789.75, fixed_pos_var_m2=4,
                                         survey_min_duration_s=600, survey_var_limit_m2=9,
                                         raw=tmode.hex())
assert decode("cfg-tmode", tmode[:28]) == dict(payload_length=28, decoded=False, raw=tmode[:28].hex())

for query, payload in samples.items():
    # All documented layouts and the raw bytes survive CLI transport.
    result = decode(query, payload)
    assert result["raw"] == payload.hex()
    for bad in (payload[:-1], payload + b"\x00", b""):
        try:
            decode(query, bad)
        except ValueError:
            pass
        else:
            raise AssertionError(f"{query} accepted invalid length")

# Receiver sentinel floating-point values must not produce non-standard JSON.
assert decode("nav-dop", struct.pack("<I6f", 0, float("nan"), float("inf"), 0, 0, 0, 0))["pdop"] is None
assert decode("nav-dop", struct.pack("<I6f", 0, 0, float("inf"), 0, 0, 0, 0))["hdop"] is None
bad_clock = struct.pack("<I3f", 0, float("nan"), -1, float("inf")) + clock[16:]
for key in ("frequency_bias_ppb", "time_sigma_ns_assuming_m2", "frequency_sigma_ppb"):
    assert decode("nav-clock", bad_clock)[key] is None
json.dumps(decode("nav-clock", bad_clock), allow_nan=False)

def run(args, command, data, output):
    assert command == "gnss"
    assert data.decode() in samples
    output.write(samples[data.decode()])


for alias, query in {**{q: q for q in samples}, **ctl["GNSS_ALIASES"]}.items():
    for spelling in (alias, alias.upper()):
        with patch.dict(ctl["main"].__globals__, {"run": run}), \
                patch.object(sys, "argv", ["faridctl", "gnss", spelling]), \
                redirect_stdout(io.StringIO()) as stdout:
            ctl["main"]()
        assert json.loads(stdout.getvalue()) == decode(query, samples[query])

print("FARID GNSS diagnostic decoder and CLI tests passed")
