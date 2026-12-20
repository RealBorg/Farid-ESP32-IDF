# FARID for ESP-IDF

Experimental native C time server for the **Heltec WiFi LoRa 32 V4.3** with
the L76K attached. This first milestone isolates GNSS timing and NTP for
comparison with [FARID MicroPython](https://github.com/RealBorg/Farid-ESP32/tree/testing).
It uses ESP-IDF directly. The OLED, buttons, LoRa, tracking, astronomy, sleep,
NMEA bridge and other web pages remain in the MicroPython project.

## Build and run

Tested with the ESP-IDF v5.5.2 toolchain for ESP32-S3. Use an
[activated ESP-IDF environment](https://docs.espressif.com/projects/esp-idf/en/v5.5.2/esp32s3/get-started/index.html).
The defaults select 16 MB flash, 2 MB quad PSRAM hardware, a single large
app partition and the USB Serial/JTAG console.

```sh
git clone https://github.com/RealBorg/Farid-ESP32-IDF.git
cd Farid-ESP32-IDF
idf.py set-target esp32s3
idf.py menuconfig
idf.py build
```

Open **FARID** in menuconfig. Set a 2.4 GHz station SSID and password to
enable UDP/123 and HTTP/80. An empty SSID builds a receiver-only image with
serial logging. The same menu controls PPS and NMEA bias uncertainty.
Keep sdkconfig and configured binaries private because they contain credentials.

**Back up the board first.** Flashing replaces the existing bootloader,
partition table and application. Copy any MicroPython files, settings and
tracks you need before flashing. Use a spare board for the initial test.

```sh
idf.py -p /dev/ttyACM0 flash monitor
```

Substitute your actual serial device. Exit the monitor with Ctrl+].
The console reports PSRAM size, capture alignment, GNSS status every
10 seconds and the DHCP address. No display output is expected.

| L76K connection | ESP32-S3 GPIO |
| --- | --- |
| Supply enable, active low | 34 |
| UART1 TX to receiver | 38 |
| UART1 RX from receiver | 39 |
| Wake, active high | 40 |
| Rising PPS | 41 |
| Reset, active low | 42 |

The receiver must already output GNGGA and a matching RMC or ZDA at
9600 baud, 8N1. A receiver left at 115200 by another firmware needs to
be returned to 9600 first. This build sends no configuration commands.
Avoid using these pin assignments on other boards.

## Check the time service

On a trusted LAN, substitute the IP reported by the board.

```sh
curl http://192.168.1.106/time_stat.json
```

| Serial code | HTTP source | Meaning |
| --- | --- | --- |
| 0 | WAIT | No matched GGA and date yet |
| 1 | NMEA | Date and time available, no recent signal or fix |
| 2 | NMEA SAT | A positive GSV signal was seen within 15 s, no fix required |
| 3 | GNSS FIX | GGA reports fix quality 1–5 |
| 4 | PPS | Three consecutive plausible GGA and hardware pulse pairs |
| — | HOLDOVER | More than two seconds since the last clock observation |

Only fresh observations from states 2–4 get an NTP response. The compact
JSON is specific to this firmware. UTC is Unix microseconds, while
`sample_tick_us` and `last_step_tick_us` are monotonic microseconds since
boot. `phase_resets` includes acquisition. A subsequent jump over 250 ms
records its signed `last_step_us` and invalidates interleaved history.
`pps_pairs` describes the last sample. The per-source sigma fields
estimate measurement noise and read zero before the first sample.
`uncertainty_us` is dispersion at the anchor, before NTP age growth.

For a comparison without disciplining your client from experimental time,
add a Chrony source such as the following and reload your configuration.

```conf
server 192.168.1.106 iburst xleave noselect minpoll 4 maxpoll 4
```

Check `chronyc ntpdata 192.168.1.106` and `chronyc sourcestats -v`.
Compare runs with and without xleave at the same polling interval. Log
offset, dispersion, delay, source transitions and resets against an independent
reference. Test through several capture-counter wraps, loss and reacquisition
of PPS, and a Wi-Fi disconnect. Verify that NTP stops when GNSS data stops.

## Timing design and limitations

- The receiver task owns all estimator state. Readers take a short protected
  copy. No socket calls or floating-point work occur in the capture ISR.
- MCPWM latches GPIO41 rising edges. A software capture before GNSS reset
  release relates the free-running counter to esp_timer. The task resolves
  rollover against monotonic time. Keep dynamic clock scaling and light sleep
  disabled. If software alignment times out or spans over 100 µs, the board
  continues with NMEA. Check the logged window against a physical reference.
- GGA completion is timed in the UART task. The parser checks checksums and
  dates (2020–2099), accounts for sentence wire time, and uses the dated
  sentence for the calendar. UART buffering, receiver epoch errors and
  incorrect pulse association remain possible sources of bias.
- Separate scalar filters track phase, frequency and additional receiver
  latency. NMEA and PPS observation noise start at 1 and 3 ms respectively.
  The initial 45 ms NMEA bias allowance is configurable. Calibration learned
  from PPS ages during holdover and is discarded on reboot. No flash writes
  are needed for calibration. UTC is virtual and independent of the OS RTC.
- NTPv3/v4 server mode uses IPv4 and a fixed 16-client Xleave history keyed
  by IP. Send completion approximates stack handoff. Wi-Fi RX and TX
  timestamps are software estimates. The precision exponent is a provisional
  -15. Neither the uncertainty estimate nor hardware capture establishes
  measured UTC accuracy. Leap-second announcements and NTS are unsupported.

## Host regression tests

Run `sh tests/run.sh` with a C11 compiler. The tests exercise the same portable
timing component as the firmware, including signal-only service, invalid input,
calendar conversion, capture rollover, PPS lock and fallback, frequency
tracking, delayed callbacks, NTP packet fields and Xleave invalidation.
The hardware drivers still require a board test.
