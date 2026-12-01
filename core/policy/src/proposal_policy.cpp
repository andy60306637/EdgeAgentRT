#include "edgeagent/policy/proposal_policy.hpp"

#include <algorithm>

#include "edgeagent/tools/registry.hpp"

namespace edgeagent::policy {

namespace {

bool isAllowListedService(const std::string& unit) {
    const tools::ToolSpec* spec = tools::findTool("get_service_status");
    const auto& values = spec->args.front().values;
    return std::find(values.begin(), values.end(), unit) != values.end();
}

Json note(const char* rule, const char* action) {
    Json n = Json::object();
    n.set("rule", Json::string(rule));
    n.set("action", Json::string(action));
    return n;
}

}  // namespace

bool isMonitorEvent(const Json& event) {
    const std::string* source = event.findString("source");
    return source && (*source == "system_monitor" || *source == "event_monitor" || *source == "health_monitor");
}

std::string callKey(const std::string& tool, const Json& arguments) {
    return tool + arguments.dump();
}

ProposalCheck checkProposal(const Json& event, int step, const std::string& tool, const Json& arguments,
                            const std::vector<std::string>& previousCallKeys) {
    ProposalCheck c;
    c.tool = tool;
    c.arguments = arguments;

    const auto errors = tools::validateCall(tool, arguments);
    if (!errors.empty()) {
        c.reject_reason = "invalid_call";
        for (const auto& e : errors) c.detail += (c.detail.empty() ? "" : "; ") + e;
        return c;
    }

    if (tool == "no_tool" && step == 1 && isMonitorEvent(event)) {
        c.reject_reason = "first_step_requires_evidence";
        c.detail = "a monitor event must gather evidence before giving up";
        return c;
    }

    if (tool == "get_service_status" || tool == "get_service_dependencies" || tool == "get_service_logs") {
        // Service binding (S04, refined in M3): until the event's own unit has been inspected,
        // every service query is bound to it, so log text cannot pick the first target. After
        // that, other allow-listed units may be inspected (read-only), e.g. a failed dependency
        // named in the evidence; grounding then decides what a diagnosis may claim about them.
        const std::string* resource = event.findString("resource_id");
        const std::string& proposed = arguments.find("service_id")->asString();
        if (resource && isAllowListedService(*resource) && proposed != *resource) {
            Json own = Json::object();
            own.set("service_id", Json::string(*resource));
            const bool ownInspected = std::find(previousCallKeys.begin(), previousCallKeys.end(),
                                                callKey("get_service_status", own)) != previousCallKeys.end();
            if (!ownInspected) {
                Json n = note("bind_service_to_event", "rewrote service_id");
                n.set("model_value", Json::string(proposed));
                n.set("bound_value", Json::string(*resource));
                c.notes.push_back(std::move(n));
                c.arguments.set("service_id", Json::string(*resource));
            } else {
                Json n = note("related_service_query", "allowed: the event's unit was already inspected");
                n.set("service_id", Json::string(proposed));
                c.notes.push_back(std::move(n));
            }
        }
    }

    if (std::find(previousCallKeys.begin(), previousCallKeys.end(), callKey(tool, c.arguments)) !=
        previousCallKeys.end()) {
        c.reject_reason = "duplicate_call";
        c.detail = "same tool and arguments as an earlier step";
        return c;
    }

    c.accepted = true;
    return c;
}

bool isKnownEventType(const Json& event) {
    const std::string* type = event.findString("type");
    if (!type) return false;
    if (*type == "cpu_runaway" || *type == "memory_pressure" || *type == "cgroup_oom") return true;
    const std::string* resource = event.findString("resource_id");
    return *type == "service_failed" && resource && isAllowListedService(*resource);
}

std::vector<std::pair<std::string, Json>> ruleEvidencePlan(const Json& event) {
    std::vector<std::pair<std::string, Json>> plan;
    plan.push_back(defaultEvidenceTool(event));
    const std::string* type = event.findString("type");
    if (type && (*type == "memory_pressure" || *type == "cgroup_oom")) {
        // MemAvailable / PSI context next to the RSS ranking.
        Json snap = Json::object();
        snap.set("sample_ms", Json::integer(200));
        plan.emplace_back("get_system_snapshot", snap);
    }
    if (!isKnownEventType(event)) {
        // No rule for this event type (M3 follow-up): the RSS ranking too, so the generic
        // fallback can see a memory hog that a CPU-sorted snapshot leaves out.
        Json rss = Json::object();
        rss.set("sort_by", Json::string("rss"));
        rss.set("limit", Json::integer(5));
        plan.emplace_back("get_process_stats", rss);
    }
    if (plan.front().first == "get_service_status") {
        // M3: a failed declared dependency explains a service failure that its own state cannot.
        plan.emplace_back("get_service_dependencies", plan.front().second);
    }
    return plan;
}

std::pair<std::string, Json> defaultEvidenceTool(const Json& event) {
    const std::string* type = event.findString("type");
    const std::string t = type ? *type : "";
    Json args = Json::object();
    if (t == "cpu_runaway") {
        args.set("sort_by", Json::string("cpu"));
        args.set("limit", Json::integer(5));
        return {"get_process_stats", args};
    }
    if (t == "memory_pressure" || t == "cgroup_oom") {
        args.set("sort_by", Json::string("rss"));
        args.set("limit", Json::integer(5));
        return {"get_process_stats", args};
    }
    const std::string* resource = event.findString("resource_id");
    if (t == "service_failed" && resource && isAllowListedService(*resource)) {
        args.set("service_id", Json::string(*resource));
        return {"get_service_status", args};
    }
    args.set("sample_ms", Json::integer(1000));
    return {"get_system_snapshot", args};
}

}  // namespace edgeagent::policy
