#!/usr/bin/env bash
# Load-tests the Worker running on an ESP32 with oha.
#
# Join the board's Wi-Fi network ("workerd-esp32" by default) before running.
# Keep concurrency at 4 or below: esp_http_server accepts at most 7 open
# connections and requests run one at a time on a single Worker task.
#
# Usage: ./bench-esp32.sh [duration]
#   HOST=http://192.168.4.1 ./bench-esp32.sh 30s
set -euo pipefail

HOST="${HOST:-http://192.168.4.1}"
DURATION="${1:-30s}"
OHA=(mise x oha@latest -- oha --no-tui)

echo "== Warm-up"
"${OHA[@]}" -n 20 -c 1 --output-format quiet "$HOST/"

echo "== 1) Baseline latency: 1 connection, keep-alive"
"${OHA[@]}" -z "$DURATION" -c 1 "$HOST/"

echo "== 2) Max throughput: 4 connections, keep-alive"
"${OHA[@]}" -z "$DURATION" -c 4 "$HOST/"

echo "== 3) New TCP connection per request"
"${OHA[@]}" -z "$DURATION" -c 1 --disable-keepalive "$HOST/"

echo "== 4) Fixed 20 req/s, latency-corrected"
"${OHA[@]}" -z "$DURATION" -c 2 -q 20 --latency-correction "$HOST/"

echo "== 5) JSON route"
"${OHA[@]}" -z "$DURATION" -c 1 "$HOST/info"

echo "== 6) POST with 256-byte body"
"${OHA[@]}" -z "$DURATION" -c 1 -m POST -T text/plain \
  -d "$(head -c 256 /dev/zero | tr '\0' x)" "$HOST/"
