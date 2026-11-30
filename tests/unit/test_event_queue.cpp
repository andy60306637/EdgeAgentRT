#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "edgeagent/event/event_queue.hpp"
#include "edgeagent/ipc/frame.hpp"

using namespace edgeagent;
using namespace edgeagent::event;

namespace {

Json ev(const std::string& type, const std::string& severity, const std::string& resource = "system") {
    Json e = Json::object();
    e.set("type", Json::string(type)).set("severity", Json::string(severity)).set("resource_id", Json::string(resource));
    return e;
}

std::string typeOf(const QueuedEvent& q) { return *q.event.findString("type"); }

int64_t soon() { return ipc::monotonicMs() + 50; }

}  // namespace

static void helpers() {
    CHECK(priorityFor(ev("x", "critical")) == Priority::kCritical);
    CHECK(priorityFor(ev("x", "error")) == Priority::kHigh);
    CHECK(priorityFor(ev("x", "warning")) == Priority::kNormal);
    CHECK(priorityFor(ev("x", "info")) == Priority::kLow);
    CHECK(priorityFor(Json::object()) == Priority::kLow);
    CHECK_EQ(coalesceKey(ev("cpu_runaway", "warning")), std::string("cpu_runaway|system"));
    CHECK_EQ(coalesceKey(ev("service_failed", "error", "a.service")), std::string("service_failed|a.service"));
}

static void orderingAndCoalescing() {
    EventQueue q(8);
    CHECK(q.push(ev("a", "info"), Priority::kLow, "") == PushResult::kQueued);
    CHECK(q.push(ev("b", "warning"), Priority::kNormal, "") == PushResult::kQueued);
    CHECK(q.push(ev("c", "warning"), Priority::kNormal, "") == PushResult::kQueued);
    CHECK(q.push(ev("d", "critical"), Priority::kCritical, "") == PushResult::kQueued);
    // Most urgent first, FIFO within a priority.
    CHECK_EQ(typeOf(*q.pop(soon())), std::string("d"));
    CHECK_EQ(typeOf(*q.pop(soon())), std::string("b"));
    CHECK_EQ(typeOf(*q.pop(soon())), std::string("c"));
    CHECK_EQ(typeOf(*q.pop(soon())), std::string("a"));
    CHECK(!q.pop(soon()).has_value());

    // Same key coalesces, keeps the first event, raises priority; empty keys never merge.
    CHECK(q.push(ev("cpu", "warning")) == PushResult::kQueued);
    CHECK(q.push(ev("cpu", "warning")) == PushResult::kCoalesced);
    CHECK(q.push(ev("cpu", "critical")) == PushResult::kCoalesced);
    CHECK(q.push(ev("mem", "warning")) == PushResult::kQueued);
    CHECK(q.push(ev("x", "info"), Priority::kLow, "") == PushResult::kQueued);
    CHECK(q.push(ev("x", "info"), Priority::kLow, "") == PushResult::kQueued);
    auto first = q.pop(soon());
    CHECK_EQ(typeOf(*first), std::string("cpu"));
    CHECK(first->priority == Priority::kCritical);
    CHECK_EQ(first->coalesced, 2u);
    CHECK(first->last_ms >= first->first_ms);
    CHECK_EQ(*first->event.findString("severity"), std::string("warning"));  // the original event is kept
    // After the pop, the same key queues again (it is no longer queued).
    CHECK(q.push(ev("cpu", "warning")) == PushResult::kQueued);
    const QueueStats s = q.stats();
    CHECK_EQ(s.coalesced, 2u);
    CHECK_EQ(s.depth, 4u);
}

static void overflow() {
    EventQueue q(3);
    CHECK(q.push(ev("n1", "warning")) == PushResult::kQueued);
    CHECK(q.push(ev("l1", "info")) == PushResult::kQueued);
    CHECK(q.push(ev("l2", "info")) == PushResult::kQueued);
    // Full. Equal or lower urgency than the least urgent queued event: the new one is dropped.
    CHECK(q.push(ev("l3", "info")) == PushResult::kDroppedNew);
    // More urgent: evicts the least urgent, oldest (l1).
    CHECK(q.push(ev("c1", "critical")) == PushResult::kQueuedEvictedOld);
    CHECK(q.push(ev("c2", "critical")) == PushResult::kQueuedEvictedOld);  // evicts l2
    CHECK(q.push(ev("c3", "critical")) == PushResult::kQueuedEvictedOld);  // evicts n1
    // Now full of critical events: even a critical one cannot displace them.
    CHECK(q.push(ev("c4", "critical")) == PushResult::kDroppedNew);
    // Coalescing still works when full (no new entry needed).
    CHECK(q.push(ev("c1", "critical")) == PushResult::kCoalesced);
    const QueueStats s = q.stats();
    CHECK_EQ(s.depth, 3u);
    CHECK_EQ(s.high_water, 3u);
    CHECK_EQ(s.evicted, 3u);
    CHECK_EQ(s.dropped_new, 2u);
    CHECK_EQ(typeOf(*q.pop(soon())), std::string("c1"));
    CHECK_EQ(typeOf(*q.pop(soon())), std::string("c2"));
    CHECK_EQ(typeOf(*q.pop(soon())), std::string("c3"));
}

static void deadlinesAndClose() {
    EventQueue q(4);
    // Empty queue: pop honours its deadline.
    const int64_t t0 = ipc::monotonicMs();
    CHECK(!q.pop(t0 + 100).has_value());
    CHECK(ipc::monotonicMs() - t0 >= 95);
    CHECK(!q.pop(t0 - 1).has_value());  // past deadline: no wait

    // A blocked consumer is woken by a push...
    std::atomic<bool> got{false};
    std::thread consumer([&] { got = q.pop(ipc::monotonicMs() + 5000).has_value(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    q.push(ev("x", "warning"));
    consumer.join();
    CHECK(got.load());

    // ...and promptly by close(), long before its deadline.
    std::atomic<int64_t> waited{-1};
    std::thread blocked([&] {
        const int64_t s = ipc::monotonicMs();
        q.pop(s + 10000);
        waited = ipc::monotonicMs() - s;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    q.close();
    blocked.join();
    CHECK(waited.load() >= 0 && waited.load() < 1000);
    CHECK(q.closed());
    // Closed: pushes are rejected and counted, pops return at once, drain discards.
    CHECK(q.push(ev("late", "critical")) == PushResult::kClosed);
    CHECK(!q.pop(ipc::monotonicMs() + 5000).has_value());
    q.close();  // idempotent

    EventQueue q2(4);
    q2.push(ev("a", "warning"));
    q2.push(ev("b", "warning"));
    q2.close();
    CHECK_EQ(q2.drain(), 2u);
    CHECK_EQ(q2.stats().dropped_closed, 2u);
    CHECK_EQ(q2.stats().depth, 0u);
}

// Many producers, one slow consumer, a small queue: the queue never exceeds its
// capacity and every push is accounted for exactly once.
static void stress() {
    constexpr int kProducers = 8;
    constexpr int kPushes = 5000;
    constexpr std::size_t kCapacity = 16;
    EventQueue q(kCapacity);
    std::atomic<bool> producersDone{false};
    std::atomic<uint64_t> consumed{0};
    std::atomic<uint64_t> overCapacity{0};
    std::atomic<uint64_t> coalescedSeen{0};

    std::thread consumer([&] {
        for (;;) {
            auto e = q.pop(ipc::monotonicMs() + 20);
            if (!e) {
                if (producersDone.load() && q.stats().depth == 0) return;
                continue;
            }
            consumed.fetch_add(1);
            coalescedSeen.fetch_add(e->coalesced);
            if (q.stats().depth > kCapacity) overCapacity.fetch_add(1);
        }
    });
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            static const char* sev[] = {"critical", "error", "warning", "info"};
            for (int i = 0; i < kPushes; ++i) {
                // A mix: a few hot keys (coalesce), many distinct keys (overflow), all severities.
                const std::string type = (i % 3 == 0) ? "hot" + std::to_string(i % 4)
                                                      : "k" + std::to_string(p) + "-" + std::to_string(i);
                q.push(ev(type, sev[(i + p) % 4]));
            }
        });
    }
    for (auto& t : producers) t.join();
    producersDone = true;
    consumer.join();

    const QueueStats s = q.stats();
    const uint64_t total = static_cast<uint64_t>(kProducers) * kPushes;
    CHECK_EQ(s.pushed, total);
    // Every push is exactly one of: a new entry, a merge, or a dropped new event.
    CHECK_EQ(s.queued + s.coalesced + s.dropped_new, total);
    // Every new entry is either popped, evicted, or still queued.
    CHECK_EQ(s.queued, s.popped + s.evicted + s.depth);
    CHECK_EQ(s.popped, consumed.load());
    CHECK_EQ(s.depth, 0u);
    CHECK(s.high_water <= kCapacity);
    CHECK_EQ(overCapacity.load(), 0u);
    std::printf("stress: pushed=%llu queued=%llu coalesced=%llu evicted=%llu dropped_new=%llu popped=%llu high_water=%zu\n",
                static_cast<unsigned long long>(s.pushed), static_cast<unsigned long long>(s.queued),
                static_cast<unsigned long long>(s.coalesced), static_cast<unsigned long long>(s.evicted),
                static_cast<unsigned long long>(s.dropped_new), static_cast<unsigned long long>(s.popped),
                s.high_water);
}

int main() {
    helpers();
    orderingAndCoalescing();
    overflow();
    deadlinesAndClose();
    stress();
    return edgeagent::test::finish();
}
