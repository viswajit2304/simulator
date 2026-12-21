#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "qmm/core/cache.hpp"
#include "qmm/core/timing.hpp"

using Counter = std::atomic<std::uint64_t>;
constexpr std::uint64_t kIterations = 2'000'000;
constexpr std::size_t kTrials = 5;

// Same work in both cases: each worker increments its OWN atomic counter.
// Only the placement changes. We never modify the production SPSC layout.
struct alignas(qmm::core::kCacheLineSize) Packed {
    Counter first{0};
    Counter second{0};
};
struct Padded {
    qmm::core::CachePadded<Counter> first{};
    qmm::core::CachePadded<Counter> second{};
};
static_assert(Counter::is_always_lock_free);
static_assert(offsetof(Packed, second) + sizeof(Counter) <= qmm::core::kCacheLineSize);
static_assert(offsetof(Padded, second) >= qmm::core::kCacheLineSize);

double measure(Counter& first, Counter& second) {
    qmm::core::CachePadded<std::atomic<unsigned>> ready{};
    qmm::core::CachePadded<std::atomic<bool>> start{};
    auto worker = [&](Counter& counter) {
        ready.value.fetch_add(1, std::memory_order_release);
        while (!start.value.load(std::memory_order_acquire)) qmm::core::cpu_relax();
        for (std::uint64_t i = 0; i < kIterations; ++i)
            counter.fetch_add(1, std::memory_order_relaxed);
    };
    std::thread a(worker, std::ref(first));
    std::thread b(worker, std::ref(second));
    while (ready.value.load(std::memory_order_acquire) != 2) qmm::core::cpu_relax();
    const auto begin = qmm::core::now_ns();
    start.value.store(true, std::memory_order_release);
    a.join();
    b.join();
    const auto end = qmm::core::now_ns();
    if (first.load() != kIterations || second.load() != kIterations) std::abort();
    return static_cast<double>(end - begin) / 1e6;
}

int main() {
    std::array<double, kTrials> packed_times{}, padded_times{};
    std::printf("False sharing: two independent counters, %llu increments per thread\n"
                "platform=%s padding=%zu bytes trials=%zu pinning=off\n",
                static_cast<unsigned long long>(kIterations), qmm::core::platform_name(),
                qmm::core::kCacheLineSize, kTrials);
    for (std::size_t trial = 0; trial < kTrials; ++trial) {
        Packed packed;
        Padded padded;
        // Alternate order to reduce systematic first/second-run bias.
        if (trial % 2 == 0) {
            packed_times[trial] = measure(packed.first, packed.second);
            padded_times[trial] = measure(padded.first.value, padded.second.value);
        } else {
            padded_times[trial] = measure(padded.first.value, padded.second.value);
            packed_times[trial] = measure(packed.first, packed.second);
        }
        std::printf("trial=%zu packed=%.3f ms padded=%.3f ms\n",
                    trial + 1, packed_times[trial], padded_times[trial]);
    }
    std::sort(packed_times.begin(), packed_times.end());
    std::sort(padded_times.begin(), padded_times.end());
    const auto packed_median = packed_times[kTrials / 2];
    const auto padded_median = padded_times[kTrials / 2];
    std::printf("median: packed=%.3f ms padded=%.3f ms ratio(packed/padded)=%.2fx\n",
                packed_median, padded_median, packed_median / padded_median);
    std::puts("A ratio above 1 means padding was faster in this experiment.\n"
              "CPU placement is uncontrolled; results vary and are not an SPSC pipeline speedup.\n"
              "The configured padding assumes 64-byte lines on x86, 128-byte separation on ARM64.");
}
