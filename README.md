<h1 align="center">📈 Market Data Engine</h1>

<p align="center"><b>Low-latency Nasdaq ITCH 5.0 order book engine and multicast feed pipeline in C++20.</b></p>

<p align="center">
  <img src="https://img.shields.io/badge/c%2B%2B-20-00599C?logo=cplusplus&logoColor=white" alt="C++20">
  <img src="https://img.shields.io/badge/build-cmake-064F8C?logo=cmake&logoColor=white" alt="CMake">
  <img src="https://img.shields.io/badge/platform-linux-FCC624?logo=linux&logoColor=black" alt="Linux">
  <img src="https://img.shields.io/badge/data-nasdaq%20itch%205.0-0996C7" alt="Nasdaq ITCH 5.0">
  <img src="https://img.shields.io/badge/tests-googletest-2EA44F" alt="GoogleTest">
  <img src="https://img.shields.io/badge/license-MIT-007EC6" alt="MIT license">
</p>

## Why I built this

I wanted to get better at modern C++ and to understand how financial markets work underneath. Exchanges publish every order as a stream of small binary messages, and trading systems race to turn that stream into order books. Building that path myself, on a full day of real Nasdaq data, let me learn both sides: the C++ side (memory layout, cache misses, lock-free threads) and the market side (how orders, trades and books fit together).

## Results

A full trading day: Nasdaq's public sample file for October 30, 2019 (9 GB, 294M messages, 8,886 stocks), on an Intel i7-11800H laptop (Ubuntu 24.04 on WSL2, GCC 13.3, release build).

| | Result |
| --- | --- |
| Parsing | 113.5M messages/sec (3.49 GB/s) with zero-copy `mmap` |
| Order book replay | 96.8 ns per message (10.3M messages/sec) |
| vs. a naive version | 7.5x faster (726 to 96 ns per message) |
| Packet-to-book latency, p99 | 24.4 µs with a lock-free ring buffer vs 84.0 µs with a mutex queue (3.4x) |
| Multicast replay | the full day at 50,000 packets/sec, 0 drops, 0 gaps |
| Gap detection | 1% of packets dropped on purpose: 2,927,343 messages lost, all detected |

Every replay and pipeline mode built identical books (same fingerprint, 0 errors).

## Features

- **Zero-copy parser** for ITCH 5.0 over `mmap`, decoding fields in big-endian order without struct casts
- **Full-depth order books** for every stock, built from adds, executions, cancels, deletes and replaces
- **Fast book engine:** an open-addressing hash table for orders and a price ladder for price levels
- **Correctness checks:** an invariant checker, and a fingerprint that proves two replays built the same books
- **UDP multicast replay** in MoldUDP64 format, with pacing, simulated packet loss and gap detection
- **Lock-free pipeline:** an SPSC ring buffer between the network thread and the book thread, with optional CPU pinning
- **Latency tracking:** p50, p99 and p999, measured from the kernel's receive timestamp
- **Synthetic data generator** to try it without the 9 GB download

## How it works

```
File replay
  ITCH file --mmap--> parser --> order books (one per stock)

Network replay
  ITCH file --> mold_pub ==UDP multicast==> network thread: receive, check sequence numbers
                                                 |
                                            SPSC ring buffer
                                                 |
                                            book thread: parse, update books, record latency
```

Each stock's book has a bid side and an ask side, and each side tracks the total shares at every price. All live orders sit in one table keyed by order ID. An add puts the order in the table and adds its shares to its price. Executions, cancels, deletes and replaces find the order by ID and take shares off its price.

## The optimization climb

Each step changes one thing. All four ran on the same file, back to back, and built identical books.

| Step | Change | ns per message | Speedup |
| --- | --- | --- | --- |
| 1 | Naive: `ifstream` reads, a heap object per message, `std::map`, string keys | 726.0 | 1.00x |
| 2 | `mmap`, decoding on the stack, `std::unordered_map` for orders, books indexed by stock | 274.2 | 2.65x |
| 3 | Open-addressing hash table for orders | 193.1 | 3.76x |
| 4 | Price ladder for price levels | 96.1 | 7.55x |

**Step 2: stop copying and allocating.** The naive version copies the file through a buffer, creates a heap object for every message, and finds each stock's book by its name. Now the file is read in place through `mmap`, messages are decoded into small structs on the stack, and books sit in a vector indexed by the feed's numeric stock ID.

**Step 3: one flat table for orders.** `std::unordered_map` keeps every order in its own heap node, so each lookup jumps to a random spot in memory. Open addressing stores the orders directly in one array, so a lookup usually reads just one or two slots. Fibonacci hashing spreads the feed's sequential order IDs evenly, and deletes shift neighbors back instead of leaving tombstones, so lookups stay short all day.

**Step 4: an array for price levels.** With lookups fixed, the `std::map` price levels were the biggest cost left: a tree with one heap node per price, walked on every update. The price ladder keeps one slot per cent in a window around the best price, so finding a level is just arithmetic, and a small bitmap finds the next best price when the top one empties. Prices far from the market fall back to a `std::map`. This halved the time per message.

## The pipeline

The receiver splits the work across two threads: a network thread receives packets and checks sequence numbers, and a book thread applies them.

| Handoff | p50 | p99 |
| --- | --- | --- |
| Mutex + condition variable | 18.3 µs | 84.0 µs |
| Lock-free SPSC ring buffer | 5.2 µs | 24.4 µs |

Both pinned to their own cores, in one process, over 6.75M packets at 50,000 packets/sec. Over real UDP multicast (also pinned), p99 went from 139.3 to 99.8 µs.

- **No sleeping.** A mutex queue lets the idle book thread sleep, and every wake-up costs a system call and a trip through the scheduler. The SPSC book thread spins instead, so it sees each packet right away, at the cost of one busy core.
- **No locks.** With one producer and one consumer, each side only writes its own index: the producer publishes a packet with a release store, and the consumer reads it with an acquire load.
- **No false sharing.** The two indices sit on separate cache lines, and each side keeps a copy of the other's index, so the threads rarely touch the same cache line. Padding alone raised queue throughput 1.74x.
- **One handoff per packet,** about 43 messages, not one per message.

## How it was measured

- Real data, release build (`-O3`), with the file already in memory before timing starts.
- Throughput numbers are medians of 3 to 5 runs. Latency numbers are percentiles over 6.75M packets, after 10,000 warm-up packets.
- Latency starts when the packet arrived (the kernel's receive timestamp) or was scheduled to arrive, never when the code first saw it, so a slow book thread can't hide its delay.
- The pipeline comparison ran in both orders. Running SPSC first gave 23.7 vs 89.1 µs (3.8x); the lower 3.4x is the one reported.
- A run only counts if it built the same books as every other run (same fingerprint, 0 errors).

## Getting started

Linux only (it uses `mmap` and multicast sockets). On Windows, use WSL2. You need CMake 3.20+ and a C++20 compiler (tested with GCC 13). GoogleTest is downloaded automatically if it isn't installed.

```
sudo apt install -y build-essential cmake libgtest-dev    # Ubuntu or WSL2

git clone https://github.com/baohuy1303/market-data-engine.git
cd market-data-engine
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/mde_tests
```

**Try it on synthetic data** (no download):

```
./build/itch_gen --out sample.itch --messages 10000000
./build/itch_replay sample.itch --check
```

**Use a real trading day.** Nasdaq publishes full-day sample files at https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/:

```
mkdir -p ~/data
wget -P ~/data "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/10302019.NASDAQ_ITCH50.gz"
gunzip ~/data/10302019.NASDAQ_ITCH50.gz

./build/itch_replay ~/data/10302019.NASDAQ_ITCH50 --check              # replay and verify every book
./build/itch_replay ~/data/10302019.NASDAQ_ITCH50 --symbol AAPL --at 10:30  # Apple's book at 10:30 am
```

**Replay over multicast.** Start the receiver, then the publisher (here dropping 1% of packets on purpose):

```
./build/mold_recv &
./build/mold_pub ~/data/10302019.NASDAQ_ITCH50 --pps 50000 --loss 0.01
```

## Benchmarks

One script builds, tests and runs every benchmark above (about 45 minutes on a full day):

```
./scripts/run_all.sh ~/data/10302019.NASDAQ_ITCH50
```

| Tool | Measures |
| --- | --- |
| `itch_stats` | parsing speed |
| `itch_replay` | order book replay speed and memory |
| `naive_replay` | the optimization climb, step by step |
| `queue_bench` | mutex queue vs SPSC ring on their own, with no books |
| `pipe_bench` | pipeline latency in one process |
| `mold_pub`, `mold_recv` | multicast replay, gap detection and latency |
| `itch_gen` | writes synthetic ITCH files |

## Project layout

```
include/mde/    parser, order books, multicast, queues and pipeline (header files)
src/            order book implementation
tools/          the programs above
tests/          GoogleTest suites
scripts/        run_all.sh and multicast_latency.sh
```

## Troubleshooting

- **The receiver gets 0 packets:** route multicast through loopback, then pass `--iface 127.0.0.1` to both `mold_recv` and `mold_pub`: `sudo ip link set lo multicast on && sudo ip route add 239.192.0.0/16 dev lo`
- **Slow on WSL2:** keep the code and data inside Linux (`~`), not under `/mnt/c`.
- **ThreadSanitizer build crashes on start:** run `sudo sysctl -w vm.mmap_rnd_bits=28` (it resets on reboot).

## License

MIT. See [LICENSE](LICENSE).
