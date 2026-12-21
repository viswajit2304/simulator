// Feed -> SPSC ring -> Engine. Each stage has an explicit entry function,
// following the structure of the larger simulator.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <string_view>
#include <thread>
#include <vector>

#include "qmm/book/order_book.hpp"
#include "qmm/core/spsc_ring.hpp"
#include "qmm/core/timing.hpp"
#include "qmm/md/feed_replay.hpp"

struct FeedMsg {
    qmm::md::OrderMsg order;
    std::uint64_t start_ns = 0;
};
using FeedRing = qmm::core::SpscRing<FeedMsg, 65536>;
static_assert(std::atomic<std::size_t>::is_always_lock_free);

struct Shared {
    qmm::core::CachePadded<std::atomic<bool>> engine_ready{};
    qmm::core::CachePadded<std::atomic<bool>> feed_done{};
};
struct EngineResult {
    std::size_t processed = 0, limits = 0, cancels = 0;
    std::size_t cancels_removed = 0, cancel_noops = 0, trades = 0;
    qmm::md::Qty traded_qty = 0;
    qmm::md::BookTop final_top;
    std::size_t resting_orders = 0;
    std::vector<std::uint64_t> latency_ns;
    double seconds = 0;
};

// Stage 1: FEED. The feed object is owned by this worker. The template also
// lets correctness tests supply a short recorded tape instead of random orders.
template <typename Feed>
static void run_feed(Feed feed, FeedRing& out, Shared& sh,
                     std::uint64_t rate, bool measure_latency) {
    while (!sh.engine_ready.value.load(std::memory_order_acquire))
        qmm::core::cpu_relax();
    auto next_due = qmm::core::now_ns();
    const auto interval = rate ? 1'000'000'000ULL / rate : 0;
    qmm::md::OrderMsg order;
    while (feed.next(order)) {
        if (rate) {
            const auto now = qmm::core::now_ns();
            if (next_due < now) next_due = now; // avoid catch-up bursts
            while (qmm::core::now_ns() < next_due) qmm::core::cpu_relax();
            next_due += interval;
        }
        FeedMsg message{order, measure_latency ? qmm::core::now_ns() : 0};
        while (!out.try_push(message)) qmm::core::cpu_relax();
    }
    sh.feed_done.value.store(true, std::memory_order_release);
}

// Stage 2: ENGINE. Only this worker accesses the order book and result counters.
static void run_engine(FeedRing& in, Shared& sh, EngineResult& result,
                       bool measure_latency) {
    qmm::book::OrderBook book;
    auto on_trade = [&](const qmm::md::Trade& trade) {
        ++result.trades;
        result.traded_qty += trade.qty;
    };
    sh.engine_ready.value.store(true, std::memory_order_release);
    for (;;) {
        FeedMsg message;
        while (in.try_pop(message)) {
            bool removed = false;
            if (message.order.type == qmm::md::MsgType::Cancel)
                removed = book.cancel(message.order.id);
            else
                book.add_limit(message.order, on_trade);
            if (measure_latency)
                result.latency_ns.push_back(qmm::core::now_ns() - message.start_ns);
            ++result.processed;
            if (message.order.type == qmm::md::MsgType::Cancel) {
                ++result.cancels;
                if (removed) ++result.cancels_removed;
                else ++result.cancel_noops;
            } else ++result.limits;
        }
        // Observe completion BEFORE checking emptiness: the last published
        // message must be drained even if feed_done changed during try_pop().
        if (sh.feed_done.value.load(std::memory_order_acquire) && in.size_approx() == 0)
            break;
        qmm::core::cpu_relax();
    }
    result.final_top = book.top();
    result.resting_orders = book.resting_orders();
}

#ifndef FEED_ENGINE_NO_MAIN
static bool parse_number(std::string_view text, std::uint64_t& value) {
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

int main(int argc, char** argv) {
    std::uint64_t events = 200000, rate = 100000, seed = 42;
    bool measure_latency = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--latency") { measure_latency = true; continue; }
        if (arg == "--help") {
            std::puts("Usage: feed_engine [--events N] [--rate EVENTS_PER_SECOND] [--seed N] [--latency]\n"
                      "Defaults: 200000 events, rate 100000, seed 42. --rate 0 disables pacing.\nLatency recording is opt-in with --latency.");
            return 0;
        }
        std::uint64_t value = 0;
        if ((arg != "--events" && arg != "--rate" && arg != "--seed") ||
            i + 1 == argc || !parse_number(argv[++i], value)) {
            std::fputs("Invalid argument. Use --help.\n", stderr);
            return 1;
        }
        if (arg == "--events") events = value;
        else if (arg == "--rate") rate = value;
        else seed = value;
    }
    if (events > std::numeric_limits<std::size_t>::max() || rate > 1'000'000'000ULL) {
        std::fputs("Event count is too large or rate exceeds 1 billion events/second.\n", stderr);
        return 1;
    }

    qmm::md::SyntheticFeed::Config config;
    config.seed = seed;
    config.num_events = static_cast<std::size_t>(events);
    qmm::md::SyntheticFeed feed(config);
    // One shared SPSC ring; each worker owns its stage's mutable state.
    auto feed_ring = std::make_unique<FeedRing>();
    Shared sh;
    EngineResult result;
    if (measure_latency) result.latency_ns.reserve(config.num_events);
    const auto start = qmm::core::now_ns();

    std::thread t_feed(run_feed<qmm::md::SyntheticFeed>, std::move(feed),
                       std::ref(*feed_ring), std::ref(sh), rate, measure_latency);
    std::thread t_engine(run_engine, std::ref(*feed_ring), std::ref(sh),
                         std::ref(result), measure_latency);
    t_feed.join();
    t_engine.join();
    result.seconds = static_cast<double>(qmm::core::now_ns() - start) / 1e9;

    std::printf("Feed -> SPSC ring -> Engine / order book\n"
                "platform=%s clock=monotonic_ns pinning=off cache_padding=%zu bytes\n"
                "events=%zu seed=%llu offered_rate=%llu (0 means unpaced)\n",
                qmm::core::platform_name(), qmm::core::kCacheLineSize, config.num_events,
                static_cast<unsigned long long>(seed), static_cast<unsigned long long>(rate));
    std::printf("processed=%zu limits=%zu cancels=%zu removed=%zu cancel_noops=%zu\n"
                "trades=%zu traded_quantity=%lld resting_orders=%zu\n"
                "elapsed=%.6f s throughput=%.3f million events/s\n",
                result.processed, result.limits, result.cancels, result.cancels_removed,
                result.cancel_noops, result.trades, static_cast<long long>(result.traded_qty),
                result.resting_orders, result.seconds,
                result.seconds > 0 ? result.processed / result.seconds / 1e6 : 0);

    if (measure_latency) {
        auto& samples = result.latency_ns;
        std::puts("Latency: before enqueue -> AFTER order-book processing (all messages)");
        if (samples.empty()) {
            std::puts("No latency samples.");
        } else {
            std::sort(samples.begin(), samples.end()); // outside the measured pipeline
            auto percentile = [&](double p) {
                const auto rank = static_cast<std::size_t>(std::ceil(p * samples.size()));
                return static_cast<unsigned long long>(samples[rank - 1]);
            };
            const long double sum = std::accumulate(samples.begin(), samples.end(), 0.0L);
            std::printf("samples=%zu p50=%llu ns p99=%llu ns p99.9=%llu ns max=%llu ns mean=%.1Lf ns\n",
                        samples.size(), percentile(0.5), percentile(0.99), percentile(0.999),
                        static_cast<unsigned long long>(samples.back()), sum / samples.size());
        }
    }
    const auto& top = result.final_top;
    std::printf("Final book: bid=%lld x %lld, ask=%lld x %lld (quantity 0 means absent)\n",
                static_cast<long long>(top.bid_price), static_cast<long long>(top.bid_qty),
                static_cast<long long>(top.ask_price), static_cast<long long>(top.ask_qty));
}

#endif
