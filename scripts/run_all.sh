#!/usr/bin/env bash
# Builds, tests, and runs every benchmark on one ITCH 5.0 file.
#
# Usage:  ./scripts/run_all.sh path/to/file.itch
#
# Options (environment variables):
#   PPS=50000         multicast pacing in packets/sec. Lower it if the no-loss run shows
#                     kernel drops; raise it to find your machine's limit.
#   SKIP_NAIVE=1      skip the optimization climb (the naive version takes minutes on a full day)
#   SKIP_MULTICAST=1  skip everything that goes over the network
#   SKIP_PIPELINE=1   skip the queue and pipeline latency runs (about 30 minutes on a full day)
set -euo pipefail

FILE=${1:?usage: run_all.sh FILE.itch}
BUILD=${BUILD:-build}
PPS=${PPS:-50000}

echo "== machine"
grep -m1 "model name" /proc/cpuinfo | sed 's/.*: /cpu      /' || true
echo "cores    $(nproc)"
echo "memory   $(awk '/MemTotal/ {printf "%.1f GB", $2/1048576}' /proc/meminfo)"
echo "kernel   $(uname -r)"
echo "compiler $(${CXX:-c++} --version | head -1)"

echo; echo "== build and test"
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release > /dev/null
cmake --build "$BUILD" -j > /dev/null
"$BUILD"/mde_tests --gtest_brief=1 | tail -1

# Read the whole file once, so every timing below starts with it in memory.
cat "$FILE" > /dev/null

echo; echo "== parsing: mmap"
"$BUILD"/itch_stats "$FILE" --mode mmap --runs 5
echo; echo "== parsing: buffered ifstream, for comparison"
"$BUILD"/itch_stats "$FILE" --mode stream --runs 3 | head -6

echo; echo "== order book replay"
"$BUILD"/itch_replay "$FILE" --check --runs 3

if [ "${SKIP_NAIVE:-0}" != "1" ]; then
    echo; echo "== optimization climb: the naive version, then each step to the engine"
    "$BUILD"/naive_replay "$FILE"
fi

if [ "${SKIP_MULTICAST:-0}" != "1" ]; then
    multicast() {  # starts the receiver, replays the file, prints both summaries
        local out
        out=$(mktemp)
        "$BUILD"/mold_recv --idle-ms 5000 --rcvbuf 67108864 > "$out" 2> /dev/null &
        local recv_pid=$!
        sleep 0.5
        "$BUILD"/mold_pub "$FILE" --pps "$PPS" "$@"
        wait "$recv_pid"
        cat "$out"
        rm -f "$out"
    }
    echo; echo "== multicast replay, no loss (the fingerprint should match the replay above)"
    multicast --loss 0
    echo; echo "== multicast replay, 1% of packets dropped on purpose"
    multicast --loss 0.01 --seed 7
fi

if [ "${SKIP_PIPELINE:-0}" != "1" ]; then
    echo; echo "== queues on their own: mutex vs SPSC ring (unpadded, padded)"
    "$BUILD"/queue_bench 2> /dev/null
    echo; echo "== pipeline latency in one process (feed thread -> queue -> book thread)"
    "$BUILD"/pipe_bench "$FILE" --pps "$PPS"
    echo; echo "== the same, SPSC run first, so whichever mode goes first can't get an edge"
    "$BUILD"/pipe_bench "$FILE" --pps "$PPS" --modes spsc-pinned,mutex-pinned
    if [ "${SKIP_MULTICAST:-0}" != "1" ]; then
        echo; echo "== pipeline latency over multicast (kernel receive timestamp -> book updated)"
        BUILD="$BUILD" PPS="$PPS" ./scripts/multicast_latency.sh "$FILE"
    fi
fi
