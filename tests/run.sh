#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d ./build-test.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Icomponents/timing/include \
  tests/test.c components/timing/*.c -lm -o "$tmp/test"
"$tmp/test"
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Icomponents/timing/include \
  tests/casic.c components/timing/casic.c -o "$tmp/casic"
"$tmp/casic"
python3 tests/gnss_test.py
if [ "${LONG_TEST:-0}" = 1 ]; then
    cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Icomponents/timing/include \
      tests/long_rate.c components/timing/*.c -lm -o "$tmp/long_rate"
    "$tmp/long_rate"
fi
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Icomponents/timing/include \
  tests/client.c components/timing/*.c -lm -o "$tmp/client"
"$tmp/client"
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Imain -Icomponents/timing/include \
  tests/report.c main/clock_report.c components/timing/*.c -lm -o "$tmp/report"
"$tmp/report" | python3 tests/report.py
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Imain tests/controls.c -lm -o "$tmp/controls"
"$tmp/controls"
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Imain -D_POSIX_C_SOURCE=200809L tests/actions.c main/track_file.c -lm -o "$tmp/actions"
"$tmp/actions" "$tmp/nav_track.csv"
if [ -n "${IDF_PATH:-}" ]; then
    json="$IDF_PATH/components/json/cJSON"
    # Host-only declarations in radio_host.c stand in for the ESP hardware.
    mkdir -p "$tmp/mock/driver" "$tmp/mock/freertos"
    touch "$tmp/mock/driver/gpio.h" "$tmp/mock/driver/spi_master.h" \
      "$tmp/mock/freertos/FreeRTOS.h" "$tmp/mock/freertos/queue.h" \
      "$tmp/mock/esp_timer.h" "$tmp/mock/esp_netif.h" "$tmp/mock/esp_http_server.h"
    cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
      -I"$tmp/mock" -Imain -Icomponents/timing/include -I"$json" \
      tests/gnss_http.c components/timing/casic.c "$json/cJSON.c" -lm -o "$tmp/gnss_http"
    "$tmp/gnss_http"
    for profile in v4 v3; do
        flags=""
        if [ "$profile" = v3 ]; then flags="-DCONFIG_FARID_V3"; fi
        cc -std=c11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter -D_POSIX_C_SOURCE=200809L \
          $flags -I"$tmp/mock" -Imain -Icomponents/timing/include -I"$json" \
          tests/radio_host.c components/timing/*.c "$json/cJSON.c" -lm -o "$tmp/radio"
        "$tmp/radio"
    done
    cc -std=c11 -O2 -Wall -Wextra -Werror -Imain -I"$json" \
      -D_POSIX_C_SOURCE=200809L tests/screen.c main/screen.c main/astro.c "$json/cJSON.c" -lm -o "$tmp/screen"
    "$tmp/screen"
    cc -std=c11 -O2 -Wall -Wextra -Werror -Imain -Icomponents/timing/include -I"$json" \
      tests/block.c main/block.c components/timing/*.c "$json/cJSON.c" -lm -o "$tmp/block"
    "$tmp/block"
fi
