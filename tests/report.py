import json
import sys

empty, live, stale = map(json.loads, sys.stdin)
assert empty["selected_clock"] == "none"
assert not any(empty["clocks"].values())
assert not empty["lora_peers"]
assert live["pps_input_sigma_ns"]==10 and stale["pps_input_sigma_ns"] is None
assert live["nmea_correction_us"]==0
assert live["selected_clock"] == "NMEA_PPS"
assert live["comparison_tick_us"] == 2000000
assert live["clocks"]["NMEA_PPS"]["utc_ns"] == 225
assert live["comparisons_ns"] == dict(lora_minus_ntp=1001,
    nmea_minus_pps=-30000, lora_minus_pps=2002, ntp_minus_pps=1001,
    lora_minus_nmea=32002,ntp_minus_nmea=31001)
assert set(live["clocks"]) == {"NMEA_RTC","NMEA_SAT","NMEA_2D","NMEA_3D","NMEA_PPS","ntp","lora"}
assert live["clocks"]["NMEA_SAT"]["learned_offset_ns"] == 30000
assert live["clocks"]["NMEA_SAT"]["applied_offset_ns"] == 30000
assert live["clocks"]["NMEA_SAT"]["corrected_minus_selected_ns"] == 0
assert live["selection_tick_us"] == 2000000
assert len(live["lora_peers"]) == 8
assert live["lora_peers"]["192.168.1.102"] == live["clocks"]["lora"]
assert live["lora_peers"]["192.168.1.103"]["rx_minus_tx_ns"] == 827
assert live["lora_peers"]["192.168.1.109"]["minus_selected_ns"] == 9009
assert live["lora_peers"]["192.168.1.103"]["minus_pps_ns"] == 3003
assert all(v is None for v in stale["comparisons_ns"].values())
assert all(v["stratum"] == 16 for v in stale["clocks"].values() if v)
print("FARID simultaneous clock reporting tests passed")
