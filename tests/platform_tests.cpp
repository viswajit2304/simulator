#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <thread>
#include "qmm/core/affinity.hpp"
#include "qmm/core/cache.hpp"
#include "qmm/core/timing.hpp"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "platform check failed: %s, line %d\n", #x, __LINE__); std::abort(); } } while (false)

int main() {
    const auto clock = qmm::core::TscClock::calibrate();
    CHECK(std::isfinite(clock.cycles_per_ns()) && clock.cycles_per_ns() > 0);
    const auto begin = qmm::core::reaction_timestamp();
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    const auto end = qmm::core::reaction_timestamp();
    CHECK(end > begin);
    CHECK(clock.cycles_to_ns(end - begin) > 1'000'000);
    if (!qmm::core::uses_hardware_tsc()) CHECK(clock.cycles_per_ns() == 1.0);
    qmm::core::cpu_relax();
    CHECK(sizeof(qmm::core::CachePadded<int>) >= qmm::core::kCacheLineSize);

    const auto topology = qmm::core::discover_topology();
    CHECK(topology.logical_count > 0);
    CHECK(topology.numa_nodes > 0);
    CHECK(!qmm::core::pin_current_thread_to_cpu(std::numeric_limits<unsigned>::max()));
    const auto before = qmm::core::allowed_cpus();
    if (qmm::core::affinity_supported() && !before.empty()) {
        std::vector<unsigned> discovered;
        for (const auto& core : topology.cores)
            discovered.insert(discovered.end(), core.logical_cpus.begin(), core.logical_cpus.end());
        std::sort(discovered.begin(), discovered.end());
        CHECK(discovered == before);
        std::thread worker([&] {
            const auto inherited = qmm::core::allowed_cpus();
            {
                qmm::core::ScopedAffinity pinned(before.front());
                CHECK(pinned.pinned());
                const auto current = qmm::core::allowed_cpus();
                CHECK(current.size() == 1 && current.front() == before.front());
                // Discovery must respect an inherited single-CPU restriction.
                CHECK(qmm::core::discover_topology().logical_count == 1);
            }
            CHECK(qmm::core::allowed_cpus() == inherited);
        });
        worker.join();
        CHECK(qmm::core::allowed_cpus() == before);
    } else {
        CHECK(!qmm::core::ScopedAffinity(0).pinned());
    }
    // NUMA policy may be restricted by a container; allocation must either
    // return usable memory or report failure, with matching platform cleanup.
    if (void* memory = qmm::core::numa_alloc_onnode(4096, 0)) {
        static_cast<char*>(memory)[0] = 42;
        CHECK(static_cast<char*>(memory)[0] == 42);
        qmm::core::numa_free(memory, 4096);
    }
    std::printf("platform tests passed (%s, %s, affinity=%s)\n",
                qmm::core::platform_name(), qmm::core::clock_backend(),
                qmm::core::affinity_supported() ? "supported" : "unavailable");
}
