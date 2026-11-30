#include "edgeagent/runtime/health.hpp"

namespace edgeagent::runtime {

void Health::beat(const std::string& thread, const std::string& state, int64_t budgetMs, int64_t nowMs) {
    std::lock_guard<std::mutex> lock(mu_);
    Entry& e = threads_[thread];
    e.state = state;
    e.last_ms = nowMs;
    e.budget_ms = budgetMs;
    ++e.beats;
    e.done = false;
}

void Health::finished(const std::string& thread, int64_t nowMs) {
    std::lock_guard<std::mutex> lock(mu_);
    Entry& e = threads_[thread];
    e.state = "finished";
    e.last_ms = nowMs;
    e.done = true;
}

Json Health::snapshot(int64_t nowMs, std::vector<std::string>* stalled) const {
    std::lock_guard<std::mutex> lock(mu_);
    Json threads = Json::object();
    bool ok = true;
    for (const auto& [name, e] : threads_) {
        const int64_t age = nowMs - e.last_ms;
        const bool isStalled = !e.done && age > e.budget_ms;
        if (isStalled) {
            ok = false;
            if (stalled) stalled->push_back(name);
        }
        Json t = Json::object();
        t.set("state", Json::string(e.state))
            .set("age_ms", Json::integer(age))
            .set("budget_ms", Json::integer(e.budget_ms))
            .set("beats", Json::integer(static_cast<int64_t>(e.beats)))
            .set("stalled", Json::boolean(isStalled));
        threads.set(name, std::move(t));
    }
    Json out = Json::object();
    out.set("status", Json::string(ok ? "ok" : "degraded")).set("threads", std::move(threads));
    return out;
}

}  // namespace edgeagent::runtime
