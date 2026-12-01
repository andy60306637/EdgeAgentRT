// Operator approvals (ADR-22): who may decide, what a decision must name, single use, TTL,
// and the audit-before-effect rule. The control socket feeds ApprovalBook::handle exactly
// these requests, with the peer's SO_PEERCRED uid.

#include <string>
#include <vector>

#include "check.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/recovery/approval.hpp"
#include "edgeagent/recovery/recovery.hpp"

using namespace edgeagent;
using recovery::ApprovalBook;
using recovery::PendingApproval;

namespace {

constexpr int64_t kSelf = 996;  // agentd's (and the AI worker's) uid
constexpr int64_t kRoot = 0;
const char* kBackend = "edgeagent-demo-backend.service";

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

PendingApproval entry(const std::string& id, int64_t now, int64_t ttl = 600000) {
    PendingApproval p;
    p.approval_id = id;
    p.action_id = "task-x-1-a1";
    p.task_id = "task-x-1";
    p.unit = kBackend;
    p.reason = "failed";
    p.precondition = "unit is failed/failed";
    p.dependent_units = {"edgeagent-demo-worker.service"};
    p.diagnosis_source = "model";
    p.created_ms = now;
    p.expires_ms = now + ttl;
    return p;
}

Json req(const std::string& type, const std::string& id = "", const std::string& unit = "") {
    Json r = Json::object();
    r.set("version", Json::integer(1)).set("type", Json::string(type));
    if (!id.empty()) r.set("approval_id", Json::string(id));
    if (!unit.empty()) r.set("unit", Json::string(unit));
    return r;
}

std::string code(const Json& reply) { return reply.findString("code") ? *reply.findString("code") : ""; }
std::string status(const Json& reply) { return reply.findString("status") ? *reply.findString("status") : ""; }

}  // namespace

static void whoMayDecide() {
    FakeAudit audit;
    ApprovalBook book(&audit, {kRoot}, kSelf);
    book.add(entry("aaaa0000bbbb1111", 1000));
    // agentd's own uid, which is also the AI worker's: refused even for list.
    CHECK_EQ(code(book.handle(req("list"), kSelf, 2000)), std::string("peer_not_allowed"));
    CHECK_EQ(code(book.handle(req("approve", "aaaa0000bbbb1111", kBackend), kSelf, 2000)), std::string("peer_not_allowed"));
    // Another user, and a peer without credentials.
    CHECK_EQ(code(book.handle(req("approve", "aaaa0000bbbb1111", kBackend), 1000, 2000)), std::string("peer_not_allowed"));
    CHECK_EQ(code(book.handle(req("list"), -1, 2000)), std::string("peer_not_allowed"));
    // Even if agentd's uid were configured as an approver, it is refused.
    ApprovalBook odd(&audit, {kRoot, kSelf}, kSelf);
    odd.add(entry("aaaa0000bbbb1111", 1000));
    CHECK_EQ(code(odd.handle(req("approve", "aaaa0000bbbb1111", kBackend), kSelf, 2000)), std::string("peer_not_allowed"));
    CHECK(!odd.takeGranted());
    // Nothing was decided, so nothing was audited.
    CHECK(audit.records.empty());
    // Root may list.
    Json l = book.handle(req("list"), kRoot, 2000);
    CHECK_EQ(status(l), std::string("ok"));
    CHECK_EQ(l.find("approvals")->items().size(), 1u);
    CHECK_EQ(l.find("approvals")->items()[0].find("then_restart")->items()[0].asString(),
             std::string("edgeagent-demo-worker.service"));
}

static void requestsAreStrict() {
    FakeAudit audit;
    ApprovalBook book(&audit, {kRoot}, kSelf);
    book.add(entry("aaaa0000bbbb1111", 1000));
    CHECK_EQ(code(book.handle(Json(), kRoot, 2000)), std::string("bad_request"));
    Json extra = req("approve", "aaaa0000bbbb1111", kBackend);
    extra.set("unit_override", Json::string("sshd.service"));
    CHECK_EQ(code(book.handle(extra, kRoot, 2000)), std::string("bad_request"));
    CHECK_EQ(code(book.handle(req("approve", "aaaa0000bbbb1111"), kRoot, 2000)), std::string("bad_request"));
    CHECK_EQ(code(book.handle(req("approve", "../../etc", kBackend), kRoot, 2000)), std::string("bad_request"));
    CHECK_EQ(code(book.handle(req("reboot"), kRoot, 2000)), std::string("bad_request"));
    Json v2 = req("list");
    v2.set("version", Json::integer(2));
    CHECK_EQ(code(book.handle(v2, kRoot, 2000)), std::string("bad_request"));
    // The unit must match the record: an id alone does not approve whatever it points at.
    CHECK_EQ(code(book.handle(req("approve", "aaaa0000bbbb1111", "edgeagent-demo-worker.service"), kRoot, 2000)),
             std::string("unit_mismatch"));
    CHECK_EQ(code(book.handle(req("approve", "cccc0000dddd2222", kBackend), kRoot, 2000)), std::string("not_found"));
    CHECK(!book.takeGranted());
}

static void grantIsSingleUse() {
    FakeAudit audit;
    ApprovalBook book(&audit, {kRoot}, kSelf);
    book.add(entry("aaaa0000bbbb1111", 1000));
    CHECK_EQ(book.openIdFor(kBackend), std::string("aaaa0000bbbb1111"));
    Json g = book.handle(req("approve", "aaaa0000bbbb1111", kBackend), kRoot, 5000);
    CHECK_EQ(code(g), std::string("granted"));
    CHECK_EQ(audit.count("approval_granted"), 1);
    CHECK_EQ(audit.records[0].find("operator_uid")->asInt(), static_cast<int64_t>(0));
    // A second decision on the same id is refused.
    CHECK_EQ(code(book.handle(req("approve", "aaaa0000bbbb1111", kBackend), kRoot, 5000)), std::string("already_decided"));
    CHECK_EQ(code(book.handle(req("deny", "aaaa0000bbbb1111", kBackend), kRoot, 5000)), std::string("already_decided"));
    // The scheduler takes it once.
    std::optional<PendingApproval> p = book.takeGranted();
    CHECK(p.has_value());
    CHECK_EQ(p->operator_uid, static_cast<int64_t>(0));
    CHECK_EQ(p->granted_ms, static_cast<int64_t>(5000));
    CHECK(!book.takeGranted());
    CHECK_EQ(book.openIdFor(kBackend), std::string(""));
    CHECK_EQ(code(book.handle(req("approve", "aaaa0000bbbb1111", kBackend), kRoot, 6000)), std::string("not_found"));
}

static void denyAndExpiry() {
    FakeAudit audit;
    ApprovalBook book(&audit, {kRoot}, kSelf);
    book.add(entry("aaaa0000bbbb1111", 1000));
    Json d = book.handle(req("deny", "aaaa0000bbbb1111", kBackend), kRoot, 2000);
    CHECK_EQ(code(d), std::string("denied"));
    CHECK_EQ(audit.count("approval_denied"), 1);
    CHECK(!book.takeGranted());
    CHECK_EQ(book.openIdFor(kBackend), std::string(""));
    // Expiry: too late to approve; the scheduler collects it (and audits it).
    book.add(entry("eeee0000ffff3333", 1000, 30000));
    CHECK_EQ(code(book.handle(req("approve", "eeee0000ffff3333", kBackend), kRoot, 31000)), std::string("expired"));
    CHECK(book.takeExpired(20000).empty());
    CHECK_EQ(book.takeExpired(31000).size(), 1u);
    CHECK(!book.takeGranted());
    // A grant made in time is not expired by a late scheduler.
    book.add(entry("1111aaaa2222bbbb", 1000, 30000));
    CHECK_EQ(code(book.handle(req("approve", "1111aaaa2222bbbb", kBackend), kRoot, 29000)), std::string("granted"));
    CHECK(book.takeExpired(60000).empty());
    CHECK(book.takeGranted().has_value());
}

static void auditFailsClosed() {
    FakeAudit audit;
    audit.fail = true;
    ApprovalBook book(&audit, {kRoot}, kSelf);
    book.add(entry("aaaa0000bbbb1111", 1000));
    CHECK_EQ(code(book.handle(req("approve", "aaaa0000bbbb1111", kBackend), kRoot, 2000)), std::string("audit_unavailable"));
    CHECK(!book.takeGranted());
    // Still open: once the audit works, the operator can decide.
    audit.fail = false;
    CHECK_EQ(code(book.handle(req("approve", "aaaa0000bbbb1111", kBackend), kRoot, 2000)), std::string("granted"));
    // Without an audit log at all, nothing can be decided.
    ApprovalBook none(nullptr, {kRoot}, kSelf);
    none.add(entry("aaaa0000bbbb1111", 1000));
    CHECK_EQ(code(none.handle(req("approve", "aaaa0000bbbb1111", kBackend), kRoot, 2000)), std::string("audit_unavailable"));
}

static void dependents() {
    FakeAudit audit;
    ApprovalBook book(&audit, {kRoot}, kSelf);
    PendingApproval p = entry("aaaa0000bbbb1111", 1000);
    p.dependent_units.clear();
    book.add(p);
    CHECK(book.addDependent("aaaa0000bbbb1111", "edgeagent-demo-worker.service"));
    CHECK(book.addDependent("aaaa0000bbbb1111", "edgeagent-demo-worker.service"));  // idempotent
    CHECK(!book.addDependent("aaaa0000bbbb1111", kBackend));                       // not itself
    CHECK(!book.addDependent("ffff0000ffff0000", "x.service"));                     // gone
    for (int i = 0; i < 3; ++i) CHECK(book.addDependent("aaaa0000bbbb1111", "d" + std::to_string(i) + ".service"));
    CHECK(!book.addDependent("aaaa0000bbbb1111", "d9.service"));                    // capped
    book.handle(req("approve", "aaaa0000bbbb1111", kBackend), kRoot, 2000);
    CHECK_EQ(book.takeGranted()->dependent_units.size(), ApprovalBook::kMaxDependents);
}

static void capacity() {
    FakeAudit audit;
    ApprovalBook book(&audit, {kRoot}, kSelf);
    for (std::size_t i = 0; i < ApprovalBook::kMaxPending; ++i) {
        PendingApproval p = entry("id-" + std::to_string(i) + "-aaaaaaaa", 1000);
        p.unit = "u" + std::to_string(i) + ".service";
        CHECK(!book.full());
        book.add(p);
    }
    CHECK(book.full());
}

int main() {
    whoMayDecide();
    requestsAreStrict();
    grantIsSingleUse();
    denyAndExpiry();
    auditFailsClosed();
    dependents();
    capacity();
    return edgeagent::test::finish();
}
