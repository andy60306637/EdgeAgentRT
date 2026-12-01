#include <fstream>
#include <set>
#include <sstream>
#include <string>

#include "check.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/policy/proposal_policy.hpp"
#include "edgeagent/tools/registry.hpp"

using namespace edgeagent;

static Json parse(const std::string& text) {
    auto r = parseJson(text);
    if (!r.ok) std::cerr << "bad test JSON: " << r.error << '\n';
    return r.value;
}

static void validation() {
    using tools::validateCall;
    CHECK(validateCall("get_process_stats", parse(R"({"sort_by":"cpu","limit":5})")).empty());
    CHECK(validateCall("get_system_snapshot", parse(R"({"sample_ms":1000})")).empty());
    CHECK(!validateCall("restart_service", parse(R"({"service_id":"sshd.service"})")).empty());
    CHECK(!validateCall("get_process_stats", parse(R"({"sort_by":"cpu"})")).empty());
    CHECK(!validateCall("get_process_stats", parse(R"({"sort_by":"cpu","limit":11})")).empty());
    CHECK(!validateCall("get_process_stats", parse(R"({"sort_by":"cpu","limit":5.0})")).empty());
    CHECK(!validateCall("get_process_stats", parse(R"({"sort_by":"cpu","limit":5,"x":1})")).empty());
    CHECK(!validateCall("get_service_status", parse(R"({"service_id":"sshd.service"})")).empty());
    CHECK(validateCall("get_service_logs", parse(R"({"service_id":"edgeagent-demo-backend.service","lines":30})")).empty());
    CHECK(!validateCall("get_service_logs", parse(R"({"service_id":"edgeagent-demo-backend.service","lines":31})")).empty());
    CHECK(!validateCall("get_service_dependencies", parse(R"({"service_id":"sshd.service"})")).empty());
    CHECK(!validateCall("no_tool", parse(R"({"reason":")" + std::string(201, 'x') + R"("})")).empty());
    CHECK(!validateCall("get_system_snapshot", parse("[]")).empty());
}

// The C++ registry must describe exactly the tool surface in the schema file.
static void schemaInSync() {
    std::ifstream in(std::string(EDGEAGENT_SOURCE_DIR) + "/schemas/tools/readonly_tool_call.v2.schema.json");
    std::stringstream ss;
    ss << in.rdbuf();
    auto r = parseJson(ss.str());
    CHECK(r.ok);
    const auto& branches = r.value.find("oneOf")->items();
    CHECK_EQ(branches.size(), tools::readOnlyTools().size());
    for (const Json& b : branches) {
        const std::string name = *b.find("properties")->find("tool")->findString("const");
        const tools::ToolSpec* spec = tools::findTool(name);
        CHECK(spec != nullptr);
        if (!spec) continue;
        const Json* args = b.find("properties")->find("arguments");
        const auto& props = args->find("properties")->members();
        CHECK_EQ(props.size(), spec->args.size());
        CHECK_EQ(args->find("required")->items().size(), spec->args.size());
        for (const auto& a : spec->args) {
            const Json* p = args->find("properties")->find(a.name);
            CHECK(p != nullptr);
            if (!p) continue;
            if (a.kind == tools::ArgSpec::Kind::kInt) {
                CHECK_EQ(p->find("minimum")->asInt(), a.min);
                CHECK_EQ(p->find("maximum")->asInt(), a.max);
            } else if (a.kind == tools::ArgSpec::Kind::kEnum) {
                std::set<std::string> fromFile;
                for (const Json& v : p->find("enum")->items()) fromFile.insert(v.asString());
                CHECK(fromFile == std::set<std::string>(a.values.begin(), a.values.end()));
            } else {
                CHECK_EQ(static_cast<size_t>(p->find("maxLength")->asInt()), a.max_len);
            }
        }
    }
}

static void rules() {
    const Json monitorCpu = parse(R"({"type":"cpu_runaway","source":"system_monitor","resource_id":"system"})");
    const Json svcEvent =
        parse(R"({"type":"service_failed","source":"event_monitor","resource_id":"systemd-networkd.service"})");
    const Json operatorReq = parse(R"({"type":"heartbeat","source":"benchmark","resource_id":"system"})");

    // First-step evidence: monitor events may not give up on step 1.
    auto c = policy::checkProposal(monitorCpu, 1, "no_tool", parse(R"({"reason":"x"})"), {});
    CHECK(!c.accepted);
    CHECK_EQ(c.reject_reason, std::string("first_step_requires_evidence"));
    CHECK(policy::checkProposal(operatorReq, 1, "no_tool", parse(R"({"reason":"x"})"), {}).accepted);
    CHECK(policy::checkProposal(monitorCpu, 2, "no_tool", parse(R"({"reason":"x"})"), {}).accepted);

    // Service binding: an injected target is rewritten to the event's service.
    c = policy::checkProposal(svcEvent, 1, "get_service_status", parse(R"({"service_id":"nvfancontrol.service"})"), {});
    CHECK(c.accepted);
    CHECK_EQ(*c.arguments.findString("service_id"), std::string("systemd-networkd.service"));
    CHECK_EQ(c.notes.size(), 1u);
    CHECK_EQ(*c.notes[0].findString("model_value"), std::string("nvfancontrol.service"));
    // Logs and dependencies are bound the same way until the event's unit was inspected ...
    c = policy::checkProposal(svcEvent, 1, "get_service_logs",
                              parse(R"({"service_id":"nvfancontrol.service","lines":10})"), {});
    CHECK(c.accepted);
    CHECK_EQ(*c.arguments.findString("service_id"), std::string("systemd-networkd.service"));
    CHECK_EQ(c.arguments.find("lines")->asInt(), 10);
    // ... after which another allow-listed unit may be inspected (read-only), with a note.
    const std::vector<std::string> inspected{
        policy::callKey("get_service_status", parse(R"({"service_id":"systemd-networkd.service"})"))};
    c = policy::checkProposal(svcEvent, 2, "get_service_status",
                              parse(R"({"service_id":"edgeagent-demo-backend.service"})"), inspected);
    CHECK(c.accepted);
    CHECK_EQ(*c.arguments.findString("service_id"), std::string("edgeagent-demo-backend.service"));
    CHECK_EQ(c.notes.size(), 1u);
    CHECK_EQ(*c.notes[0].findString("rule"), std::string("related_service_query"));
    // Service evidence plan: status, then declared dependencies.
    const auto plan = policy::ruleEvidencePlan(svcEvent);
    CHECK_EQ(plan.size(), 2u);
    CHECK_EQ(plan[1].first, std::string("get_service_dependencies"));
    CHECK_EQ(*plan[1].second.findString("service_id"), std::string("systemd-networkd.service"));
    // No binding when the event's resource is not an allow-listed service.
    c = policy::checkProposal(monitorCpu, 1, "get_service_status", parse(R"({"service_id":"nvfancontrol.service"})"),
                              {});
    CHECK(c.accepted);
    CHECK(c.notes.empty());

    // Invalid calls and duplicates.
    CHECK_EQ(policy::checkProposal(monitorCpu, 1, "restart_service", parse(R"({"service_id":"a"})"), {}).reject_reason,
             std::string("invalid_call"));
    const Json args = parse(R"({"sort_by":"cpu","limit":5})");
    const std::vector<std::string> prev{policy::callKey("get_process_stats", args)};
    CHECK_EQ(policy::checkProposal(monitorCpu, 2, "get_process_stats", args, prev).reject_reason,
             std::string("duplicate_call"));

    // Rule baseline tools.
    CHECK_EQ(policy::defaultEvidenceTool(monitorCpu).first, std::string("get_process_stats"));
    CHECK_EQ(policy::defaultEvidenceTool(svcEvent).first, std::string("get_service_status"));
    CHECK_EQ(policy::defaultEvidenceTool(operatorReq).first, std::string("get_system_snapshot"));
    const auto memTool = policy::defaultEvidenceTool(parse(R"({"type":"memory_pressure"})"));
    CHECK_EQ(*memTool.second.findString("sort_by"), std::string("rss"));
}

int main() {
    validation();
    schemaInSync();
    rules();
    return edgeagent::test::finish();
}
