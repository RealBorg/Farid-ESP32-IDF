#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d ./build-test.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Icomponents/timing/include \
  tests/test.c components/timing/*.c -lm -o "$tmp/test"
"$tmp/test"
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Imain tests/controls.c -lm -o "$tmp/controls"
"$tmp/controls"
