#pragma once
// x86 with invariant TSC + RDTSCP uses a calibrated hardware counter.
// ARM (including Apple Silicon), and x86 without those capabilities, use
// monotonic nanoseconds. Every pipeline stage uses the same clock backend.
#include <atomic>
#include <chrono>
#include <cstdint>
#include "qmm/core/cpu.hpp"

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#endif
#if QMM_X86 && !defined(_MSC_VER)
  #include <cpuid.h>
#endif

namespace qmm::core {
inline std::uint64_t now_ns() noexcept {
#if defined(_WIN32)
    static const auto frequency = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(static_cast<long double>(counter.QuadPart) * 1e9L / frequency);
#else
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

inline bool uses_hardware_tsc() noexcept {
#if QMM_X86
    static const bool available = [] {
        unsigned max_leaf, features, invariant;
  #if defined(_MSC_VER)
        int regs[4];
        __cpuid(regs, static_cast<int>(0x80000000u));
        max_leaf = static_cast<unsigned>(regs[0]);
        if (max_leaf < 0x80000007u) return false;
        __cpuid(regs, static_cast<int>(0x80000001u)); features = static_cast<unsigned>(regs[3]);
        __cpuid(regs, static_cast<int>(0x80000007u)); invariant = static_cast<unsigned>(regs[3]);
  #else
        max_leaf = __get_cpuid_max(0x80000000u, nullptr);
        if (max_leaf < 0x80000007u) return false;
        unsigned a, b, c;
        __cpuid(0x80000001u, a, b, c, features);
        __cpuid(0x80000007u, a, b, c, invariant);
  #endif
        return (features & (1u << 27)) != 0 && (invariant & (1u << 8)) != 0;
    }();
    return available;
#else
    return false;
#endif
}

inline const char* clock_backend() noexcept {
    return uses_hardware_tsc() ? "x86_tsc" : "monotonic_ns";
}

// API names retained for existing callers; fallback ticks are already ns.
inline std::uint64_t rdtsc() noexcept {
#if QMM_X86
    if (uses_hardware_tsc()) return __rdtsc();
#endif
    return now_ns();
}
inline std::uint64_t rdtscp() noexcept {
#if QMM_X86
    if (uses_hardware_tsc()) {
        unsigned aux;
        return __rdtscp(&aux);
    }
#endif
    return now_ns();
}

// Ordered boundaries around engine-local book work, not an external exchange
// acknowledgment or a guarantee that every store has reached another core.
inline std::uint64_t reaction_timestamp() noexcept {
#if QMM_X86
    if (uses_hardware_tsc()) {
        _mm_lfence();
        const auto stamp = rdtscp();
        _mm_lfence();
        return stamp;
    }
#endif
    std::atomic_signal_fence(std::memory_order_seq_cst);
    const auto stamp = now_ns();
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return stamp;
}

// Historical name retained; scales hardware ticks or monotonic ns to ns.
class TscClock {
public:
    static TscClock calibrate() {
        TscClock clock;
        if (!uses_hardware_tsc()) return clock;
        const auto wall_start = now_ns();
        const auto counter_start = reaction_timestamp();
        while (now_ns() - wall_start < 10'000'000ULL) cpu_relax();
        const auto counter_end = reaction_timestamp();
        const auto wall_end = now_ns();
        clock.cycles_per_ns_ = static_cast<double>(counter_end - counter_start) /
                               static_cast<double>(wall_end - wall_start);
        return clock;
    }
    double cycles_to_ns(std::uint64_t ticks) const noexcept {
        return static_cast<double>(ticks) / cycles_per_ns_;
    }
    double cycles_per_ns() const noexcept { return cycles_per_ns_; }
private:
    double cycles_per_ns_ = 1.0;
};
}
