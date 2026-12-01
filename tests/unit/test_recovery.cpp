// agentd recovery (M4, T05): every gate between a diagnosis and an action, the helper
// exchange, verification, and the dependent restart. Fakes for systemd, process stats,
// the helper and the audit log.

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "check.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/recovery/recovery.hpp"

using namespace edgeagent;
using recovery::RecoveryManager;
using recovery::RecoveryPolicy;

namespace {

Json parse(const std::string& text) { return parseJson(text).value; }

const char* kWorker = "edgeagent-demo-worker.service";
const char* kBackend = "edgeagent-demo-backend.service";

class FakeServices : public tools::ServiceQuery {
public:
    std::map<std::string, std::string> active;  // unit -> active_state ("failed", "active", ...)
    tools::ToolResult query(const std::string& unit, int64_t) override {
        tools::ToolResult r;
        r.status = "ok";
        const std::string a = active.count(unit) ? active[unit] : "inactive";
        r.data = Json::object();
        r.data.set("service_id", Json::string(unit)).set("active_state", Json::string(a));
        r.data.set("sub_state", Json::string(a == "active" ? "running" : a == "failed" ? "failed" : "dead"));
        r.data.set("result", Json::string(a == "failed" ? "exit-code" : "success"));
        r.data.set("restarts", Json::integer(0));
        return r;
    }
    tools::ToolResult dependencies(const std::string&, int64_t) override { return {}; }
    tools::ToolResult logs(const std::string&, int, int64_t) override { return {}; }
};

class FakeTools : public tools::ToolExecutor {
public:
    explicit FakeTools(FakeServices* s) : tools::ToolExecutor("/nonexistent", s) {}
    std::string processes = R"([])";
    tools::ToolResult run(const std::string& tool, const Json& args, int64_t) override {
        tools::ToolResult r;
        r.status = "ok";
        if (tool == "get_process_stats") {
            r.data = Json::object();
            r.data.set("sort_by", *args.find("sort_by")).set("processes", parse(processes));
        }
        return r;
    }
};

class FakeExecutor : public recovery::ActionExecutor {
public:
    FakeServices* services = nullptr;
    FakeTools* tools = nullptr;
    std::vector<Json> requests;
    std::string replyStatus = "done";
    std::string replyCode = "restarted";
    std::string afterProcesses;  // process list after the restart ("" = unchanged)
    Json execute(const Json& request, int64_t) override {
        requests.push_back(request);
        Json r = Json::object();
        r.set("version", Json::integer(1)).set("type", Json::string("action_result"));
        r.set("action_id", *request.find("action_id"));
        r.set("status", Json::string(replyStatus)).set("code", Json::string(replyCode));
        if (replyStatus == "done") {
            services->active[*request.findString("unit")] = "active";
            if (!afterProcesses.empty()) tools->processes = afterProcesses;
        }
        return r;
    }
};

class FakeAudit : public recovery::AuditLog {
public:
    FakeAudit() : recovery::AuditLog("") {}
    std::vector<Json> records;
    bool fail = false;
    bool append(const Json& record) override {
        if (fail) return false;
        records.push_back(record);
        return true;
    }
    int count(const char* kind) const {
        int n = 0;
        for (const auto& r : records) n += r.findString("kind") && *r.findString("kind") == kind;
        return n;
    }
};

struct Rig {
    FakeServices services;
    FakeTools tools{&services};
    FakeExecutor executor;
    FakeAudit audit;
    std::string procRoot;
    RecoveryPolicy policy;
    recovery::ApprovalBook* approvals = nullptr;
    Rig() {
        executor.services = &services;
        executor.tools = &tools;
        policy.units[kWorker] = recovery::Permission::kAuto;
        policy.units[kBackend] = recovery::Permission::kAuto;
        policy.verify_timeout_ms = 5000;
        policy.stable_ms = 0;
        policy.cooldown_ms = 300000;
    }
    RecoveryManager manager() {
        recovery::RecoveryDeps d;
        d.services = &services;
        d.tools = &tools;
        d.procRoot = procRoot;
        d.executor = &executor;
        d.audit = &audit;
        d.approvals = approvals;
        int n = 0;
        d.nonce = [n]() mutable { return "nonce-test-000000-" + std::to_string(++n); };
        return RecoveryManager(policy, std::move(d));
    }
};

Json report(const std::string& kind, const std::string& id, const std::string& grounding = "consistent",
            const std::string& source = "rule") {
    Json h = Json::object();
    h.set("culprit", Json::object().set("kind", Json::string(kind)).set("id", Json::string(id)));
    h.set("cause", Json::string("x")).set("grounding", Json::object().set("status", Json::string(grounding)));
    Json r = Json::object();
    r.set("diagnosis_source", Json::string(source)).set("hypotheses", Json::array().push(std::move(h)));
    return r;
}

Json event(const std::string& type = "service_failed", const std::string& resource = kWorker) {
    return Json::object().set("type", Json::string(type)).set("resource_id", Json::string(resource));
}

std::string st(const Json& j) { return j.findString("status") ? *j.findString("status") : ""; }
std::string actionCode(const Json& rec, size_t i = 0) {
    const Json& a = rec.find("actions")->items()[i];
    return a.findString("code") ? *a.findString("code") : "";
}

}  // namespace

static void policyParsing() {
    RecoveryPolicy p;
    std::string err;
    CHECK(recovery::parseRecoveryPolicy(parse(R"({"version":1,"restart_service":{
        "units":{"edgeagent-demo-worker.service":"auto","edgeagent-demo-backend.service":"approval"},
        "cooldown_s":120,"verify_timeout_s":20,"stable_s":3}})"), p, err));
    CHECK(p.units.at(kBackend) == recovery::Permission::kApproval);
    CHECK_EQ(p.cooldown_ms, static_cast<int64_t>(120000));
    CHECK(!recovery::parseRecoveryPolicy(parse(R"({"version":1,"restart_service":{"units":{"x.service":"yes"}}})"), p, err));
    CHECK(!recovery::parseRecoveryPolicy(parse(R"({"version":1,"restart_service":{"units":{"sshd":"auto"}}})"), p, err));
    CHECK(!recovery::parseRecoveryPolicy(parse(R"({"version":1,"restart_service":{"units":{},"reboot":true}})"), p, err));
    CHECK(!recovery::parseRecoveryPolicy(parse(R"({"version":1,"restart_service":{"units":{},
        "verify_timeout_s":10,"stable_s":10}})"), p, err));
    CHECK(!recovery::parseRecoveryPolicy(parse(R"({"version":1,"kill_process":{}})"), p, err));
    // The shipped policy parses.
    RecoveryPolicy shipped;
    CHECK(recovery::loadRecoveryPolicy(std::string(EDGEAGENT_SOURCE_DIR) + "/configs/recovery-policy.json", shipped, err));
    CHECK(shipped.units.at(kWorker) == recovery::Permission::kAuto);
    CHECK(shipped.units.at(kBackend) == recovery::Permission::kApproval);
}

static void failedServiceRecovered() {
    Rig rig;
    rig.services.active[kWorker] = "failed";
    RecoveryManager m = rig.manager();
    Json rec = m.recover(event(), report("service", kWorker), "task-1");
    CHECK_EQ(st(rec), std::string("recovered"));
    CHECK_EQ(rig.executor.requests.size(), 1u);
    const Json& req = rig.executor.requests[0];
    CHECK_EQ(*req.findString("unit"), std::string(kWorker));
    CHECK_EQ(*req.findString("reason"), std::string("failed"));
    CHECK_EQ(*req.findString("type"), std::string("restart_service"));
    const Json& a = rec.find("actions")->items()[0];
    CHECK_EQ(*a.find("verification")->findString("status"), std::string("recovered"));
    // Audit: the request before the helper call, the outcome after.
    CHECK_EQ(rig.audit.count("action_requested"), 1);
    CHECK_EQ(rig.audit.count("action_finished"), 1);
    // A second incident inside the cooldown is refused by agentd, before the helper.
    rig.services.active[kWorker] = "failed";
    Json again = m.recover(event(), report("service", kWorker), "task-2");
    CHECK_EQ(actionCode(again), std::string("cooldown"));
    CHECK_EQ(rig.executor.requests.size(), 1u);
}

static void gates() {
    // Grounding not consistent: no action.
    {
        Rig rig;
        rig.services.active[kWorker] = "failed";
        Json rec = rig.manager().recover(event(), report("service", kWorker, "unverifiable"), "task-1");
        CHECK_EQ(st(rec), std::string("skipped"));
        CHECK(rig.executor.requests.empty());
    }
    // No culprit.
    {
        Rig rig;
        CHECK_EQ(st(rig.manager().recover(event(), report("none", ""), "task-1")), std::string("not_needed"));
    }
    // Not in the policy (deny by default), with a decision record in the audit.
    {
        Rig rig;
        rig.services.active["systemd-networkd.service"] = "failed";
        Json rec = rig.manager().recover(event(), report("service", "systemd-networkd.service"), "task-1");
        CHECK_EQ(st(rec), std::string("denied"));
        CHECK_EQ(actionCode(rec), std::string("not_in_policy"));
        CHECK(rig.executor.requests.empty());
        CHECK_EQ(rig.audit.count("recovery_decision"), 1);
    }
    // Approval required, but no approval channel (one-shot mode): reported, never executed.
    {
        Rig rig;
        rig.policy.units[kWorker] = recovery::Permission::kApproval;
        rig.services.active[kWorker] = "failed";
        Json rec = rig.manager().recover(event(), report("service", kWorker), "task-1");
        CHECK_EQ(st(rec), std::string("pending_approval"));
        CHECK_EQ(actionCode(rec), std::string("no_approval_channel"));
        CHECK(rig.executor.requests.empty());
    }
    // The problem cleared since the diagnosis.
    {
        Rig rig;
        rig.services.active[kWorker] = "active";
        Json rec = rig.manager().recover(event(), report("service", kWorker), "task-1");
        CHECK_EQ(st(rec), std::string("skipped"));
        CHECK_EQ(actionCode(rec), std::string("condition_cleared"));
        CHECK(rig.executor.requests.empty());
    }
    // Audit unavailable: fail closed.
    {
        Rig rig;
        rig.services.active[kWorker] = "failed";
        rig.audit.fail = true;
        Json rec = rig.manager().recover(event(), report("service", kWorker), "task-1");
        CHECK_EQ(actionCode(rec), std::string("audit_unavailable"));
        CHECK(rig.executor.requests.empty());
    }
    // A model diagnosis when the policy does not allow acting on one.
    {
        Rig rig;
        rig.policy.allow_model_diagnosis = false;
        rig.services.active[kWorker] = "failed";
        Json rec = rig.manager().recover(event(), report("service", kWorker, "consistent", "model"), "task-1");
        CHECK_EQ(st(rec), std::string("skipped"));
        CHECK(rig.executor.requests.empty());
    }
    // The helper refuses, or the exchange breaks (outcome unknown: never retried).
    {
        Rig rig;
        rig.services.active[kWorker] = "failed";
        rig.executor.replyStatus = "denied";
        rig.executor.replyCode = "rate_limit";
        CHECK_EQ(st(rig.manager().recover(event(), report("service", kWorker), "task-1")), std::string("denied"));
    }
    {
        Rig rig;
        rig.services.active[kWorker] = "failed";
        rig.executor.replyStatus = "error";
        rig.executor.replyCode = "helper_io";
        RecoveryManager m = rig.manager();
        CHECK_EQ(st(m.recover(event(), report("service", kWorker), "task-1")), std::string("unknown"));
        CHECK_EQ(rig.executor.requests.size(), 1u);
    }
}

static void processCulprit() {
    char dir[] = "/tmp/edgeagent-recovery-test-XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const std::string pidDir = std::string(dir) + "/42";
    mkdir(pidDir.c_str(), 0700);
    {
        std::ofstream f(pidDir + "/cgroup");
        f << "0::/system.slice/edgeagent-demo-worker.service\n";
    }
    CHECK_EQ(recovery::unitOfPid(dir, 42), std::string(kWorker));
    CHECK_EQ(recovery::unitOfPid(dir, 43), std::string(""));
    const char* burning = R"([{"pid":42,"comm":"burn","cpu_pct_core":99.0,"rss_kb":1000},
                              {"pid":7,"comm":"sshd","cpu_pct_core":0.5,"rss_kb":4000}])";
    const char* quiet = R"([{"pid":43,"comm":"burn","cpu_pct_core":0.5,"rss_kb":1000},
                            {"pid":7,"comm":"sshd","cpu_pct_core":0.5,"rss_kb":4000}])";
    // Restart fixes it.
    {
        Rig rig;
        rig.procRoot = dir;
        rig.services.active[kWorker] = "active";
        rig.tools.processes = burning;
        rig.executor.afterProcesses = quiet;
        Json rec = rig.manager().recover(event("cpu_runaway", "system"), report("process", "burn"), "task-1");
        CHECK_EQ(st(rec), std::string("recovered"));
        CHECK_EQ(*rig.executor.requests[0].findString("reason"), std::string("cpu"));
        CHECK_EQ(*rig.executor.requests[0].findString("unit"), std::string(kWorker));
    }
    // The same fault comes back after the restart: not recovered, and no second attempt.
    {
        Rig rig;
        rig.procRoot = dir;
        rig.services.active[kWorker] = "active";
        rig.tools.processes = burning;
        Json rec = rig.manager().recover(event("cpu_runaway", "system"), report("process", "burn"), "task-1");
        CHECK_EQ(st(rec), std::string("not_recovered"));
        CHECK_EQ(rig.executor.requests.size(), 1u);
    }
    // A process outside any service unit is not restartable.
    {
        Rig rig;
        rig.procRoot = dir;
        rig.tools.processes = R"([{"pid":43,"comm":"burn","cpu_pct_core":99.0,"rss_kb":1000}])";
        Json rec = rig.manager().recover(event("cpu_runaway", "system"), report("process", "burn"), "task-1");
        CHECK_EQ(st(rec), std::string("skipped"));
        CHECK(rig.executor.requests.empty());
    }
    std::remove((pidDir + "/cgroup").c_str());
    rmdir(pidDir.c_str());
    rmdir(dir);
}

static void dependentRestart() {
    // F08: the backend is the culprit; once it is back, the failed worker is restarted too.
    Rig rig;
    rig.services.active[kBackend] = "failed";
    rig.services.active[kWorker] = "failed";
    Json rec = rig.manager().recover(event(), report("service", kBackend), "task-1");
    CHECK_EQ(st(rec), std::string("recovered"));
    CHECK_EQ(rig.executor.requests.size(), 2u);
    CHECK_EQ(*rig.executor.requests[0].findString("unit"), std::string(kBackend));
    CHECK_EQ(*rig.executor.requests[1].findString("unit"), std::string(kWorker));
    CHECK(*rig.executor.requests[0].findString("nonce") != *rig.executor.requests[1].findString("nonce"));
    // If the culprit is not allowed, the dependent is not touched either.
    Rig r2;
    r2.policy.units.erase(kBackend);
    r2.services.active[kBackend] = "failed";
    r2.services.active[kWorker] = "failed";
    Json rec2 = r2.manager().recover(event(), report("service", kBackend), "task-1");
    CHECK_EQ(st(rec2), std::string("denied"));
    CHECK(r2.executor.requests.empty());
}

static Json approveReq(const std::string& id, const std::string& unit) {
    Json r = Json::object();
    r.set("version", Json::integer(1)).set("type", Json::string("approve"));
    r.set("approval_id", Json::string(id)).set("unit", Json::string(unit));
    return r;
}

static void approvalFlow() {
    // F08 with the backend at "approval": the request waits, the worker's restart waits with it.
    Rig rig;
    recovery::ApprovalBook book(&rig.audit, {0}, 996);
    rig.approvals = &book;
    rig.policy.units[kBackend] = recovery::Permission::kApproval;
    rig.services.active[kBackend] = "failed";
    rig.services.active[kWorker] = "failed";
    RecoveryManager m = rig.manager();
    Json rec = m.recover(event(), report("service", kBackend, "consistent", "model"), "task-1");
    CHECK_EQ(st(rec), std::string("pending_approval"));
    CHECK_EQ(actionCode(rec), std::string("approval_required"));
    CHECK(rig.executor.requests.empty());
    CHECK_EQ(rig.audit.count("approval_requested"), 1);
    const Json& a = rec.find("actions")->items()[0];
    const std::string id = *a.findString("approval_id");
    CHECK_EQ(a.find("then_restart")->items()[0].asString(), std::string(kWorker));
    CHECK_EQ(book.openIdFor(kBackend), id);
    // The same incident again: pointed at the open approval, nothing new filed.
    Json again = m.recover(event(), report("service", kBackend), "task-2");
    CHECK_EQ(actionCode(again), std::string("approval_pending"));
    CHECK_EQ(*again.find("actions")->items()[0].findString("approval_id"), id);
    CHECK_EQ(rig.audit.count("approval_requested"), 1);
    // Nothing runs until root grants it.
    CHECK(!book.takeGranted());
    const Json grant = book.handle(approveReq(id, kBackend), 0, ipc::monotonicMs());
    CHECK_EQ(*grant.findString("code"), std::string("granted"));
    std::optional<recovery::PendingApproval> g = book.takeGranted();
    CHECK(g.has_value());
    Json done = m.executeApproved(*g, "task-3");
    CHECK_EQ(st(done), std::string("recovered"));
    CHECK_EQ(rig.executor.requests.size(), 2u);
    CHECK_EQ(*rig.executor.requests[0].findString("unit"), std::string(kBackend));
    CHECK_EQ(*rig.executor.requests[1].findString("unit"), std::string(kWorker));
    CHECK_EQ(*done.find("approval")->findString("approval_id"), id);
    CHECK(done.find("approval")->find("started_after_grant_ms")->asInt() >= 0);
    // The executed action's audit names the approval and the operator.
    bool named = false;
    for (const Json& r : rig.audit.records) {
        if (r.findString("kind") && *r.findString("kind") == "action_requested" && r.findString("approval_id") &&
            *r.findString("approval_id") == id && r.find("approved_by_uid")->asInt() == 0) {
            named = true;
        }
    }
    CHECK(named);
    // The cooldown now covers the backend: a new incident is refused before any approval.
    rig.services.active[kBackend] = "failed";
    Json later = m.recover(event(), report("service", kBackend), "task-4");
    CHECK_EQ(actionCode(later), std::string("cooldown"));
    CHECK_EQ(book.openIdFor(kBackend), std::string(""));
}

static void approvalDependentLate() {
    // The backend's own event files the approval first; the worker's event, which fails because
    // of the backend, attaches the worker to it. One grant restarts both, backend first.
    Rig rig;
    recovery::ApprovalBook book(&rig.audit, {0}, 996);
    rig.approvals = &book;
    rig.policy.units[kBackend] = recovery::Permission::kApproval;
    rig.services.active[kBackend] = "failed";
    rig.services.active[kWorker] = "failed";
    RecoveryManager m = rig.manager();
    Json first = m.recover(event("service_failed", kBackend), report("service", kBackend), "task-1");
    const std::string id = *first.find("actions")->items()[0].findString("approval_id");
    CHECK(!first.find("actions")->items()[0].find("then_restart"));
    Json second = m.recover(event("service_failed", kWorker), report("service", kBackend), "task-2");
    CHECK_EQ(actionCode(second), std::string("approval_pending"));
    CHECK_EQ(second.find("actions")->items()[0].find("then_restart")->items()[0].asString(), std::string(kWorker));
    book.handle(approveReq(id, kBackend), 0, ipc::monotonicMs());
    Json done = m.executeApproved(*book.takeGranted(), "task-3");
    CHECK_EQ(st(done), std::string("recovered"));
    CHECK_EQ(rig.executor.requests.size(), 2u);
    CHECK_EQ(*rig.executor.requests[0].findString("unit"), std::string(kBackend));
    CHECK_EQ(*rig.executor.requests[1].findString("unit"), std::string(kWorker));
}

static void approvalRechecked() {
    // Granted, but the backend came back on its own meanwhile: the fresh check stops it.
    Rig rig;
    recovery::ApprovalBook book(&rig.audit, {0}, 996);
    rig.approvals = &book;
    rig.policy.units[kBackend] = recovery::Permission::kApproval;
    rig.services.active[kBackend] = "failed";
    RecoveryManager m = rig.manager();
    Json rec = m.recover(event("service_failed", kBackend), report("service", kBackend), "task-1");
    const std::string id = *rec.find("actions")->items()[0].findString("approval_id");
    book.handle(approveReq(id, kBackend), 0, ipc::monotonicMs());
    rig.services.active[kBackend] = "active";
    Json done = m.executeApproved(*book.takeGranted(), "task-2");
    CHECK_EQ(st(done), std::string("skipped"));
    CHECK_EQ(actionCode(done), std::string("condition_cleared"));
    CHECK(rig.executor.requests.empty());
    // The policy changed to deny between request and execution (a restarted agentd with a new
    // policy would not have the approval at all; this covers the gate itself).
    Rig r2;
    recovery::ApprovalBook b2(&r2.audit, {0}, 996);
    r2.approvals = &b2;
    r2.policy.units[kBackend] = recovery::Permission::kApproval;
    r2.services.active[kBackend] = "failed";
    Json rec2 = r2.manager().recover(event("service_failed", kBackend), report("service", kBackend), "task-1");
    const std::string id2 = *rec2.find("actions")->items()[0].findString("approval_id");
    b2.handle(approveReq(id2, kBackend), 0, ipc::monotonicMs());
    r2.policy.units[kBackend] = recovery::Permission::kDeny;
    Json done2 = r2.manager().executeApproved(*b2.takeGranted(), "task-2");
    CHECK_EQ(actionCode(done2), std::string("policy_deny"));
    CHECK(r2.executor.requests.empty());
}

static void approvalAuditAndExpiry() {
    // No audit record, no approval.
    {
        Rig rig;
        recovery::ApprovalBook book(&rig.audit, {0}, 996);
        rig.approvals = &book;
        rig.policy.units[kBackend] = recovery::Permission::kApproval;
        rig.services.active[kBackend] = "failed";
        rig.audit.fail = true;
        Json rec = rig.manager().recover(event("service_failed", kBackend), report("service", kBackend), "task-1");
        CHECK_EQ(actionCode(rec), std::string("audit_unavailable"));
        CHECK_EQ(book.openIdFor(kBackend), std::string(""));
    }
    // Undecided past the TTL: dropped and audited; nothing done.
    {
        Rig rig;
        recovery::ApprovalBook book(&rig.audit, {0}, 996);
        rig.approvals = &book;
        rig.policy.units[kBackend] = recovery::Permission::kApproval;
        rig.policy.approval_ttl_ms = 0;
        rig.services.active[kBackend] = "failed";
        RecoveryManager m = rig.manager();
        m.recover(event("service_failed", kBackend), report("service", kBackend), "task-1");
        m.expireApprovals();
        CHECK_EQ(rig.audit.count("approval_expired"), 1);
        CHECK_EQ(book.openIdFor(kBackend), std::string(""));
        CHECK(rig.executor.requests.empty());
    }
    // The policy's approval_ttl_s.
    RecoveryPolicy p;
    std::string err;
    CHECK(recovery::parseRecoveryPolicy(parse(R"({"version":1,"restart_service":{"units":{},"approval_ttl_s":120}})"), p, err));
    CHECK_EQ(p.approval_ttl_ms, static_cast<int64_t>(120000));
    CHECK(!recovery::parseRecoveryPolicy(parse(R"({"version":1,"restart_service":{"units":{},"approval_ttl_s":5}})"), p, err));
}

int main() {
    policyParsing();
    approvalFlow();
    approvalDependentLate();
    approvalRechecked();
    approvalAuditAndExpiry();
    failedServiceRecovered();
    gates();
    processCulprit();
    dependentRestart();
    return edgeagent::test::finish();
}
