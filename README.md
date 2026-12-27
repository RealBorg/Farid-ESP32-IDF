# FARID for ESP-IDF

Experimental native C time server for the **Heltec WiFi LoRa 32 V3** and
**V4.3** with L76K. This ESP-IDF port of
[FARID MicroPython](https://github.com/RealBorg/Farid-ESP32/tree/testing)
combines GNSS timing, interleaved NTP, a local display, navigation, LoRa and LAN services.

## Build and run

Targeting the ESP-IDF v5.5.2 toolchain for ESP32-S3. Use an
[activated ESP-IDF environment](https://docs.espressif.com/projects/esp-idf/en/v5.5.2/esp32s3/get-started/index.html).

## Heltec WiFi LoRa 32 V3 installation

Use the ESP32-S3 V3 profile for an 8 MB board with a CP2102 USB bridge and
no GNSS module. The V4.3 remains the default. Keep the two build directories
separate. The V3 configuration lives in `build-v3/sdkconfig` and uses a 6 MiB
LittleFS partition. Both profiles use the same JSON format and serial commands.

**Migrating from Meshtastic:** back up your firmware, keys and settings first.
The first installation replaces the existing firmware and partition layout.
The firmware mounts the tracks partition at boot and formats it only if
LittleFS cannot mount it. For a clean migration, only after backing up and
confirming the correct board, run the optional `erase-flash` command below
once. It erases the entire selected board. Skip it on subsequent updates.

```sh
export FARID_PORT=/dev/ttyUSB0
idf.py -B build-v3 -DFARID_V3=ON build
# Optional, destructive first migration only
# idf.py -B build-v3 -DFARID_V3=ON -p "$FARID_PORT" erase-flash
idf.py -B build-v3 -DFARID_V3=ON -p "$FARID_PORT" flash
# Wait for boot, with the serial monitor closed
./faridctl ls
umask 077
cp example-v3.json config.json
# Edit config.json for this board before uploading
./faridctl cp config.json :
./faridctl reboot
```

[example-v3.json](example-v3.json) enables passive radio synchronization and
leaves Wi-Fi and scheduled transmissions off. For LAN access set SSID and PSK.
Leave IP empty for DHCP or assign a unique IP such as 192.168.1.101 with the
appropriate mask and optional gateway. To test IP fallback set `net.ntp_server` to an
independent upstream. Avoid choosing a machine that follows this receiver.

The V3 skips the GNSS UART and control pins, the GNSS TCP worker and the
large navigation ring. It uses UART0 at 115200 for faridctl, GPIO37 low for
battery measurement and direct SX1262 power control without the V4 FEM.
GNSS navigation requires the V4 receiver. Both profiles use GPIO14 for DIO1.

## V4.3 installation

The defaults select 16 MB flash, 2 MB quad PSRAM hardware, a single large
app partition and the USB Serial/JTAG console.

```sh
git clone https://github.com/RealBorg/Farid-ESP32-IDF.git
cd Farid-ESP32-IDF
idf.py set-target esp32s3
idf.py build
```

Run `idf.py set-target esp32s3` once when migrating from the previous layout.
It resets local build settings. Keep any old sdkconfig backups private because
they may contain credentials. The new build uses `partitions.csv`. The app
and system NVS retain their offsets. The LittleFS partition `tracks` now
starts at 0x187000 and includes the former 48 KiB of configuration and state
space. Its total size is 12 MiB plus 48 KiB.
The FARID menu controls initial uncertainty and unprovisioned PPS capture.
The component manager downloads joltwallet/littlefs 1.20.2 on the first build.

For the first upgrade use `idf.py flash` to install the new partition table.
Subsequent updates can use `flash` or `app-flash`. Neither flashes a
LittleFS image; a mountable tracks partition is preserved across firmware
updates. At boot, LittleFS attempts to mount the partition, formats it
only if mounting fails, and retries the mount. A failed mount can therefore
destroy existing files, including configuration and calibration; back up
before changing the partition layout. Formatting is not secure erasure.
If you used LittleFS at 0x193000, export those files before upgrading:
the shifted layout cannot mount that volume. If mounting and formatting
both fail, RAM tracking still works.

**Back up the board first.** Flashing replaces the existing bootloader,
partition table and application. Copy any MicroPython files, settings and
tracks you need before flashing. Use a spare board for the initial test.

```sh
umask 077
cp example.json config.json
# Edit config.json for this board before uploading.
./faridctl check config.json
idf.py -p /dev/ttyACM0 flash
# Wait for startup. Close any serial monitor with Ctrl+].
./faridctl cp config.json :
./faridctl reboot
```

## Device configuration and USB

Run `./faridctl check config.json` locally before uploading. It checks the
schema without opening a serial port or printing credentials. Static IP
configuration requires a dotted IPv4 netmask. Leave the gateway blank for LAN-only
access or supply a different host address on the same subnet for routing. With older firmware a failed upload returns a generic
error. Check SYS LOG for `Tracks RAM only: mount failed` if validation
passes. USB file commands require a mounted filesystem; RAM-only navigation
tracking remains accessible through HTTP. Back up existing files before
considering any partition erasure.

The firmware uses `config.json` on LittleFS. It no longer reads the former
`farid_cfg` or `farid_state` partitions. Save pending track points before the
upgrade. Have your config.json or credentials ready. Provision each board
over USB after flashing if needed. Without a valid config the receiver and USB work
with defaults and Wi-Fi stays off. Clock persistence is independent.

Use [example.json](example.json) as the configuration template.
It enables five-minute automatic beacon attempts and hourly autosave. Set
`lora.beacon` and `tracking.autosave` to zero to disable them. Connect an
antenna and check radio settings before enabling transmission.

Use the ESP-IDF Python environment or install pyserial. Close the monitor.
The default device is /dev/ttyACM0. Set FARID_PORT or pass `-p PORT` before
the command. Only one program should use the port at a time.

```sh
./faridctl ls
./faridctl cat nav_track.csv > track.csv
./faridctl cp :config.json .
./faridctl cp config.json :
./faridctl rm nav_track.csv
./faridctl cp notes.txt :
./faridctl cp photo.jpg :image.jpg
./faridctl cp :image.jpg .
./faridctl rm image.jpg
./faridctl sendmessage "text"
./faridctl sendbeacon
./faridctl gnss rate
./faridctl gnss version
./faridctl gnss pps
./faridctl gnss nav-dop
./faridctl gnss nav-clock
./faridctl gnss tim-tp
./faridctl gnss cfg-tmode
./faridctl reboot
./faridctl poweroff
```

- USB provides direct access to regular files in the LittleFS root.
  `ls` lists only existing files, `cat` and `cp :file destination` return
  their exact saved bytes, and `rm` deletes the named file on flash.
  In particular, `nav_track.csv` appears only when it exists on flash;
  USB commands neither export nor clear unsaved RAM tracking points.
  Autosave or SAVE TRACKING can create the file again after deletion.
  HTTP GET and DELETE of `/nav_track.csv` still operate on both saved
  and pending points.
- `cp localfile :` uploads under the local basename; `cp localfile :name`
  uploads under a chosen name. General files can contain arbitrary binary
  data (including empty files) and are streamed in 2 KiB chunks, limited
  by available filesystem space rather than a fixed JSON size. Remote names
  are single UTF-8 filenames up to 255 bytes, not directory paths. Internal
  temporary filenames are reserved. Downloads replace local destinations
  only on success; uploads stage a new file and rename it after a complete
  successful transfer, so a replacement requires enough free space for both
  versions until the commit.
- Uploads to `config.json` retain the validated UTF-8 JSON path (max 4096
  bytes). For a differently named local file use
  `./faridctl cp board.json :config.json`. Reboot to apply configuration
  changes. Keep private copies outside version control. Anyone with USB
  access can read the PSK. Credentials are plaintext on flash. HTTP has no
  config file endpoint. Use the matching updated firmware and `faridctl`
  for generic file commands.
- USB sends use the configured LoRa profile and require `lora.tx=1`. Success means queued. Messages take 1–249 UTF-8 bytes.
- Reboot and deep sleep flush pending points if the **running** autosave
  interval is nonzero. Otherwise save manually first. Press the button to wake.
- Include `net`, `gnss`, `lora` and `tracking`. Set `net.ssid` and `net.psk`
  for 2.4 GHz Wi-Fi. An empty SSID leaves Wi-Fi off. An empty `net.ip` uses
  station DHCP. For a static address provide ip and netmask. Gateway and dns
  are optional. AP mode requires a static IP and WPA2 passphrase.
- Set `gnss.baud` to the first speed to probe (default 115200), `gnss.pps` to
  1 for GPIO41 capture or 0 for NMEA only. Signed `gnss.calibration_us` adds
  to the NMEA UTC estimate in addition to wire time and the learned correction for that mode.
  It never shifts PPS observations.
- The firmware keeps the warm start estimate in `clockstate.json` and the
  retained position in `position.json`. These are regular files on flash
  and can be inspected with `faridctl cat` or downloaded with `faridctl cp`.
  The running firmware may update or recreate its state files; replacing or
  removing them can discard saved calibration or the retained fix on reboot.
  Keep backups before changing them.
- Config and state checkpoints are assembled in memory and committed by
  writing a temporary file, syncing it and renaming it over the old file.
  Track saves still append CSV rows.

## HOME and battery profiles

Use signed decimal degrees in the optional top-level `home` section.

```json
{
  "home": {
    "latitude": 0,
    "longitude": 0
  }
}
```

Omit `home` or set both coordinates to zero to keep normal station reconnect
behavior. A single zero is valid on the equator or prime meridian.
With HOME set and Wi-Fi
credentials present, the station starts normally. A valid GGA fix no older
than three seconds controls these transitions.

- At or within 100 m, enable the station and reconnect.
- Beyond 100 m, retain an active connection. Stop Wi-Fi on disconnect or
  if already disconnected. NMEA, the OLED and track recording continue.
- Without a fresh fix, keep the radio in its current power state. An enabled
  station keeps trying to reconnect. A stopped station waits for a HOME fix.

The V4.3 samples ADC1 GPIO1 every ten seconds with GPIO37 high during the
measurement. Eight calibrated readings are averaged using the nominal 4.9:1
divider. Check the reported voltage against a meter on your board.

| Battery | CPU | OLED idle timeout |
| --- | --- | --- |
| At least 4.1 V | 160 MHz | 300 s |
| Below 4.1 V | 80 MHz | 30 s |

Invalid readings retain the last valid profile, initially 80 MHz and 30 s.
The timeout counts from the last button action. When off, the first press
only wakes the display, even if held. SYS STAT and `/sys_stat.json` report
voltage, CPU speed, uptime, IP address, station status, configured SSID and
the ISO 8601 UTC firmware build time. JSON includes timeout and distance
when available. The former SYS STAT 2 page has been merged into SYS STAT.
The HOME coordinates are not served as configuration fields.

## Hardware

| L76K connection | ESP32-S3 GPIO |
| --- | --- |
| Supply enable, active low | 34 |
| UART1 TX to receiver | 38 |
| UART1 RX from receiver | 39 |
| Wake, active high | 40 |
| Rising PPS | 41 |
| Reset, active low | 42 |

Startup drives the supply enable low, wake high and reset high without
issuing a power cycle or a reset command. It probes for checksum-valid NMEA
at the configured baud for 3.5 seconds, then tries 9600 and 115200, skipping
duplicates. When 9600 works, it sends `$PCAS01,5` and verifies NMEA at
115200. After two failed switches it can keep receiving at 9600. The active
rate controls both timestamp corrections and calibration restoration.
The receiver gets these checksummed commands at the detected rate.

```text
$PCAS02,1000*2E
$PCAS03,1,1,1,1,1,1,1,1,0,0,,,0,0*02
$PCAS04,7*1E
```

The clock needs GNGGA plus a matching dated RMC or ZDA. The firmware does
not save receiver settings to flash. GPIO assignments are specific to V4.3.

## Display and services

The SSD1306 uses GPIO36 for Vext, GPIO21 for display reset, and GPIO17/18
for SDA/SCL. Click USER (GPIO0) to advance. Hold for more than 500 ms to open
the context menu. Click to move and hold to select. An idle menu closes
after 20 seconds. The first press after OLED timeout only wakes the screen.

| Action | Behavior |
| --- | --- |
| SEND BEACON | Queue a plaintext LoRa beacon with fresh position and time. |
| ENABLE WIFI AP | Start a WPA2-PSK access point with DHCP. Hidden when active or unconfigured. |
| ENABLE WIFI STA | Connect to the provisioned network. Hidden while STA is running. |
| DISABLE WIFI | Stop the active interface. Hidden while stopped. |
| SAVE TRACKING | Append the RAM track to LittleFS and clear the saved batch. |
| STANDBY | Stop Wi-Fi, turn off the screen, sleep the SX1262 and pull GNSS WAKE low. Light sleep retains the track in RAM. |
| POWER OFF | Shut down GNSS, OLED and radio power, then enter deep sleep. |
| BACK | Close the menu. |

AP and STA share the configured `ssid`, `psk`, static `ip` and `netmask`.
AP mode requires a static IP and WPA2 credentials. Leaving `ip` empty keeps
the station on DHCP and disables AP mode. A manual Wi-Fi choice overrides
HOME until reboot.

For example, provision the board at 192.168.1.106. At home the phone and
board use your access point. Away from home, choose ENABLE WIFI AP on the
board. It keeps 192.168.1.106 and serves DHCP to clients on the same subnet.
Leave Android on DHCP. Join the saved network if it does not reconnect,
and accept staying connected without Internet if prompted. Open
`http://192.168.1.106/lora_send` in either location. For HTTP transmission
set `lora.tx` to 1 in config.json, upload and reboot. Choose ENABLE
WIFI STA to return to the home network.

Release USER after choosing either sleep action. Press USER again to wake.
Standby restores the Wi-Fi policy and page and reacquires GNSS time with a
fresh PPS alignment. Power off starts a new boot on wake. **With autosave
disabled, use SAVE TRACKING before POWER OFF to keep unsaved points.**
With autosave enabled, power off attempts a final save and cancels shutdown
on failure.

Visit `/` for the UTC clock. The linked pages use the same layouts as the
OLED, including fixed digit positions, the centered date and sync status.
Each page links to its JSON data. `/sys_stat.json` reports `uptime` as a
duration such as `0d5h17m32s`. See `/sys_log` for the latest seven events, newest first, and
`/gnss.json` for receiver diagnostics.

TIME STAT shows active receiver and service flags. Dispersion is the NTP
packet's root dispersion rounded to microseconds. NMEA latency includes
wire delay, the active serial correction and the manual calibration offset.
NAV and astronomy times are UTC. The NAV footer shows current time and
omits seconds when space is tight.

Position pages show NOT AVAILABLE until the first fix. The last valid
position stays in RAM when the fix is lost. Its age in seconds appears at top right.
Only a fresh fix can affect HOME Wi-Fi decisions. NAV shows latitude and
longitude in large type. ECEF speed is ground speed. ECI speed includes
Earth rotation, assuming zero vertical velocity. NAV STAT lists satellites
in view, with positive SNR, and used in the fix, in that order. HDOP and
VDOP are dimensionless. Missing data appears as two dashes. NAV SKY works without a fix
and shows seven satellites per screen, strongest first, with no column header
(for example, `GL65 A:80 E:55 S:0`). An asterisk after the ID marks
satellites listed in GSA for the corresponding constellation.
The sky expires three seconds after the last block.

### Stable navigation API v1 — GET /nav.json

The public JSON contract is independent of OLED and web display fields.
All 15 keys are present on every successful response. Consumers can rely
on these names, meanings and types. Breaking changes require a new version.
This replaces the experimental `altitude_m`, `km_h` and `clock` representation.

| Key | JSON type | Meaning |
| --- | --- | --- |
| source | string | Position provider, currently `NMEA` |
| latitude, longitude | number or null | Decimal degrees, south and west negative |
| altitude | number or null | GGA height above mean sea level in metres |
| velocity | number or null | Horizontal speed in metres per second |
| course | number or null | Degrees clockwise from true north |
| time | integer or null | Current server clock, Unix UTC seconds |
| fix | string | Current solution, `NONE`, `2D` or `3D` |
| fix_time | integer or null | Unix UTC seconds from the position block |
| satellites | integer | Distinct visible satellites in GSV |
| satellites_received | integer | Visible satellites with positive SNR |
| satellites_used | integer | GGA count used by the current solution |
| hdop, pdop, vdop | number or null | Horizontal, position and vertical dilution of precision |

A fix expires after three seconds or on a block without a valid solution.
Coordinates, altitude, speed, course and fix_time describe the last valid
position, even during loss of fix. Missing measurements are null. With no
fix, satellites_used is zero and DOP values are null. The visible and
received counts expire with the block. Check `/time_stat.json` for time
synchronization. An undated position has a null fix_time.

UART1 runs in a dedicated task using select() and raw 8N1 driver reads.
The task publishes a snapshot at GPTXT. A new GNGGA or 1.5 s of silence
closes an unterminated block with `complete=false`. The start timestamp
subtracts the full GGA wire time (10 bits per byte including CRLF) from
sentence completion. The end timestamp records the last sentence completion.
Both are monotonic microseconds, subject to UART buffering and scheduling.

`/gnss.json` retains summary fields and adds `block_start_us`, `block_end_us`,
`block_duration_us`, and uppercase sentence keys such as `GNGGA` and `GNRMC`.
Summary and nested field names retain their original casing.
Coordinates use signed decimal degrees. Missing numbers are null.

`GNGSV` merges GPS (GP), BeiDou (BD) and GLONASS (GL) into one object.
Each satellite appears once, with its strongest reported signal. GNGSA
system IDs 1, 4 and 2 respectively identify which satellites get `used: 1`.
A satellite must appear in GSV to be listed. `GNGSA` reports the shared
solution when available. If fix types differ, the first sentence with the
highest fix type supplies the DOPs. For example, a partial response looks like

```json
{
  "GNGSV": {
    "GP12": {"elevation": 63, "azimuth": 70, "snr": 25, "used": 1},
    "GL88": {"elevation": 55, "azimuth": 86, "snr": 22, "used": 1}
  },
  "GNGSA": {"fix": 3, "pdop": 2.0, "hdop": 1.2, "vdop": 1.6}
}
```

The snapshot holds 80 satellite IDs and 12 other sentences. GSA and GSV
are merged directly without using sentence slots. Check `truncated` for overflow.

NAV TRACK displays the six latest waypoints, newest first, with latitude
and longitude to six decimal places and altitude where it fits within the
25-character row. UTC is omitted from the screen, but remains in the JSON
and CSV. The first valid
dated fix starts a 1,440-point RAM ring (24 hours at one point per minute).
Oldest points are overwritten when full. Use SAVE TRACKING or an autosave
interval comfortably below 24 hours to keep longer tracks. The file is
appended in place. After a successful save, NAV TRACK shows only points
recorded since the saved batch. A failed save retains the RAM track.
Saving does not restart the one-minute sampling interval. A 31-day example with 44,640 points uses about 2 MiB.
The filesystem does not rotate or overwrite old files when full.

GET `/nav_track.csv` or `/track.csv` streams the saved file followed by the
unsaved RAM points, with one CSV header. `/nav_track.json` reports the RAM
count, unsaved count and mount status. HTTP DELETE `/nav_track.csv` deletes
both the file and RAM history. Recording resumes on the next dated fix.
There is no HTTP authentication. Anyone with network access can read or
delete the track.

### Stable astronomy API v1 — GET /astro_sun.json and /astro_moon.json

Both endpoints always return the following JSON structure. The Moon
endpoint adds `new` and `full`; the Sun endpoint has only the seven common
top-level keys.

```json
{
  "latitude": null,
  "longitude": null,
  "altitude": null,
  "now": {"time": null, "azimuth": null, "elevation": null, "distance": null},
  "rise": {"time": null, "azimuth": null, "elevation": null},
  "transit": {"time": null, "azimuth": null, "elevation": null},
  "set": {"time": null, "azimuth": null, "elevation": null},
  "new": {"time": null},
  "full": {"time": null}
}
```

| Key | JSON type | Meaning |
| --- | --- | --- |
| latitude, longitude | number or null | Decimal degrees, south and west negative |
| altitude | number or null | Last known observer altitude in metres |
| time (in every event) | integer or null | Unix UTC seconds (time_t) |
| azimuth, elevation | number or null | Degrees, azimuth clockwise from true north and elevation above the horizon |
| distance (in now) | number or null | Topocentric distance to the Sun or Moon in metres |

The observer is the last known position, as with `/nav.json`. Rise, transit
and set describe the current UTC day. A missing fix, clock or event
(e.g. during polar night) produces null measurements, not missing keys.
The current time and next new/full moon times can be available even without
a position. The new and full moon events are the next occurrences after
the current time. Rise and set use the upper limb with standard refraction;
angles refer to the geometric centre. Moon phases use Meeus chapter 49 and
an approximate TT to UTC offset of 69.184 seconds. Event times are estimates,
serialized as integer seconds; the display rounds event times to the
nearest minute and displays distances in kilometres.

Use a trusted LAN. The raw read-only TCP stream accepts two clients. Slow
readers are disconnected. It does not interpret GPSD commands or allow UART writes.
HTTP and TCP expose location without authentication.

```sh
nc 192.168.1.107 2947
# Read-only HTTP and TCP smoke test
python tests/device.py 192.168.1.107
```

## LoRa and autosave options

The table lists defaults for omitted JSON fields. The example explicitly
sets the two intervals as described above.

| Key | Values | Default |
| --- | --- | --- |
| lora.rx | 1 enables radio reception, 0 disables | 1 |
| lora.tx | 1 allows HTTP, USB, menu, beacon and timing transmissions, 0 blocks all | 0 |
| lora.beacon | Seconds between automatic attempts, 0 disables | 0 |
| lora.channel | 0–80, frequency in MHz equals 850 plus channel | 18 |
| lora.bw | 0, 1, 2 for 125, 250, 500 kHz | 0 |
| lora.sf | 7–12 | 7 |
| lora.cr | 1–4 for 4/5 through 4/8 | 1 |
| lora.pwr | Nominal connector power, 10–22 dBm | 22 |
| lora.netid | 0–255 | 0 |
| lora.addr | 0–65535 | 0 |
| tracking.autosave | Seconds between saves, 0 disables | 0 |

Connect an antenna before sending. Verify local frequency, power and airtime
limits for the selected profile. The FEM power model is an estimate.
The OLED action, USB and periodic text beacons use the configured address,
network ID and power. The web **Send text beacon** button uses the form's
Address, Net ID and TX power. They broadcast plaintext coordinates with six decimal places and
UTC microseconds, e.g. `§2026-12-22T00:39:06.123456Z 12.500000N 45.250000E`.
The UTF-8 payload uses the existing address/network header and CRLF terminator.
Attempts without a recent fix and dated clock, or during transmission, are skipped.

`/lora` shows recent messages. `/lora_stat` shows the radio profile and counters.
Set `lora.tx` explicitly when upgrading a broadcaster. Enabling it lets
anyone on the LAN submit plaintext messages via `/lora_send`. Check the
beacon interval too. With both flags zero the radio is held in reset.
RX-only and TX-only operation are supported. Reboot after uploading.
The form starts with the JSON values and retains its per-send overrides for
ordinary messages and manual beacons. **Send text beacon** uses Address,
Net ID and TX power from the page; **Send ntp beacon** uses Net ID and TX
power, but its source address is the device IPv4 address. Neither requires
a message. The overrides do not change configuration or scheduled beacons.
A successful response means queued, not transmitted.

## NTP clients and broadcasts

The three settings below are optional on both boards. Old JSON files continue
to work. All three are disabled when omitted.

| Key | Meaning |
| --- | --- |
| `net.ntp_server` | IPv4 address or hostname, empty disables UDP polling |
| `lora.ntp_broadcast` | UTC interval in seconds, 1–3600, zero disables periodic transmission |
| `lora.ntp_listen` | 1 to accept interleaved broadcasts on this network ID, 0 to ignore |

For an initial pair, set `lora.tx` to 1 and `lora.ntp_broadcast` to 16 on .106 and
`lora.ntp_listen` to 1 on .101. Keep channel, bandwidth, spreading factor,
coding rate and network ID identical. Set the normal location beacon interval
to zero during timing tests. Check antenna, power and aggregate airtime
before transmitting. The 58-byte SF7/BW125 CR4/5 frame takes about 113 ms.
The scheduler skips a slot when busy and suppresses intervals too short for
one packet plus 100 ms. Allow extra space for other broadcasters.

The radio source ID is the configured IPv4 address, even with Wi-Fi off, or
the current DHCP address. Transmission waits for an address and a live GNSS
or IP reference. LoRa-derived time is never rebroadcast on LoRa. The last
address octet modulo four selects the quarter of the UTC interval. With
16 seconds, .104 through .107 start at seconds 0, 4, 8 and 12 modulo 16.
Identical slots can collide. No IP or UDP stack runs on the radio link.
The **Send ntp beacon** button requests one binary NTP frame immediately
through the same radio task, without waiting for or changing a scheduled
slot. It requires TX enabled, a valid local IP and a live non-LoRa clock.
If periodic broadcasts are disabled, the one-shot frame advertises a
16-second interval. Two matching frames are still needed for a receiver's
first timing sample. Manual NTP broadcasts on the most recently selected
alternate Net ID retain separate TxDone history from the configured Net ID,
so tests on another network do not break the configured timing stream.

Each binary frame contains the network ID, byte 123, four source IPv4 bytes,
four broadcast bytes (255.255.255.255) and a 48-byte NTPv4 mode 5 packet.
The SX1262 supplies CRC. Text messages keep their existing framing.
[RFC 9769 section 4](https://www.rfc-editor.org/rfc/rfc9769.html#section-4)
defines the timestamp pairing. The transmit field estimates this packet's
end. The next origin field carries the previous TxDone time. The receiver
pairs that with the previous RxDone edge for that source. Initial acquisition
takes two matching frames. Missing, duplicate or unpaired frames do not
discipline the clock. Each of up to eight broadcasters has an independent
Kalman filter and expires two advertised poll periods after reception.
With `lora.rx` and `lora.tx` enabled, set `lora.ntp_listen` to 1 and `lora.ntp_broadcast` to 16 on .104–.107
to observe the other three boards. Each board broadcasts its own live GNSS
clock even if UDP selects a peer. If GNSS expires, only a live IP clock can
take its place on transmit.

Numeric IPv4 addresses bypass name resolution. On the same subnet, the
station needs neither DNS nor a default gateway. Check `ntp_client_status`
on `/time_stat.json` for the latest poll result. A clock remains null until
an accepted sample. `waiting_for_sta` requires a connected station.
`reference_loop` means the upstream advertises this board as its reference.
Choose an independent upstream or configure that server to exclude this
board from source selection. A loop or unsynchronized upstream withdraws
an existing estimate. A timeout alone allows it to coast until expiry.

The UDP client runs independently in STA mode every 64 seconds. It resolves
one IPv4 upstream, sends mode 3 to port 123 and accepts a matching 48-byte
mode 4 reply. It estimates UTC from the two server timestamps and the local
monotonic round trip. It expires after 192 seconds. PPS, NMEA, each LoRa peer
and the IP client independently estimate phase, rate and covariance against
the same free-running oscillator. The server ranks live estimates by root
dispersion plus half the root delay, retaining its current source until a
challenger improves that estimate by roughly 10% or the source expires.
A housekeeping check runs on the main loop (normally every 500 ms).
It reranks once a minute and when availability changes. New observations
refresh the cached mapping immediately. The UDP request handler copies
one mapping and checks freshness, so an expired source reports LCL even
between housekeeping checks. With no live source it reports unsynchronized holdover. Remote sources
increment stratum and use the upstream IPv4 reference ID. NTP precision
continues to describe local clock-read resolution. Clients are unauthenticated.
Use only trusted sources. A network ID and CRC cannot authenticate time.

Check `/time_stat.json` for source, upstream, stratum and synchronization,
and `/lora_stat.json` for tx_edges, rx_edges, missed_edges, ntp_sent and
ntp_samples. DIO1 carries both completion IRQs. MCPWM latches the rising
edge while SPI status identifies the event. On V4, dated GPIO41 PPS captures
bracketing TxDone allow interpolation before the next broadcast. Otherwise
the current clock mapping estimates UTC at the captured edge. The diagnostic
event_ns is local monotonic time. event_utc_s and event_utc_ns give the
corresponding transmitted timestamp in separate integer fields.

This is experimental one-way LoRa time transfer. The receiver starts with
zero path correction and learns a signed offset per peer. It retains the
provisional 1 ms dispersion allowance plus clock aging even after learning.
Event timestamps and virtual clock comparisons retain fractional
microseconds. The UDP service still operates in microseconds. Neither sub-microsecond accuracy nor the
dispersion model has been verified on hardware.

## Check the time service

On a trusted LAN, substitute the IP reported by the board.

```sh
curl http://192.168.1.106/time_stat.json
```

| Serial code | HTTP source | Meaning |
| --- | --- | --- |
| 0 | WAIT | No matched GGA and date yet |
| 1 | NMEA_RTC | Dated GGA without a fix or positive GSV signal, unsynchronized |
| 2 | NMEA_SAT | Positive GSV SNR without a qualified fix |
| 3 | NMEA_2D | Valid GGA and 2D GSA |
| 4 | NMEA_3D | Valid GGA and 3D GSA |
| 5 | NMEA_PPS | Three consecutive qualified UTC timestamps paired with hardware pulses |
| 6 | LoRa | Interleaved LoRa broadcast client |
| 7 | NTP | IPv4 unicast client |
| — | HOLDOVER | Coasting since PPS, or no matched timing observation for over two seconds |

Valid mode-3 IPv4 NTPv3/v4 requests receive replies throughout acquisition
and outages. The estimator's internal source and the NTP reference can differ.
Check `reference_id`, `synchronized` and `dispersion_us` on /time_stat.json.

| Reference | Selection and dispersion |
| --- | --- |
| PPS | A locked observation within two seconds. Uses PPS phase, rate and oscillator wander. |
| NMEA | A current SAT, 2D or 3D observation within two seconds. The oscillator estimate is capped by the serial path error when usable. |
| LoRa / NTP | Active secondary reference. Wire reference ID is the upstream IPv4 address. |
| LCL | No current reference. Oscillator uncertainty grows with time. LI=3 and stratum 16 mark the reply unsynchronized. |

Before the first UTC observation the reference timestamp is zero, root
dispersion is maximal and packet times are placeholders based on uptime.
A positive GSV SNR is a policy heuristic, not proof of receiver time validity.
The serial cap assumes valid UTC and a stable distribution of receiver delay.
The reference timestamp tracks the last actual phase correction.

The compact
JSON is specific to this firmware. UTC is Unix microseconds, while
`sample_tick_us` and `last_step_tick_us` are monotonic microseconds since
boot. `phase_resets` includes acquisition. A validated PPS acquisition or an NMEA jump over 250 ms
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
of PPS, and a Wi-Fi disconnect. Verify unsynchronized LCL replies when all sources expire.

## Timing design and limitations

- Each input owns its estimator state. Readers take a short protected
  copy. No socket calls or floating-point work occur in the capture ISR.
- MCPWM latches GPIO41 rising edges. A software capture during startup relates the free-running counter to esp_timer. The task resolves
  rollover against monotonic time. CPU speed is fixed within each battery profile. APB stays at 80 MHz
  and light sleep stays disabled. If software alignment times out or spans over 100 µs, the board
  continues with NMEA. Check the logged window against a physical reference.
- GGA completion is timed in the UART task. The parser checks checksums and
  dates (2020–2099), accounts for sentence wire time, and uses the dated
  sentence for the calendar. UART buffering, receiver epoch errors and
  incorrect pulse association remain possible sources of bias.
- Separate phase/frequency fits track hardware PPS and serial time.
  The configurable 45 ms NMEA bias allowance is a startup prior for unknown
  receiver delay. Every 15 minutes the main task can save a
  changed estimate in `clockstate.json` while PPS is fresh and frequency sigma
  is at most 10 ppm. Delay, frequency and checkpoint count survive network
  changes. On reboot, matching baud allows a warm start with full initial
  uncertainty. Learned offsets are checkpointed separately in the same file, even without
  a current PPS lock. UTC and oscillator phase are never restored. UTC is virtual and independent of the OS RTC.
- NTPv3/v4 server mode uses IPv4 and a fixed 16-client Xleave history keyed
  by IP. Send completion approximates stack handoff. Wi-Fi RX and TX
  timestamps are software estimates. Startup measures the smallest positive
  increment across 4096 esp_timer reads and rounds its log2 seconds to the
  nearest integer for the precision field. Neither the uncertainty estimate nor hardware capture establishes
  measured UTC accuracy. Leap-second announcements and NTS are unsupported.

## Read-only L76K diagnostics

On a V4 with the GNSS UART running, close the serial monitor and start with
`./faridctl gnss rate`. Configuration and version queries send a zero-payload
CASIC poll; `nav-dop`, `nav-clock` and `tim-tp` request a single report via
CFG-MSG (06 01, rate 0xFFFF), since direct NAV/TIM polls were rejected on
the tested L76K. The existing UART task handles both requests. Replies go
to USB as JSON. No query resets the
receiver, writes settings, changes pulse output or flushes NMEA data.

| Command | CASIC class and ID | Result |
|---|---|---|
| `gnss rate` | CFG-RATE 06 04 | Positioning interval in ms, usually 1000 |
| `gnss version` | MON-VER 0A 04 | Software and hardware strings |
| `gnss pps` | CFG-TP 06 03 | Period and width in µs, mode, polarity, time base, time source, delay in seconds and raw hex payload |
| `gnss nav-dop` (`dop`) | NAV-DOP 01 01 | Receiver runtime in ms, position, horizontal, vertical, north, east and time DOP |
| `gnss nav-clock` (`clock`) | NAV-CLOCK 01 11 | Clock frequency bias, accuracy estimates and GPS, BeiDou and GLONASS time details |
| `gnss tim-tp` (`tp`) | TIM-TP 02 00 | Next pulse quantization error in seconds and ns, week and time of week in seconds, reference time and UTC validity |
| `gnss cfg-tmode` (`tmode`) | CFG-TMODE 06 06 | Timing mode, ECEF fixed position and variance, survey duration and variance limit |

Names are case insensitive. `pps` still queries the pulse configuration;
`tim-tp` queries the next pulse's timing information. All four new queries
include the original payload as `raw` hex. Nonfinite numeric fields are JSON
null. NAV-CLOCK includes raw accuracy fields because CASIC revisions differ
on `tAcc` scaling: `time_sigma_ns_assuming_m2` uses the 85-page specification's
range variance and `time_sigma_ns_assuming_s2` the older specification's
time variance. Neither interpretation is verified for the L76K. The frequency
estimates use the documented 1/c and 1/c² scales. TIM-TP flags and signed
quantization error are reported without applying a correction to UTC.
CFG-TMODE modes 0, 1 and 2 mean auto, survey-in and fixed respectively. Its
protocol overview lists 28 bytes but the detailed layout lists 40. A valid
28-byte reply is returned as raw hex with `decoded: false`, not guessed.

CFG-RATE is the documented L76K control query. The other queries come from
the broader [CASIC protocol specification](https://espruino.microcosm.app/api/v1/files/68b597874e0a617692ebebc6a878032f76b34272.pdf)
and may be unsupported. Mode and time base codes vary by firmware. The
diagnostics never set a timing mode or enable periodic message output.
A negative acknowledgement indicates rejection. A CFG-MSG acknowledgement
without the expected NAV/TIM report produces a distinct timeout message.
A timeout after two seconds is inconclusive, especially if CFG-RATE also
times out. V3 has no receiver. The timing code still expects 1 Hz rising edges.

## GNSS HTTP API

All seven GET routes poll the receiver on demand and return the most recent
reply, rather than a cached copy. NAV and TIM reports use the same CFG-MSG
output-once mechanism as the USB diagnostics. Requests are serialized with
USB traffic; another in-flight query returns a busy error rather than
consuming its response. No diagnostic enables periodic receiver output.

| HTTP request | CASIC message | JSON fields |
|---|---|---|
| GET /gnss/cfg-tp | 06 03 | `interval`, `width`, `enable`, `polar`, `timeRef`, `timeSource`, `userDelay` |
| POST /gnss/cfg-tp | 06 03 | Pulse configuration write; success is `{"ack":true,"enable":N}` |
| GET /gnss/cfg-tmode | 06 06 | `mode`, `fixedPosX`, `fixedPosY`, `fixedPosZ`, `fixedPosVar`, `svinMinDur`, `svinVarLimit` |
| POST /gnss/cfg-tmode | 06 06 | Timing mode write; success is `{"ack":true,"mode":N}` |
| GET /gnss/nav-sol | 01 02 | `posValid`, `numSV`, `ecefX`, `ecefY`, `ecefZ`, `pAcc` |
| GET /gnss/tim-tp | 02 00 | `qErr`, `tow`, `wn`, `refTime`, `utcValid` |
| GET /gnss/nav-clock | 01 11 | `freqBias`, `tAcc`, `fAcc` |
| GET /gnss/nav-timeutc | 01 10 | `tAcc`, `valid`, UTC date/time fields |
| GET /gnss/nav-dop | 01 01 | `pDop`, `hDop`, `vDop`, `nDop`, `eDop`, `tDop` |

NAV and TIM reports also include receiver `runTime` in milliseconds. ECEF positions
are doubles in metres; position variances (`pAcc`, `fixedPosVar`,
`svinVarLimit`) are in m². TIM-TP `qErr` is an R4 float in seconds, and
`tow` is an R8 double in seconds. The clock accuracy and bias fields are
raw CASIC values, not converted standard deviations or ppb; CASIC
revisions differ on their scaling. Validity flags are numeric, not
booleans. Nonfinite numeric fields are JSON null. Zero accuracy or DOP
is not evidence of a perfect fix. A 28-byte CFG-TMODE response is an
error on HTTP (the USB diagnostic still returns raw bytes).

Example, replacing the IP with one receiver's address:

```sh
base=http://192.168.1.104
for report in cfg-tp cfg-tmode nav-sol tim-tp nav-clock nav-timeutc nav-dop; do
    curl -sS "$base/gnss/$report"
    echo
done

# Start a survey-in (minimum 300 seconds, variance limit 1 m²).
curl -sS -H 'Content-Type: application/json' \
    -d '{"mode":1,"svinMinDur":300,"svinVarLimit":1.0}' "$base/gnss/cfg-tmode"

# Fixed mode: X, Y, Z must be the antenna's actual ECEF coordinates in m.
# Substitute your own coordinates, e.g. from NAV-SOL after a valid fix:
curl -sS -H 'Content-Type: application/json' \
    -d "{\"mode\":2,\"fixedPosX\":$X,\"fixedPosY\":$Y,\"fixedPosZ\":$Z,\"fixedPosVar\":1.0}" \
    "$base/gnss/cfg-tmode"

# Return to autonomous mode.
curl -sS -H 'Content-Type: application/json' -d '{"mode":0}' "$base/gnss/cfg-tmode"
curl -sS "$base/gnss/cfg-tmode"
```

All writable GNSS configuration endpoints accept a nonempty JSON object
containing **only the fields to change** (or all fields if desired).
The server validates supplied fields, reads the current receiver block,
overlays the supplied values and writes the modified block, preserving
every unspecified byte. Selecting a different timing mode does not erase
stored fixed coordinates or survey settings. Mode 0, 1 or 2 and their
parameters may be changed independently. No extra lock spans the read and
write; the existing UART transaction handling remains unchanged.

CFG-TMODE uses the detailed 40-byte layout. The server requires a
checksum-verified ACK-ACK matching the write. Invalid JSON, unknown,
duplicate or out-of-range fields return HTTP 400; unsupported content
types return 415. NACK, invalid response or unsupported payload length
returns 502, timeout returns 504, and a busy, asleep or unavailable
receiver (including V3, which lacks GNSS) returns 503.
A failed read prevents any write. Poll again to inspect the effective
configuration. An ACK is not proof that the L76K implements stationary
timing, nor that survey-in has finished.

### PPS configuration (CFG-TP)

CFG-TP is independent of CFG-TMODE and TIM-TP. GET polls the 16-byte
configuration; POST accepts any subset of the fields below, in native
CASIC units:

| Field | Wire type | Values |
|---|---|---|
| `interval` | U4 | Period in µs (positive) |
| `width` | U4 | Pulse width in µs (positive, less than interval) |
| `enable` | U1 | 0 off, 1 on, 2 auto-maintain, 3 valid-position only |
| `polar` | U1 | 0 rising, 1 falling |
| `timeRef` | U1 | 0 UTC, 1 satellite time |
| `timeSource` | U1 | 0 GPS, 1 BDS, 2 GLN; 3 reserved; 4 BDS preferred, 5 GPS preferred, 6 GLN preferred, other codes automatic per CASIC |
| `userDelay` | R4 | Signed delay in seconds (finite single-precision value) |

The wider CASIC specification defines these codes; actual support is
receiver/firmware dependent. An HTTP 200 confirms a checksum-verified
ACK-ACK for 06 03, not actual PPS output or timing accuracy.
Unknown, duplicate, nonnumeric or out-of-range fields return 400.
Receiver rejection/timeout/unavailability use the same error status
codes as CFG-TMODE. Updating the interval or width validates their
relationship against the current configuration; other fields are preserved.

```sh
# Change only the pulse generation mode to auto-maintain.
echo '{ "enable": 2 }' | POST -c 'application/json' "$base/gnss/cfg-tp"

# Or use curl.
curl -fsS -H 'Content-Type: application/json' \
    -d '{"enable":2}' "$base/gnss/cfg-tp"

# Return to fix-only pulse generation.
echo '{ "enable": 3 }' | POST -c 'application/json' "$base/gnss/cfg-tp"
```

No CFG-CFG save or receiver reset is sent. The firmware still expects
1 Hz rising PPS edges and qualified UTC timing (either a 3D fix or a
fresh valid NAV-TIMEUTC solution). Changing interval, polarity, time
reference or delay can affect timekeeping; a free-running/maintained PPS
is not necessarily accurate UTC. Neither endpoint forces the ESP32 to
accept unqualified pulses.

These are LAN administration endpoints: the HTTP server does not
authenticate GNSS requests. Do not expose them to untrusted networks.

## Independent PPS and NMEA clocks

Every dated GGA block updates exactly one serial clock. A valid position
and the highest GSA dimension take precedence over GSV signal evidence.
Each class retains its own phase window, frequency fit, sample count and
uncertainty when the receiver changes class. Only the current class is
eligible for synchronized service. RTC is diagnostic and always unsynchronized.

With GPIO41 enabled, a 3D block can also date a pulse, using a provisional
20 ns receiver sigma. When there is no 3D fix, the UART task automatically
requests NAV-TIMEUTC about once per second (one-shot CFG-MSG; no change to
periodic output). USB/HTTP queries take priority over new background polls.
A complete UTC validity mask (bits 0–2), finite positive time variance and
a recent UTC label matching the current or preceding two NMEA seconds
qualify PPS independently of position. Reports more than 2.5 s old,
unavailable accuracy (zero), expired leap-second correction or contradictory
calendar labels cannot qualify. The receiver sigma is the larger of 20 ns
and the reported range variance's square root divided by the speed of light,
rounded up to nanoseconds. This is a receiver estimate, not measured PPS
accuracy; fixed or surveyed position errors can still bias timing.

Three consecutive valid associations establish NMEA_PPS in either case.
A change between 3D and timing-only qualification requires requalification;
losing timing validity or missing the pulse withdraws that reference.
Inspect /observations.json to distinguish raw PPS captures from qualified
UTC associations. The NMEA position/track and serial clock classification
remain independent of timing-only PPS.

The filter adds receiver variance to edge noise. Capture rounding and
alignment contribute additional uncertainty. NTP dispersion retains at
least three times the receiver sigma. Quality changes trigger reranking.

On PPS loss with live NMEA and no learned offset for that mode, the firmware projects both mappings to the
handoff tick and adds their signed difference to the served NMEA copy.
It freezes the correction without changing either fit or reducing NMEA
dispersion. The PPS anchor must be at most four seconds old, the serial
fit must be continuous and the difference must be below 250 ms. A reset
of the serial fit clears the correction. With no valid source the server
coasts unsynchronized. Other handoffs and subsequent jitter can still step UTC.

PPS measurements use the hardware edge timestamp directly. The estimator
compares frequency averages over adjacent intervals of 1, 2, 4, ... up to
32768 pulses. It estimates edge noise at the shortest scale and looks for
excess variation above that noise on longer scales. It retains an estimate
of the statistical resolution when drift is too small to resolve. Measurement
triples never span a gap. Each board learns its own frequency random walk
`q` in ppm²/s. The startup alignment window contributes a shared uncertainty
that additional edges cannot average away.

During holdover, the state consists of phase (µs), rate (ppm), their
variances Pxx and Pyy and cross-covariance Pxy. For elapsed seconds t:

- Pxx grows by 2 t Pxy + t² Pyy + q t³/3.
- Pxy grows by t Pyy + q t²/2.
- Pyy grows by q t.

NTP dispersion includes frequency uncertainty and integrated walk between
samples. Three-sigma values are estimates under this model. Abrupt thermal
changes, correlated delays and bad UTC labels can exceed them.

### NMEA frequency baseline

Each NMEA serial class measures long-term mean frequency with a constant-rate
Kalman fit. It uses constant memory. A fixed serial delay shifts phase and
cancels from the slope. The manual offset stays fixed throughout the run.
Learned offsets affect only the served copy, keeping the slope independent
of calibration updates. A 1 ms minimum observation sigma limits the influence
of exceptionally quiet intervals on the frequency fit.

The phase estimate projects the last nine serial offsets to the current
tick and takes their median. Second differences estimate timestamp noise.
The configured bias allowance remains in the phase budget. Gaps over
2.5 seconds clear the short window. Changes of fix quality, loss of PPS
and reacquisition leave the serial rate history intact. A discrepancy over
250 ms restarts the fit. Standby and reboot also start a new baseline.

Oscillator temperature changes and aging can make the long-term mean
differ from the current rate. Changes in receiver delay can mimic drift.
The fit sigma assumes constant frequency and independent noise. It can
underestimate the uncertainty of extrapolation during an outage.

### Automatic path calibration

Each receiver learns the signed correction **reference UTC minus raw UTC**.
It adds the correction once when publishing a clock. A positive offset
advances the served time. Changing a correction invalidates interleaved
timestamp history. The independent phase and frequency fits stay intact.

- NMEA_SAT, NMEA_2D and NMEA_3D learn separately at the detected baud.
  The comparison removes the manual trim so it remains additive. The reference
  is PPS at GGA reception, including up to 30 seconds of holdover when
  modeled dispersion stays within 1 ms. NMEA_RTC remains unsynchronized.
- LoRa compares the matched TxDone and RxDone edges. Training requires two
  consecutive low-dispersion PPS broadcasts and uses local PPS interpolation
  when available. The path correction follows the sender IPv4 address across
  source changes. Changing channel, bandwidth, spreading factor, coding rate
  or network ID invalidates stored radio offsets. Moving nodes can change
  propagation delay. Allow time for recalibration after moving them.
- Without local PPS, a fresh IP clock with at least three samples can train
  once per poll. Maximum root distance is 10 ms for serial and 5 ms for radio.
  A radio comparison uses the IP estimate saved at RxDone and excludes the
  broadcaster itself as IP server. Network calibration adds the corresponding
  allowance to dispersion and cannot overwrite PPS calibration. Use a trusted,
  independent NTP server. Asymmetric delay or shared upstream errors can bias
  these estimates.
- Each batch uses nine observations. Errors above 150 ms for serial or 20 ms
  for radio are rejected. The middle seven must span at most 20 ms or 2 ms,
  respectively. A new median takes effect immediately, with a 250 µs serial
  or 1 µs radio deadband. Changed offsets are saved every 15 minutes.
  Older checkpoints seed only the 3D serial correction at matching baud.

In `/time_stat.json`, compare `minus_selected_ns` with
`corrected_minus_selected_ns` while an independent reference is selected.
`learned_offset_ns` is null until available. `applied_offset_ns` includes
any temporary handoff adjustment when no learned value exists.
`calibration_samples` counts observations in the pending batch.
`calibration_floor_us` gives the extra allowance for IP calibration.

### Recording observations

Raw events stay in a 128-entry RAM ring on each board. A slow polling
client can lose events.

`GET /observations.json?after=123` returns events after sequence 123.
Check `boot`, `last` and `dropped` before joining batches. Each event has a
global `seq`, a per-slot `slot_seq`, and the latest chip temperature in
millidegrees Celsius or null. Slots 0–5 are PPS, RTC, SAT, 2D, 3D and IP.
Slots 6–13 identify LoRa receivers by peer address and slot 14 holds shared
DIO1 edges. Use the peer field when slots are reused.

- `pps`, `tx` and `rx` carry the wrapping MCPWM counter in `ticks`.
  `ticks_per_us` gives its scale. `local_ns` is extended monotonic time.
- `pair` labels a PPS edge with UTC. `gga` gives the estimated start of the
  GGA sentence and its untrimmed UTC label. `ntp` and `lora` give the
  unfiltered midpoint or matched edge. `utc_ns` is full Unix nanoseconds,
  zero when unavailable. Preserve it as a 64-bit integer.
- `acquired` and `lost` mark changes in source eligibility.

### Reading /time_stat.json

```sh
curl -fsS http://192.168.1.106/time_stat.json | jq '{selected_clock, comparisons_ns, clocks, lora_peers}'
```

All mappings are projected to the same `comparison_tick_us` before HTTP
transmission. `clocks.lora` represents the preferred radio peer.
`lora_peers` contains individual records keyed by IPv4. Unobserved clocks
and comparisons involving expired clocks are null except for serial
`minus_selected_ns`, which also projects inactive fits for transition analysis.
Check their age before interpreting these differences. Positive A minus B means
A reads later. The following fields are available for each clock.

- `utc_s` and fractional `utc_ns` give the projected time. `offset_us` is UTC
  minus time since boot. `minus_selected_ns` and `minus_pps_ns` are signed.
- `phase_correction_ns` and `frequency_adjustment_ppb` describe the latest
  update. `frequency_ppb` is the resulting rate correction. `phase_sigma_ns`
  and `frequency_sigma_ppb` describe modeled uncertainty. Use
  `root_distance_us` to include upstream and path allowances.
- `rx_minus_tx_ns` compares the local PPS-interpolated RxDone with the
  sender's TxDone for the last paired observation, when available. It
  includes radio delay and clock disagreement. Count each observation
  once using `comparison_tick_us - age_us` per peer. Shared oscillator and
  reference errors can cancel in differences, so agreement alone cannot
  establish absolute UTC accuracy.

- `pps_input_sigma_ns` shows the assumed receiver noise for the current
  PPS sample or null. `nmea_correction_us` shows the temporary PPS handoff
  adjustment when no learned offset exists. The top-level UTC includes the adjustment when NMEA
  wins. Per-clock UTC and pairwise differences retain the original fits.
- `clocks` has seven keys: `NMEA_RTC`, `NMEA_SAT`, `NMEA_2D`, `NMEA_3D`,
  `NMEA_PPS`, `lora` and `ntp`. The old aggregate GNSS entry is removed.
  `selected_clock` identifies one of these or `none`. Each populated entry
  includes `baseline_us` and `last_step_us`. Check `synchronized` for validity.
- `comparisons_ns.nmea_minus_pps` compares the current serial class with PPS.
  LoRa and IP each have separate comparisons to both local clocks.
- `selection_tick_us` records the most recent ranking. `nmea_baseline_us`
  spans the latest serial class. `pps_age_us` is -1 until lock. `rate_walk_ppm2_s`
  is the PPS estimate of q. The previous mixed-filter handoff fields
  have been retired.
- `fit_ppb` and `fit_sigma_ppb` retain fractional ppb for analysis.
  The operational rate correction still uses integer ppb.

For a bench test, log both clocks once per second through PPS loss and
return. Check the NMEA sample count and baseline across both transitions.

## Host regression tests

Run `sh tests/run.sh` with a C11 compiler. The tests exercise the same portable
timing component as the firmware, including signal-only service, invalid input,
calendar conversion, capture rollover, PPS lock and fallback, frequency
tracking, delayed callbacks, NTP packet fields and Xleave invalidation.
Run `LONG_TEST=1 sh tests/run.sh` to simulate 90 days of one-second
NMEA samples with fixed bias and jitter. The hardware drivers still require a board test.

Run `python tests/usb_test.py` in an activated ESP-IDF environment on Linux
with a C compiler and zlib headers to test the client and C handler on a pseudo-terminal.

With ESP-IDF activated, `sh tests/run.sh` also tests NMEA blocks, clock spacing, navigation views, uptime and message display.
