#!/usr/bin/env bash
# Pipeline latency over multicast: replays FILE through mold_pub into mold_recv once per
# receiver mode, then prints one latency table. Each run replays the whole file: on a full
# day at 50K packets/sec that's a little over 2 minutes per mode.
#
# Usage:  ./scripts/multicast_latency.sh path/to/file.itch
#
# Options (environment variables):
#   PPS=50000     publisher pacing in packets/sec
#   PIN=2,4       CPUs for the pinned modes: network thread, book thread
#   PUB_CPU=6     CPU for the publisher, so its busy-wait stays off the receiver's cores
set -euo pipefail

FILE=${1:?usage: multicast_latency.sh FILE.itch}
BUILD=${BUILD:-build}
PPS=${PPS:-50000}
if [ "$(nproc)" -ge 8 ]; then
    PIN=${PIN:-2,4}
    PUB_CPU=${PUB_CPU:-6}
else
    PIN=${PIN:-0,1}
    PUB_CPU=${PUB_CPU:-}
fi
PUB=("$BUILD"/mold_pub)
if [ -n "$PUB_CPU" ] && command -v taskset > /dev/null; then
    PUB=(taskset -c "$PUB_CPU" "$BUILD"/mold_pub)
fi

# MODES="spsc single" runs just those, in that order.
if [ -n "${MODES:-}" ]; then
    read -r -a MODE_LIST <<< "$MODES"
    MODES_ARR=()
    for m in "${MODE_LIST[@]}"; do MODES_ARR+=("$m"); done
else
    MODES_ARR=("single" "mutex" "mutex --pin $PIN" "spsc" "spsc --pin $PIN")
fi
RESULTS=$(mktemp)
for mode in "${MODES_ARR[@]}"; do
    echo "== receiver pipeline: $mode"
    out=$(mktemp)
    # $mode is unquoted on purpose: "spsc --pin 2,4" becomes three arguments.
    # shellcheck disable=SC2086
    "$BUILD"/mold_recv --idle-ms 5000 --rcvbuf 67108864 --pipeline $mode > "$out" 2> /dev/null &
    recv_pid=$!
    sleep 0.5
    "${PUB[@]}" "$FILE" --pps "$PPS" | grep -E "^(messages|time)" || true
    wait "$recv_pid"
    grep -E "^(pipeline|gaps|kernel drops|latency|fingerprint)" "$out" || true
    grep "^RESULT recv" "$out" >> "$RESULTS" || true
    rm -f "$out"
    echo
done

echo "== latency per packet over multicast, from the kernel's receive timestamp to the book update"
awk '
BEGIN { printf "%-8s %-7s %9s %9s %9s %10s %6s %8s %9s  %s\n", "pipeline", "pinned", "p50 us", "p99 us", "p999 us", "max us", "gaps", "drops", "bad ts", "fingerprint" }
/^RESULT recv/ {
    delete v
    for (i = 3; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] }
    printf "%-8s %-7s %9.1f %9.1f %9.1f %10.1f %6s %8s %9s  %s\n", v["pipeline"], (v["pinned"] == 1 ? "yes" : "no"),
           v["p50_ns"] / 1000, v["p99_ns"] / 1000, v["p999_ns"] / 1000, v["max_ns"] / 1000, v["gaps"], v["kernel_drops"], v["bad_stamps"], v["fingerprint"]
}' "$RESULTS"
rm -f "$RESULTS"
