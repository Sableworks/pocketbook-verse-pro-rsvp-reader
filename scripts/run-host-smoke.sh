#!/usr/bin/env sh
set -eu
cd "$(dirname "$0")/.."
cc -O2 -Wall -Wextra -o tests/host_smoke tests/host_smoke.c
./tests/host_smoke