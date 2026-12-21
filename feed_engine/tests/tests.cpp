#include <cstdio>
#include <thread>
#include <vector>

#define FEED_ENGINE_NO_MAIN
#include "../src/main.cpp"
#include "qmm/md/feed_replay.hpp"

namespace {
int checks = 0, failures = 0;
void check(bool ok, const char* expression, int line) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL line %d: %s\n", line, expression);
    }
}
}
#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

using namespace qmm::md;
OrderMsg limit(OrderId id, Side side, Price price, Qty qty) {
    OrderMsg order{};
    order.id = id; order.side = side; order.price = price; order.qty = qty;
    return order;
}
OrderMsg cancel(OrderId id) {
    OrderMsg order{};
    order.type = MsgType::Cancel; order.id = id;
    return order;
}

// Exercise the same stage functions launched by the executable.
template <typename Next>
EngineResult run_test_pipeline(Next next, std::size_t count, bool measure = true) {
    struct RecordedFeed {
        Next next_order;
        std::size_t remaining;
        bool next(OrderMsg& order) {
            if (remaining == 0) return false;
            --remaining;
            return next_order(order);
        }
    };
    auto ring = std::make_unique<FeedRing>();
    Shared sh;
    EngineResult result;
    if (measure) result.latency_ns.reserve(count);
    std::thread t_feed(run_feed<RecordedFeed>, RecordedFeed{next, count},
                       std::ref(*ring), std::ref(sh), 0, measure);
    std::thread t_engine(run_engine, std::ref(*ring), std::ref(sh), std::ref(result), measure);
    t_feed.join();
    t_engine.join();
    return result;
}

void test_queue() {
    qmm::core::SpscRing<int, 4> ring;
    int value = -1;
    CHECK(ring.capacity() == 3);
    CHECK(!ring.try_pop(value));
    CHECK(ring.try_push(10)); CHECK(ring.try_push(20)); CHECK(ring.try_push(30));
    CHECK(!ring.try_push(40));
    CHECK(ring.try_pop(value) && value == 10);
    CHECK(ring.try_push(40)); // wrap around
    CHECK(ring.try_pop(value) && value == 20);
    CHECK(ring.try_pop(value) && value == 30);
    CHECK(ring.try_pop(value) && value == 40);
    CHECK(!ring.try_pop(value));

    // A tiny ring forces full/empty transitions and reuse of message slots.
    struct Payload { std::uint64_t sequence, inverse; };
    qmm::core::SpscRing<Payload, 8> messages;
    constexpr std::uint64_t count = 100000;
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < count; ++i)
            while (!messages.try_push(Payload{i, ~i})) qmm::core::cpu_relax();
    });
    bool ordered = true;
    for (std::uint64_t i = 0; i < count; ++i) {
        Payload payload;
        while (!messages.try_pop(payload)) qmm::core::cpu_relax();
        ordered = ordered && payload.sequence == i && payload.inverse == ~i;
    }
    producer.join();
    CHECK(ordered);
    CHECK(messages.size_approx() == 0);
}

void test_book_price_time_priority() {
    qmm::book::OrderBook book;
    std::vector<Trade> trades;
    auto sink = [&](const Trade& trade) { trades.push_back(trade); };
    book.add_limit(limit(1, Side::Sell, 101, 5), sink);
    book.add_limit(limit(2, Side::Sell, 101, 7), sink);
    book.add_limit(limit(3, Side::Sell, 102, 9), sink);
    book.add_limit(limit(4, Side::Buy, 102, 8), sink);
    CHECK(trades.size() == 2);
    if (trades.size() == 2) {
        CHECK(trades[0].maker_id == 1 && trades[0].qty == 5 && trades[0].price == 101);
        CHECK(trades[1].maker_id == 2 && trades[1].qty == 3 && trades[1].price == 101);
    }
    CHECK(book.top().ask_price == 101 && book.top().ask_qty == 4);
    CHECK(book.cancel(2));
    CHECK(book.top().ask_price == 102 && book.top().ask_qty == 9);
    CHECK(!book.cancel(2));
}

void test_pipeline() {
    const std::vector<OrderMsg> tape{
        limit(1, Side::Buy, 100, 10), limit(2, Side::Sell, 101, 10),
        limit(3, Side::Buy, 101, 6), cancel(2), cancel(999), cancel(1)};
    std::size_t next = 0;
    auto result = run_test_pipeline([&](OrderMsg& order) {
        order = tape[next++]; return true;
    }, tape.size());
    CHECK(result.processed == tape.size());
    CHECK(result.latency_ns.size() == tape.size()); // includes no-op cancels
    CHECK(result.limits == 3 && result.cancels == 3);
    CHECK(result.cancels_removed == 2 && result.cancel_noops == 1);
    CHECK(result.trades == 1 && result.traded_qty == 6);
    CHECK(result.resting_orders == 0);
    CHECK(!result.final_top.has_both());

    bool called = false;
    auto empty = run_test_pipeline([&](OrderMsg&) { called = true; return false; }, 0);
    CHECK(!called && empty.processed == 0 && empty.latency_ns.empty());
    auto one = run_test_pipeline([](OrderMsg& order) {
        order = limit(1, Side::Buy, 100, 4); return true;
    }, 1);
    CHECK(one.processed == 1 && one.latency_ns.size() == 1);
    CHECK(one.resting_orders == 1 && one.final_top.bid_qty == 4);
    auto untimed = run_test_pipeline([](OrderMsg& order) {
        order = limit(1, Side::Buy, 100, 4); return true;
    }, 1, false);
    CHECK(untimed.processed == 1 && untimed.latency_ns.empty());
}

void test_replay_equivalence() {
    qmm::md::SyntheticFeed::Config config;
    config.num_events = 100000;
    qmm::md::SyntheticFeed reference(config), concurrent(config);
    qmm::book::OrderBook book;
    std::size_t trades = 0, cancels = 0, removed = 0;
    Qty traded_qty = 0;
    auto sink = [&](const Trade& trade) { ++trades; traded_qty += trade.qty; };
    OrderMsg order;
    while (reference.next(order)) {
        if (order.type == MsgType::Cancel) {
            ++cancels;
            if (book.cancel(order.id)) ++removed;
        } else book.add_limit(order, sink);
    }
    // The same generated messages must give the same result across threads,
    // with no feed pacing. Queue wraparound is tested separately above.
    const auto result = run_test_pipeline([&](OrderMsg& out) {
        return concurrent.next(out);
    }, config.num_events);
    const auto top = book.top();
    CHECK(result.processed == config.num_events && result.latency_ns.size() == config.num_events);
    CHECK(result.cancels == cancels && result.cancels_removed == removed);
    CHECK(result.cancel_noops == cancels - removed);
    CHECK(result.trades == trades && result.traded_qty == traded_qty);
    CHECK(result.resting_orders == book.resting_orders());
    CHECK(result.final_top.bid_price == top.bid_price && result.final_top.bid_qty == top.bid_qty);
    CHECK(result.final_top.ask_price == top.ask_price && result.final_top.ask_qty == top.ask_qty);
}

int main() {
    test_queue();
    test_book_price_time_priority();
    test_pipeline();
    test_replay_equivalence();
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
