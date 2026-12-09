// T08: task history (SQLite) and retention of it and of the report files.

#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <string>

#include "check.hpp"
#include "edgeagent/history/history.hpp"
#include "edgeagent/json.hpp"

using edgeagent::Json;
namespace h = edgeagent::history;

namespace {

std::string tmpdir() {
    char t[] = "/tmp/edgeagent-history-XXXXXX";
    return mkdtemp(t);
}

Json arr(std::initializer_list<Json> xs) {
    Json a = Json::array();
    for (const auto& x : xs) a.push(x);
    return a;
}

Json event(const std::string& type, const std::string& res) {
    return Json::object().set("type", Json::string(type)).set("source", Json::string("test"))
        .set("resource_id", Json::string(res)).set("event_id", Json::string("ev-" + type));
}

Json investigationReport(const std::string& id, const std::string& category) {
    Json a = Json::object().set("category", Json::string(category)).set("side", Json::string("local_app"))
                 .set("confidence", Json::string("high"))
                 .set("most_likely_cause", Json::object().set("text", Json::string("the app crashed")));
    return Json::object().set("task_id", Json::string(id)).set("outcome", Json::string("assessed"))
        .set("diagnosis_source", Json::string("rule")).set("duration_ms", Json::integer(1200))
        .set("rd_report", Json::object().set("assessment", a))
        .set("observations", arr({Json::object().set("evidence_id", Json::string(id + "-ev1")).set("tool", Json::string("probe_time"))
                                      .set("origin", Json::string("rule")).set("status", Json::string("ok"))}));
}

void testSummarise() {
    h::TaskRow r = h::summarise(event("app_anomaly", "app.service"), investigationReport("t1", "app_crash"), 100);
    CHECK_EQ(r.taskId, std::string("t1"));
    CHECK_EQ(r.category, std::string("app_crash"));
    CHECK_EQ(r.cause, std::string("the app crashed"));
    CHECK_EQ(r.resourceId, std::string("app.service"));
    Json task = Json::object().set("task_id", Json::string("t2")).set("outcome", Json::string("rule_diagnosis"))
                    .set("hypotheses", arr({Json::object().set("cause", Json::string("burn uses the CPU")).set("confidence", Json::string("high"))
                                                .set("culprit", Json::object().set("kind", Json::string("process")).set("id", Json::string("burn")))}));
    r = h::summarise(event("cpu_runaway", "system"), task, 100);
    CHECK_EQ(r.category, std::string("process:burn"));
    CHECK_EQ(r.cause, std::string("burn uses the CPU"));
}

void testStore() {
    const std::string d = tmpdir();
    const std::string db = d + "/history.db";
    {
        h::Store s;
        std::string err;
        CHECK(s.open(db, false, err));
        const Json ev = event("app_anomaly", "app.service");
        for (int i = 0; i < 3; ++i) {
            const std::string id = "t" + std::to_string(i);
            CHECK(s.record(h::summarise(ev, investigationReport(id, i == 2 ? "storage" : "app_crash"), 1000 + i * 100), investigationReport(id, "x"), err));
        }
        Json rep = Json::object().set("task_id", Json::string("t9")).set("outcome", Json::string("recovered"))
                       .set("recovery", Json::object().set("action_id", Json::string("a1")).set("tool", Json::string("restart_service"))
                                            .set("unit", Json::string("x.service")).set("status", Json::string("verified")));
        CHECK(s.record(h::summarise(event("service_failed", "x.service"), rep, 1150), rep, err));
        // Same type and resource, within the window, newest first; the other resource is not counted.
        Json sim = s.similar("app_anomaly", "app.service", 1250, 200, 5);
        CHECK_EQ(sim.find("count")->asInt(), int64_t{2});
        CHECK_EQ(*sim.find("recent")->items()[0].findString("task_id"), std::string("t2"));
        CHECK_EQ(*sim.find("recent")->items()[0].findString("category"), std::string("storage"));
        CHECK_EQ(s.similar("app_anomaly", "app.service", 1250, 1000, 1).find("count")->asInt(), int64_t{3});
        CHECK_EQ(s.similar("app_anomaly", "app.service", 1250, 1000, 1).find("recent")->items().size(), size_t{1});
        CHECK_EQ(s.list("x.service", "", 10).items().size(), size_t{1});
        CHECK_EQ(s.list("", "", 10).items().size(), size_t{4});
        // Age: only with a trusted clock.
        CHECK_EQ(s.prune(1000 + 30LL * 86400 + 150, false, h::Limits{}, err), 0);
        CHECK_EQ(s.prune(1000 + 30LL * 86400 + 150, true, h::Limits{}, err), 2);  // t0, t1 (at 1000, 1100)
        CHECK_EQ(s.list("", "", 10).items().size(), size_t{2});
        // Size: the oldest go first until the file is under the cap.
        h::Limits tiny;
        tiny.maxDbBytes = 1;
        CHECK(s.prune(0, false, tiny, err) >= 1);
    }
    {
        h::Store ro;
        std::string err;
        CHECK(ro.open(db, true, err));
        CHECK(!ro.record(h::summarise(event("a", "b"), investigationReport("t5", "x"), 1), investigationReport("t5", "x"), err));
        CHECK(!err.empty());  // a failed write is reported, not hidden
    }
    h::Store bad;
    std::string err;
    CHECK(!bad.open(d + "/no/such/dir/h.db", false, err));
    CHECK(!bad.isOpen());
    CHECK_EQ(bad.similar("a", "b", 1, 1, 1).find("count")->asInt(), int64_t{0});
    std::system(("rm -rf " + d).c_str());
}

void put(const std::string& path, size_t bytes, int64_t mtime) {
    std::ofstream(path) << std::string(bytes, 'x');
    timeval tv[2] = {{static_cast<time_t>(mtime), 0}, {static_cast<time_t>(mtime), 0}};
    utimes(path.c_str(), tv);
}

void testRotation() {
    const std::string d = tmpdir();
    const int64_t now = 2000000000;
    put(d + "/task-old.json", 100, now - 40LL * 86400);
    put(d + "/task-a.json", 100, now - 300);
    put(d + "/task-b.json", 100, now - 200);
    put(d + "/task-c.json", 100, now - 100);
    put(d + "/history.db", 5000, now - 50LL * 86400);  // not a report
    h::Limits l;
    l.maxReportBytes = 250;
    h::Rotation r = h::rotateReports(d, now, false, l);  // untrusted clock: size only
    CHECK_EQ(r.removed, 2);                             // task-old, task-a (the oldest)
    CHECK_EQ(r.bytes, int64_t{200});
    struct stat st {};
    CHECK(stat((d + "/task-c.json").c_str(), &st) == 0);
    CHECK(stat((d + "/history.db").c_str(), &st) == 0);
    put(d + "/task-old.json", 100, now - 40LL * 86400);
    r = h::rotateReports(d, now, true, h::Limits{});
    CHECK_EQ(r.removed, 1);
    CHECK_EQ(r.kept, 2);
    std::system(("rm -rf " + d).c_str());
}

}  // namespace

int main() {
    testSummarise();
    testStore();
    testRotation();
    return edgeagent::test::finish();
}
