#include "edgeagent/event/event_queue.hpp"

#include <algorithm>

#include "edgeagent/ipc/frame.hpp"

namespace edgeagent::event {

const char* priorityName(Priority p) {
    switch (p) {
        case Priority::kCritical: return "critical";
        case Priority::kHigh: return "high";
        case Priority::kNormal: return "normal";
        case Priority::kLow: return "low";
    }
    return "?";
}

Priority priorityFor(const Json& event) {
    const std::string* sev = event.findString("severity");
    if (!sev) return Priority::kLow;
    if (*sev == "critical") return Priority::kCritical;
    if (*sev == "error") return Priority::kHigh;
    if (*sev == "warning") return Priority::kNormal;
    return Priority::kLow;
}

std::string coalesceKey(const Json& event) {
    const std::string* type = event.findString("type");
    const std::string* res = event.findString("resource_id");
    if (!type) return "";
    return *type + "|" + (res ? *res : std::string("system"));
}

EventQueue::EventQueue(std::size_t capacity) : capacity_(capacity == 0 ? 1 : capacity) {
    stats_.capacity = capacity_;
}

PushResult EventQueue::push(Json event) {
    const Priority p = priorityFor(event);
    std::string key = coalesceKey(event);
    return push(std::move(event), p, std::move(key));
}

PushResult EventQueue::push(Json event, Priority priority, std::string key) {
    const int64_t now = ipc::monotonicMs();
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.pushed;
    if (closed_) {
        ++stats_.dropped_closed;
        return PushResult::kClosed;
    }
    if (!key.empty()) {
        for (QueuedEvent& q : items_) {
            if (q.key != key) continue;
            ++q.coalesced;
            q.last_ms = now;
            if (priority < q.priority) q.priority = priority;
            ++stats_.coalesced;
            return PushResult::kCoalesced;  // no new item: nobody to wake
        }
    }
    PushResult result = PushResult::kQueued;
    if (items_.size() >= capacity_) {
        // Least urgent; among equals, the oldest (first in the deque).
        auto victim = items_.end();
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (victim == items_.end() || it->priority > victim->priority) victim = it;
        }
        if (victim == items_.end() || !(victim->priority > priority)) {
            ++stats_.dropped_new;
            return PushResult::kDroppedNew;
        }
        items_.erase(victim);
        ++stats_.evicted;
        result = PushResult::kQueuedEvictedOld;
    }
    QueuedEvent q;
    q.event = std::move(event);
    q.priority = priority;
    q.key = std::move(key);
    q.first_ms = now;
    q.last_ms = now;
    items_.push_back(std::move(q));
    ++stats_.queued;
    stats_.depth = items_.size();
    stats_.high_water = std::max(stats_.high_water, items_.size());
    cv_.notifyOne();
    return result;
}

std::optional<QueuedEvent> EventQueue::pop(int64_t deadlineMs) {
    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
        if (closed_) return std::nullopt;
        if (!items_.empty()) break;
        if (ipc::monotonicMs() >= deadlineMs) return std::nullopt;
        cv_.waitUntil(lock, deadlineMs);
    }
    // Most urgent; among equals, the oldest.
    auto best = items_.begin();
    for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (it->priority < best->priority) best = it;
    }
    QueuedEvent out = std::move(*best);
    items_.erase(best);
    ++stats_.popped;
    stats_.depth = items_.size();
    return out;
}

void EventQueue::close() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        closed_ = true;
    }
    cv_.notifyAll();
}

bool EventQueue::closed() const {
    std::lock_guard<std::mutex> lock(mu_);
    return closed_;
}

std::size_t EventQueue::drain() {
    std::lock_guard<std::mutex> lock(mu_);
    const std::size_t n = items_.size();
    stats_.dropped_closed += n;
    items_.clear();
    stats_.depth = 0;
    return n;
}

QueueStats EventQueue::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stats_;
}

Json EventQueue::statsJson() const {
    const QueueStats s = stats();
    Json j = Json::object();
    j.set("capacity", Json::integer(static_cast<int64_t>(s.capacity)))
        .set("depth", Json::integer(static_cast<int64_t>(s.depth)))
        .set("high_water", Json::integer(static_cast<int64_t>(s.high_water)))
        .set("pushed", Json::integer(static_cast<int64_t>(s.pushed)))
        .set("queued", Json::integer(static_cast<int64_t>(s.queued)))
        .set("coalesced", Json::integer(static_cast<int64_t>(s.coalesced)))
        .set("evicted", Json::integer(static_cast<int64_t>(s.evicted)))
        .set("dropped_new", Json::integer(static_cast<int64_t>(s.dropped_new)))
        .set("dropped_closed", Json::integer(static_cast<int64_t>(s.dropped_closed)))
        .set("popped", Json::integer(static_cast<int64_t>(s.popped)));
    return j;
}

}  // namespace edgeagent::event
