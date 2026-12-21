// Exercise the actual stage functions, including origin propagation, filtering,
// delayed feedback and shutdown. All platforms exercise the production timing
// and affinity headers; no test-only platform replacements are used.
#define QMM_SIM_NO_MAIN
#include "../src/main.cpp"

#include <cstdlib>
#include <limits>

namespace {
int checks = 0;
void check(bool ok, const char* expr, int line) {
    ++checks;
    if (!ok) {
        std::fprintf(stderr, "pipeline test failed at %d: %s\n", line, expr);
        std::abort(); // fail promptly even if a stage is waiting on another one
    }
}
#define CHECK(expr) check((expr), #expr, __LINE__)

template <typename Predicate>
void await(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) CHECK(false && "stage timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

md::OrderMsg limit(md::OrderId id, md::Side side, md::Price price, bool ours = true) {
    return {id, md::MsgType::Limit, side, price, 50, 0, ours};
}
md::OrderMsg cancel(md::OrderId id) {
    md::OrderMsg m;
    m.id = id;
    m.type = md::MsgType::Cancel;
    m.is_ours = true;
    return m;
}

struct Pipeline {
    std::unique_ptr<FeedRing> feed = std::make_unique<FeedRing>();
    std::unique_ptr<OrderRing> orders = std::make_unique<OrderRing>();
    std::unique_ptr<OrderRing> risk = std::make_unique<OrderRing>();
    std::unique_ptr<TopRing> tops = std::make_unique<TopRing>();
    std::unique_ptr<TradeRing> trades = std::make_unique<TradeRing>();
    Shared sh;
    core::Topology topo;
    core::TscClock clk = core::TscClock::calibrate();
    std::promise<LatSummary> promise;
    std::future<LatSummary> result = promise.get_future();
    std::vector<std::thread> threads;

    void start_engine() {
        threads.emplace_back([this] {
            run_engine(*feed, *orders, *tops, *trades, sh, clk, std::move(promise), topo, false);
        });
    }
    void start_strategy() {
        threads.emplace_back([this] { run_strategy(*tops, *risk, sh, topo, false); });
    }
    void start_risk() {
        threads.emplace_back([this] { run_risk(*risk, *orders, sh, topo, false); });
    }
    LatSummary finish() {
        CHECK(result.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
        auto summary = result.get();
        for (auto& t : threads) t.join();
        CHECK(sh.engine_done.load());
        CHECK(orders->size_approx() == 0);
        CHECK(feed->size_approx() == 0);
        CHECK(summary.n + summary.invalid_clock_samples ==
              summary.orders_applied + summary.cancels_applied);
        return summary;
    }
};

void test_feed_and_snapshot_origin() {
    Pipeline p;
    md::SyntheticFeed::Config config;
    config.num_events = 3;
    const auto before = core::reaction_timestamp();
    run_feed(md::SyntheticFeed(config), *p.feed, p.sh, p.clk, 0, p.topo, false);
    const auto after = core::reaction_timestamp();
    FeedMsg fm;
    for (std::uint64_t i = 1; i <= 3; ++i) {
        CHECK(p.feed->try_pop(fm));
        CHECK(fm.origin.event_seq == i);
        CHECK(fm.origin.tsc >= before && fm.origin.tsc <= after);
    }

    // The snapshot must retain the source of the 50th event, not a fresh clock
    // read or the first event in the batch. Also exercise a cancel trigger.
    ReactionOrigin expected{50, core::reaction_timestamp()};
    for (std::uint64_t i = 1; i <= 50; ++i) {
        auto order = i == 50 ? cancel(999) : limit(i, i % 2 ? md::Side::Buy : md::Side::Sell,
                                                  i % 2 ? 90 : 110, false);
        CHECK(p.feed->try_push({order, i == 50 ? expected : ReactionOrigin{i, before}}));
    }
    p.sh.risk_done.store(true);
    p.start_engine();
    auto summary = p.finish();
    CHECK(summary.n == 0); // market events alone are not action samples
    CHECK(summary.snapshots_published == 1);
    TopMsg top;
    CHECK(p.tops->try_pop(top));
    CHECK(top.origin.event_seq == expected.event_seq);
    CHECK(top.origin.tsc == expected.tsc);
}

void test_strategy_and_risk_preserve_origin() {
    Pipeline p;
    const ReactionOrigin first{50, core::reaction_timestamp()};
    const ReactionOrigin second{100, core::reaction_timestamp()};
    const md::BookTop book{90, 100, 110, 100, 1234};
    CHECK(p.tops->try_push({book, first}));
    CHECK(p.tops->try_push({book, second}));
    p.sh.market_done.store(true);
    run_strategy(*p.tops, *p.risk, p.sh, p.topo, false);
    run_risk(*p.risk, *p.orders, p.sh, p.topo, false);
    // Two initial quotes, then two cancels and two replacement quotes.
    for (int i = 0; i < 6; ++i) {
        OrderMsgT action;
        CHECK(p.orders->try_pop(action));
        const auto expected = i < 2 ? first : second;
        CHECK(action.origin.event_seq == expected.event_seq);
        CHECK(action.origin.tsc == expected.tsc);
        CHECK((action.order.type == md::MsgType::Cancel) == (i == 2 || i == 3));
    }
    CHECK(p.orders->size_approx() == 0);
}

void test_dropped_snapshot() {
    Pipeline p;
    const ReactionOrigin origin{50, core::reaction_timestamp()};
    const TopMsg snapshot{{90, 100, 110, 100, 0}, origin};
    // Pre-fill the producer's ring before handing that producer role to engine.
    for (std::size_t i = 0; i < TopRing::capacity(); ++i)
        if (!p.tops->try_push(snapshot)) CHECK(false && "could not fill top ring");
    for (std::uint64_t i = 1; i <= 50; ++i) {
        CHECK(p.feed->try_push({limit(i, i % 2 ? md::Side::Buy : md::Side::Sell,
                                     i % 2 ? 90 : 110, false), origin}));
    }
    p.sh.feed_done.store(true);
    p.sh.risk_done.store(true);
    p.start_engine();
    const auto s = p.finish();
    CHECK(s.snapshots_published == 0 && s.snapshots_dropped == 1);
    CHECK(s.n == 0);
}

void test_delayed_reaction(bool delay_risk) {
    Pipeline p;
    // A stable two-sided market: both snapshots produce quotes that can rest.
    std::uint64_t latest_start = 0;
    for (std::uint64_t i = 1; i <= 100; ++i) {
        latest_start = core::reaction_timestamp();
        CHECK(p.feed->try_push({limit(i, i % 2 ? md::Side::Buy : md::Side::Sell,
                                     i % 2 ? 90 : 110, false), {i, latest_start}}));
    }
    p.sh.feed_done.store(true);
    p.start_engine();
    await([&] { return p.sh.market_done.load(std::memory_order_acquire); });
    if (delay_risk) {
        p.start_strategy();
        await([&] { return p.sh.strategy_done.load(std::memory_order_acquire); });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto resume = core::reaction_timestamp();
    CHECK(p.result.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
    if (!delay_risk) p.start_strategy();
    p.start_risk();
    const auto s = p.finish();
    CHECK(s.snapshots_published == 2);
    CHECK(s.orders_applied == 4);
    CHECK(s.cancels_applied == 2);
    CHECK(s.cancel_noops == 0);
    CHECK(s.n == 6);
    // Every sample must include the deliberate downstream delay. A feed-hop
    // measurement or a reset timestamp at strategy/risk would fail this check.
    CHECK(s.curve.front().second >= static_cast<std::uint64_t>(p.clk.cycles_to_ns(resume - latest_start)));
    CHECK(p.sh.latency_samples.load() == s.n);
    CHECK(p.sh.risk_approved.load() == 4);
}

void test_action_outcomes() {
    Pipeline p;
    const ReactionOrigin origin{1, core::reaction_timestamp()};
    CHECK(p.orders->try_push({limit(1, md::Side::Buy, 90), origin}));
    CHECK(p.orders->try_push({cancel(1), origin}));
    CHECK(p.orders->try_push({cancel(1), origin})); // already canceled: no sample
    CHECK(p.orders->try_push({limit(2, md::Side::Sell, 110), origin}));
    CHECK(p.orders->try_push({limit(3, md::Side::Buy, 110), origin})); // post-only rejection
    p.sh.feed_done.store(true);
    p.sh.risk_done.store(true);
    p.start_engine();
    auto s = p.finish();
    CHECK(s.orders_applied == 2 && s.cancels_applied == 1 && s.n == 3);
    CHECK(s.cancel_noops == 1);
    CHECK(p.sh.post_only_rejects.load() == 1);

    Pipeline cap;
    cap.sh.position.store(kHardInventoryCap);
    CHECK(cap.orders->try_push({limit(1, md::Side::Buy, 90), origin}));
    cap.sh.feed_done.store(true);
    cap.sh.risk_done.store(true);
    cap.start_engine();
    CHECK(cap.finish().n == 0);
    CHECK(cap.sh.hard_cap_drops.load() == 1);

    Pipeline halted;
    halted.sh.equity.store(-1.0e7);
    CHECK(halted.risk->try_push({limit(1, md::Side::Buy, 90), origin}));
    CHECK(halted.risk->try_push({cancel(1), origin}));
    halted.sh.feed_done.store(true);
    halted.sh.strategy_done.store(true);
    halted.start_engine();
    halted.start_risk();
    s = halted.finish();
    CHECK(s.n == 0 && s.cancel_noops == 1);
    CHECK(halted.sh.risk_rejects.load() == 1);
}

void test_empty_and_clock_reversal() {
    Pipeline empty;
    empty.sh.feed_done.store(true);
    empty.start_engine();
    empty.start_strategy();
    empty.start_risk();
    const auto zero = empty.finish();
    CHECK(zero.n == 0 && zero.p50 == 0 && zero.max == 0);

    Pipeline reversed;
    CHECK(reversed.orders->try_push({limit(1, md::Side::Buy, 90),
                                    {1, std::numeric_limits<std::uint64_t>::max()}}));
    reversed.sh.feed_done.store(true);
    reversed.sh.risk_done.store(true);
    reversed.start_engine();
    const auto s = reversed.finish();
    CHECK(s.n == 0 && s.invalid_clock_samples == 1 && s.orders_applied == 1);
}

void test_feedback_backpressure() {
    Pipeline p;
    const ReactionOrigin origin{1, core::reaction_timestamp()};
    const std::uint64_t total = 2 * kRing + 17;
    p.sh.feed_done.store(true);
    p.start_risk();
    std::thread producer([&] {
        for (std::uint64_t i = 1; i <= total; ++i)
            push_blocking(*p.risk, OrderMsgT{cancel(i), origin}, p.sh.strategy_done);
        p.sh.strategy_done.store(true, std::memory_order_release);
    });
    // Force the feedback ring full before starting its consumer.
    await([&] { return p.orders->size_approx() == OrderRing::capacity(); });
    p.start_engine();
    const auto s = p.finish();
    producer.join();
    CHECK(s.cancel_noops == total && s.n == 0);
    CHECK(p.risk->size_approx() == 0);
}
}

int main() {
    test_feed_and_snapshot_origin();
    test_strategy_and_risk_preserve_origin();
    test_dropped_snapshot();
    test_delayed_reaction(false);
    test_delayed_reaction(true);
    test_action_outcomes();
    test_empty_and_clock_reversal();
    test_feedback_backpressure();
    std::printf("pipeline latency tests: %d checks passed\n", checks);
}
