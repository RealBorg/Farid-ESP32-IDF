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
    cc -std=c11 -O2 -Wall -Wextra -Werror -Imain -I"$json" \
      -D_POSIX_C_SOURCE=200809L tests/screen.c main/screen.c main/astro.c "$json/cJSON.c" -lm -o "$tmp/screen"
    "$tmp/screen"
    cc -std=c11 -O2 -Wall -Wextra -Werror -Imain -Icomponents/timing/include -I"$json" \
      tests/block.c main/block.c components/timing/*.c "$json/cJSON.c" -lm -o "$tmp/block"
    "$tmp/block"
fi
