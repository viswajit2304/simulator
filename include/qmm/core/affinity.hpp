#pragma once
// Platform services. Linux respects the calling thread's allowed CPU set,
// including container/taskset restrictions. macOS reports core counts but
// cannot bind a thread to a specific logical CPU through a public API.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include "qmm/core/cpu.hpp"

#if defined(_WIN32)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#elif defined(__linux__)
  #include <cerrno>
  #include <filesystem>
  #include <linux/mempolicy.h>
  #include <pthread.h>
  #include <sched.h>
  #include <sys/mman.h>
  #include <sys/resource.h>
  #include <sys/syscall.h>
  #include <unistd.h>
#elif defined(__APPLE__)
  #include <sys/mman.h>
  #include <sys/sysctl.h>
#endif

namespace qmm::core {
inline constexpr bool affinity_supported() noexcept {
#if defined(_WIN32) || defined(__linux__)
    return true;
#else
    return false;
#endif
}

#if defined(__linux__)
namespace detail {
struct CpuSet {
    std::size_t bytes;
    cpu_set_t* set;
    explicit CpuSet(unsigned count) : bytes(CPU_ALLOC_SIZE(count)), set(CPU_ALLOC(count)) {
        if (set) CPU_ZERO_S(bytes, set);
    }
    ~CpuSet() { if (set) CPU_FREE(set); }
    CpuSet(const CpuSet&) = delete;
    CpuSet& operator=(const CpuSet&) = delete;
};
inline bool set_cpus(const std::vector<unsigned>& cpus) {
    if (cpus.empty()) return false;
    CpuSet mask(*std::max_element(cpus.begin(), cpus.end()) + 1);
    if (!mask.set) return false;
    for (unsigned cpu : cpus) CPU_SET_S(cpu, mask.bytes, mask.set);
    return pthread_setaffinity_np(pthread_self(), mask.bytes, mask.set) == 0;
}
}
#endif

inline std::vector<unsigned> allowed_cpus() {
    std::vector<unsigned> cpus;
#if defined(__linux__)
    // Grow dynamically: CPU IDs can be sparse and exceed CPU_SETSIZE.
    for (unsigned count = 128; count <= (1u << 20); count *= 2) {
        detail::CpuSet mask(count);
        if (!mask.set) return {};
        const int error = pthread_getaffinity_np(pthread_self(), mask.bytes, mask.set);
        if (error == EINVAL) continue;
        if (error != 0) return {};
        for (unsigned cpu = 0; cpu < count; ++cpu)
            if (CPU_ISSET_S(cpu, mask.bytes, mask.set)) cpus.push_back(cpu);
        break;
    }
#elif defined(_WIN32)
    GROUP_AFFINITY affinity{};
    if (GetThreadGroupAffinity(GetCurrentThread(), &affinity))
        for (unsigned cpu = 0; cpu < sizeof(KAFFINITY) * 8; ++cpu)
            if (affinity.Mask & (KAFFINITY{1} << cpu)) cpus.push_back(cpu);
#endif
    return cpus;
}

inline unsigned hardware_threads() {
#if defined(__APPLE__)
    unsigned count = 0;
    std::size_t size = sizeof(count);
    if (sysctlbyname("hw.logicalcpu", &count, &size, nullptr, 0) == 0 && count) return count;
#else
    const auto cpus = allowed_cpus();
    if (!cpus.empty()) return static_cast<unsigned>(cpus.size());
#endif
    return std::max(1u, std::thread::hardware_concurrency());
}

inline bool pin_current_thread_to_cpu(unsigned cpu) {
#if defined(_WIN32)
    if (cpu >= sizeof(DWORD_PTR) * 8) return false;
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu) != 0;
#elif defined(__linux__)
    if (cpu >= (1u << 20)) return false;
    return detail::set_cpus({cpu});
#else
    (void)cpu;
    return false;
#endif
}

// Optional best effort. No root/realtime scheduling is required to run.
inline bool boost_current_thread_priority() {
#if defined(_WIN32)
    return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) != 0;
#elif defined(__linux__)
    // Adjust only this Linux thread; failure (usually EPERM) leaves normal
    // scheduling in place. Do not put busy-spinning stages into SCHED_FIFO.
    return setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), -5) == 0;
#else
    return false;
#endif
}

// Restore affinity after a benchmark, so its next "unpinned" experiment and
// newly created threads do not inherit the previous experiment's CPU binding.
class ScopedAffinity {
public:
    explicit ScopedAffinity(unsigned cpu, bool enabled = true) {
        if (!enabled || !affinity_supported()) return;
#if defined(_WIN32)
        if (!GetThreadGroupAffinity(GetCurrentThread(), &previous_)) return;
#elif defined(__linux__)
        previous_ = allowed_cpus();
        if (previous_.empty()) return;
#endif
        pinned_ = pin_current_thread_to_cpu(cpu);
    }
    ~ScopedAffinity() {
        if (!pinned_) return;
#if defined(_WIN32)
        SetThreadGroupAffinity(GetCurrentThread(), &previous_, nullptr);
#elif defined(__linux__)
        detail::set_cpus(previous_);
#endif
    }
    ScopedAffinity(const ScopedAffinity&) = delete;
    ScopedAffinity& operator=(const ScopedAffinity&) = delete;
    bool pinned() const noexcept { return pinned_; }
private:
    bool pinned_ = false;
#if defined(_WIN32)
    GROUP_AFFINITY previous_{};
#elif defined(__linux__)
    std::vector<unsigned> previous_;
#endif
};

struct PhysicalCore { std::vector<unsigned> logical_cpus; };
struct Topology {
    std::vector<PhysicalCore> cores;
    unsigned logical_count = 0;
    unsigned numa_nodes = 1;
    bool mapping_known = true;
    bool smt_enabled() const {
        if (mapping_known && logical_count > cores.size() && !cores.empty()) return true;
        for (const auto& c : cores) if (c.logical_cpus.size() > 1) return true;
        return false;
    }
};

inline Topology discover_topology() {
    Topology topo;
    topo.logical_count = hardware_threads();
#if defined(_WIN32)
    const auto allowed = allowed_cpus();
    GROUP_AFFINITY current{};
    GetThreadGroupAffinity(GetCurrentThread(), &current);
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    std::vector<std::uint8_t> buffer(len);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &len)) {
        topo.mapping_known = false;
        return topo;
    }
    for (auto* ptr = buffer.data(); ptr < buffer.data() + len;) {
        auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(ptr);
        PhysicalCore core;
        for (unsigned g = 0; g < info->Processor.GroupCount; ++g) {
            const auto& group = info->Processor.GroupMask[g];
            if (group.Group != current.Group) continue;
            for (unsigned cpu : allowed)
                if (group.Mask & (KAFFINITY{1} << cpu)) core.logical_cpus.push_back(cpu);
        }
        if (!core.logical_cpus.empty()) topo.cores.push_back(std::move(core));
        ptr += info->Size;
    }
    ULONG highest = 0;
    if (GetNumaHighestNodeNumber(&highest)) topo.numa_nodes = highest + 1;
#elif defined(__linux__)
    std::map<std::string, PhysicalCore> groups;
    for (unsigned cpu : allowed_cpus()) {
        const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/topology/";
        std::string siblings;
        std::ifstream modern(base + "core_cpus_list");
        std::getline(modern, siblings);
        if (siblings.empty()) {
            std::ifstream legacy(base + "thread_siblings_list");
            std::getline(legacy, siblings);
        }
        if (siblings.empty()) {
            topo.mapping_known = false;
            siblings = "unknown-" + std::to_string(cpu);
        }
        groups[siblings].logical_cpus.push_back(cpu);
    }
    for (auto& entry : groups) topo.cores.push_back(std::move(entry.second));
    std::sort(topo.cores.begin(), topo.cores.end(), [](const auto& a, const auto& b) {
        return a.logical_cpus.front() < b.logical_cpus.front();
    });
    unsigned nodes = 0;
    std::error_code error;
    std::filesystem::directory_iterator it("/sys/devices/system/node", error), end;
    while (!error && it != end) {
        const auto name = it->path().filename().string();
        if (name.size() > 4 && name.substr(0, 4) == "node" &&
            name.find_first_not_of("0123456789", 4) == std::string::npos) ++nodes;
        it.increment(error);
    }
    topo.numa_nodes = std::max(1u, nodes);
#elif defined(__APPLE__)
    unsigned count = 0;
    std::size_t size = sizeof(count);
    if (sysctlbyname("hw.physicalcpu", &count, &size, nullptr, 0) == 0 && count)
        topo.cores.resize(count); // counts only: do not invent logical CPU mappings
    else
        topo.mapping_known = false;
#else
    topo.mapping_known = false;
#endif
    return topo;
}

// Optional NUMA allocation helper; the pipeline uses ordinary heap allocation.
// Linux returns nullptr if mbind is unavailable/denied, rather than silently
// claiming that an allocation was bound. macOS supports only its default node.
inline void* numa_alloc_onnode(std::size_t bytes, unsigned node) {
    if (!bytes) return nullptr;
#if defined(_WIN32)
    return VirtualAllocExNuma(GetCurrentProcess(), nullptr, bytes,
                             MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, node);
#elif defined(__linux__) || defined(__APPLE__)
  #if defined(__APPLE__)
    if (node != 0) return nullptr;
  #else
    if (node >= (1u << 20)) return nullptr;
  #endif
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return nullptr;
  #if defined(__linux__)
    constexpr unsigned bits = sizeof(unsigned long) * 8;
    std::vector<unsigned long> mask(node / bits + 1, 0);
    mask[node / bits] |= 1UL << (node % bits);
    if (syscall(SYS_mbind, p, bytes, MPOL_BIND, mask.data(), node + 1UL, 0) != 0) {
        munmap(p, bytes);
        return nullptr;
    }
  #endif
    return p;
#else
    return node == 0 ? std::malloc(bytes) : nullptr;
#endif
}
inline void numa_free(void* p, std::size_t bytes) {
    if (!p) return;
#if defined(_WIN32)
    (void)bytes;
    VirtualFree(p, 0, MEM_RELEASE);
#elif defined(__linux__) || defined(__APPLE__)
    munmap(p, bytes);
#else
    (void)bytes;
    std::free(p);
#endif
}
}
