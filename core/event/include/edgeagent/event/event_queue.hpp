#pragma once

// Bounded event queue between the monitor threads and the scheduler (ADR-08, T01).
//
// - Bounded: never holds more than `capacity` events.
// - push() never blocks. Monitors must keep sampling even when the scheduler is
//   busy, so overload is resolved by coalescing and dropping, never by back-pressure
//   on the producer.
// - Coalescing: an event whose key matches a queued event is merged into it. The
//   merge increments a counter, records the last-seen time, and raises the priority
//   if the new event is more urgent. An empty key never coalesces.
// - Overflow: when full, the least urgent, oldest queued event is evicted, but only
//   if it is strictly less urgent than the new one. Otherwise the new event is
//   dropped. A critical event is never displaced by a less urgent one.
// - pop() returns the most urgent, then oldest, event. It waits until an event
//   arrives, the deadline passes, or close() is called.
// - Every outcome is counted (stats()), so drops are visible, not silent.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>

#include "edgeagent/json.hpp"
#include "edgeagent/monotonic_cv.hpp"

namespace edgeagent::event {

enum class Priority { kCritical = 0, kHigh = 1, kNormal = 2, kLow = 3 };

const char* priorityName(Priority p);
// critical -> kCritical, error -> kHigh, warning -> kNormal, anything else -> kLow.
Priority priorityFor(const Json& event);
// "<type>|<resource_id>": repeats of the same condition on the same resource coalesce.
std::string coalesceKey(const Json& event);

struct QueuedEvent {
    Json event;
    Priority priority = Priority::kNormal;
    std::string key;
    int64_t first_ms = 0;      // monotonic time of the first push
    int64_t last_ms = 0;       // monotonic time of the latest coalesced push
    uint32_t coalesced = 0;    // pushes merged into this one (0 = none)
};

enum class PushResult {
    kQueued,             // added
    kCoalesced,          // merged into a queued event with the same key
    kQueuedEvictedOld,   // added; a less urgent queued event was dropped to make room
    kDroppedNew,         // queue full of equally or more urgent events; the new one was dropped
    kClosed,             // queue closed; dropped
};

struct QueueStats {
    uint64_t pushed = 0;            // push() calls
    uint64_t queued = 0;            // added as a new entry (incl. evicting ones)
    uint64_t coalesced = 0;
    uint64_t evicted = 0;           // queued events dropped to make room
    uint64_t dropped_new = 0;
    uint64_t dropped_closed = 0;    // pushes after close() plus events discarded by drain()
    uint64_t popped = 0;
    std::size_t depth = 0;
    std::size_t high_water = 0;
    std::size_t capacity = 0;
};

class EventQueue {
public:
    explicit EventQueue(std::size_t capacity);
    EventQueue(const EventQueue&) = delete;
    EventQueue& operator=(const EventQueue&) = delete;

    PushResult push(Json event, Priority priority, std::string key);
    // Convenience: priority and key derived from the event.
    PushResult push(Json event);

    // Blocks until an event is available, `deadlineMs` (monotonic) passes, or the
    // queue is closed. Returns nullopt on timeout or once closed.
    std::optional<QueuedEvent> pop(int64_t deadlineMs);

    // Rejects further pushes and wakes every waiter. Idempotent.
    void close();
    bool closed() const;
    // Discards the remaining events (counted as dropped_closed); returns how many.
    std::size_t drain();

    QueueStats stats() const;
    Json statsJson() const;

private:
    const std::size_t capacity_;
    mutable std::mutex mu_;
    MonotonicCondVar cv_;
    std::deque<QueuedEvent> items_;
    bool closed_ = false;
    QueueStats stats_;
};

}  // namespace edgeagent::event
