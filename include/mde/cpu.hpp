#pragma once

#include <pthread.h>
#include <sched.h>
#include <time.h>

#include <cstdint>
#include <string>
#include <thread>

namespace mde {

// One step of a busy-wait loop. On x86, `pause` saves power and helps a hyperthread
// sibling on the same core.
inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

// Pins the calling thread to one CPU so it keeps a warm cache and less jitter.
// cpu < 0 leaves it unpinned. Returns false if the CPU doesn't exist or isn't allowed.
inline bool pin_this_thread(int cpu) noexcept {
    if (cpu < 0) return true;
    if (cpu >= CPU_SETSIZE) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0;
}

// Two CPUs on different physical cores, for a producer and a consumer thread.
// Skips CPU 0 when possible (it often handles interrupts). 2 and 4 are on different
// cores under both common hyperthread numberings.
struct CpuPair {
    int first = -1;
    int second = -1;
};

inline CpuPair default_cpu_pair() noexcept {
    const unsigned n = std::thread::hardware_concurrency();
    if (n >= 6) return {2, 4};
    if (n >= 2) return {0, 1};
    return {-1, -1};
}

// "2,4" -> {2, 4}. Anything else -> {-1, -1}.
inline CpuPair parse_cpu_pair(const std::string& s) {
    const auto comma = s.find(',');
    if (comma == std::string::npos) return {};
    try {
        return {std::stoi(s.substr(0, comma)), std::stoi(s.substr(comma + 1))};
    } catch (...) {
        return {};
    }
}

// Clocks in nanoseconds (no system call, about 20 ns).
// Monotonic never jumps: use it within one process.
// Realtime matches the kernel's packet timestamps (SO_TIMESTAMPNS).
inline std::int64_t monotonic_ns() noexcept {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

inline std::int64_t realtime_ns() noexcept {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

}  // namespace mde
