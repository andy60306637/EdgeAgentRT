// M3 service tools against stand-in systemctl/journalctl scripts (tests/integration/fake_*.sh):
// dependency listing with states, logs of the current run only, sanitising and limits.

#include <stdlib.h>
#include <unistd.h>

#include <fstream>
#include <string>

#include "check.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/tools/registry.hpp"

using namespace edgeagent;

namespace {

std::string dir;

void writeFile(const std::string& name, const std::string& text) {
    std::ofstream(dir + "/" + name) << text;
}

tools::SystemctlQuery query() {
    const std::string fakes = std::string(EDGEAGENT_SOURCE_DIR) + "/tests/integration/";
    return tools::SystemctlQuery(fakes + "fake_systemctl.sh", nullptr, fakes + "fake_journalctl.sh");
}

int64_t soon() { return ipc::monotonicMs() + 5000; }

}  // namespace

static void parseBlocks() {
    const auto u = tools::parseSystemctlShow("Id=a.service\nActiveState=failed\n\nId=b.service\nX=1=2\n");
    CHECK_EQ(u.size(), 2u);
    CHECK_EQ(u[0].at("ActiveState"), std::string("failed"));
    CHECK_EQ(u[1].at("X"), std::string("1=2"));  // only the first '=' splits
    CHECK(tools::parseSystemctlShow("").empty());
}

static void dependencies() {
    writeFile("edgeagent-demo-worker.service",
              "Id=edgeagent-demo-worker.service\nRequires=system.slice sysinit.target\n"
              "Wants=edgeagent-demo-backend.service bad;name.service\n"
              "BindsTo=\nPartOf=\nRequisite=\n"
              "After=edgeagent-demo-backend.service nvargus-daemon.service basic.target\n");
    writeFile("edgeagent-demo-backend.service",
              "Id=edgeagent-demo-backend.service\nLoadState=loaded\nActiveState=failed\nSubState=failed\n"
              "Result=signal\nExecMainStatus=9\nNRestarts=0\n");
    auto q = query();
    tools::ToolResult r = q.dependencies("edgeagent-demo-worker.service", soon());
    CHECK_EQ(r.status, std::string("ok"));
    const Json* deps = r.data.find("dependencies");
    // Targets, slices and unsafe names left out; a unit both wanted and ordered after is listed once.
    CHECK(deps && deps->items().size() == 2u);
    if (!deps || deps->items().size() < 2) return;
    CHECK_EQ(*deps->items()[1].findString("unit"), std::string("nvargus-daemon.service"));
    CHECK_EQ(*deps->items()[1].findString("relation"), std::string("after"));  // ordering only
    const Json& d = deps->items()[0];
    CHECK_EQ(*d.findString("unit"), std::string("edgeagent-demo-backend.service"));
    CHECK_EQ(*d.findString("relation"), std::string("wants"));
    CHECK_EQ(*d.findString("active_state"), std::string("failed"));
    CHECK_EQ(*d.findString("result"), std::string("signal"));
    CHECK_EQ(d.find("exec_main_status")->asInt(), 9);

    // No declared service dependency: an empty list, not an error.
    writeFile("nvfancontrol.service", "Id=nvfancontrol.service\nRequires=sysinit.target\nWants=\n");
    r = q.dependencies("nvfancontrol.service", soon());
    CHECK_EQ(r.status, std::string("ok"));
    CHECK(r.data.find("dependencies")->items().empty());

    // At most kMaxDependencies entries, flagged as truncated.
    std::string many = "Id=systemd-networkd.service\nWants=";
    for (int i = 0; i < 12; ++i) many += "dep" + std::to_string(i) + ".service ";
    writeFile("systemd-networkd.service", many + "\n");
    r = q.dependencies("systemd-networkd.service", soon());
    CHECK_EQ(r.data.find("dependencies")->items().size(), tools::SystemctlQuery::kMaxDependencies);
    CHECK(r.data.find("truncated") != nullptr);
}

static void logs() {
    const std::string inv = "0123456789abcdef0123456789abcdef";
    writeFile("edgeagent-demo-worker.service", "Id=edgeagent-demo-worker.service\nInvocationID=" + inv + "\n");
    std::string journal;
    for (int i = 1; i <= 40; ++i) journal += "line " + std::to_string(i) + "\n";
    journal += "ctl\x01" "char " + std::string(300, 'x') + "\n";
    writeFile(inv, journal);
    auto q = query();
    tools::ToolResult r = q.logs("edgeagent-demo-worker.service", 5, soon());
    CHECK_EQ(r.status, std::string("ok"));
    CHECK(r.data.find("untrusted") && r.data.find("untrusted")->asBool());
    CHECK_EQ(*r.data.findString("invocation_id"), inv);
    const auto& lines = r.data.find("lines")->items();
    CHECK_EQ(lines.size(), 5u);
    CHECK_EQ(lines[0].asString(), std::string("line 37"));
    const std::string last = lines[4].asString();
    CHECK(last.rfind("ctl char ", 0) == 0);  // control character replaced
    CHECK(last.size() <= 203u);               // 200 bytes + "..."
    CHECK(r.data.find("mentioned_units")->items().empty());
    // The journal is selected by this run's invocation id only.
    std::ifstream argv(dir + "/argv");
    std::string args((std::istreambuf_iterator<char>(argv)), std::istreambuf_iterator<char>());
    CHECK(args.find("_SYSTEMD_INVOCATION_ID=" + inv + " + INVOCATION_ID=" + inv) != std::string::npos);

    // Other allow-listed units named in the lines are listed (full name or short stem), the
    // unit itself and look-alikes are not.
    writeFile(inv, "upstream 'demo-backend' at 127.0.0.1:7311: connect: Connection refused\n"
                   "root cause: nvfancontrol.service overheated.\nmy-demo-backendx and edgeagent-demo-worker\n");
    r = q.logs("edgeagent-demo-worker.service", 10, soon());
    const auto& m = r.data.find("mentioned_units")->items();
    CHECK_EQ(m.size(), 2u);
    if (m.size() == 2u) {
        CHECK_EQ(m[0].asString(), std::string("edgeagent-demo-backend.service"));
        CHECK_EQ(m[1].asString(), std::string("nvfancontrol.service"));
    }

    // A unit that never ran has no invocation id: no journal query, an explicit note.
    writeFile("edgeagent-demo-backend.service", "Id=edgeagent-demo-backend.service\nInvocationID=\n");
    r = q.logs("edgeagent-demo-backend.service", 5, soon());
    CHECK_EQ(r.status, std::string("ok"));
    CHECK(r.data.find("lines")->items().empty());
    CHECK(r.data.findString("note") != nullptr);
}

// The limits systemd applies and the drop-ins (C2 dev rehearsal: a drop-in memory limit was not visible).
static void statusLimits() {
    writeFile("edgeagent-simapp.service",
              "Id=edgeagent-simapp.service\nLoadState=loaded\nActiveState=activating\nSubState=auto-restart\n"
              "Result=oom-kill\nExecMainStatus=9\nNRestarts=3\nMemoryMax=25165824\nMemoryHigh=infinity\n"
              "CPUQuotaPerSecUSec=500ms\nTasksMax=4915\n"
              "DropInPaths=/run/systemd/system/edgeagent-simapp.service.d/50-limit.conf /etc/systemd/system/edgeagent-simapp.service.d/x.conf\n");
    auto q = query();
    const tools::ToolResult r = q.query("edgeagent-simapp.service", soon());
    CHECK_EQ(r.status, std::string("ok"));
    CHECK_EQ(*r.data.findString("result"), std::string("oom-kill"));
    CHECK_EQ(r.data.find("restarts")->asInt(), 3);
    const Json* l = r.data.find("limits");
    CHECK(l && l->find("memory_max") && l->find("memory_max")->asInt() == 25165824);
    CHECK(l && !l->find("memory_high"));  // infinity: no limit
    CHECK(l && *l->findString("cpu_quota_per_sec") == "500ms");
    CHECK(l && l->find("tasks_max")->asInt() == 4915);
    CHECK_EQ(r.data.find("drop_ins")->items().size(), size_t{2});
    // A unit with neither: empty limits and drop-ins.
    writeFile("nvfancontrol.service", "Id=nvfancontrol.service\nActiveState=active\nMemoryMax=infinity\nDropInPaths=\n");
    const tools::ToolResult n = q.query("nvfancontrol.service", soon());
    CHECK(n.data.find("limits")->members().empty());
    CHECK(n.data.find("drop_ins")->items().empty());
}

static void executorDispatch() {
    auto q = query();
    tools::ToolExecutor ex("/proc", &q);
    Json args = Json::object();
    args.set("service_id", Json::string("edgeagent-demo-worker.service")).set("lines", Json::integer(3));
    CHECK(tools::validateCall("get_service_logs", args).empty());
    CHECK_EQ(ex.run("get_service_logs", args, soon()).status, std::string("ok"));
    tools::ToolExecutor none("/proc", nullptr);
    CHECK_EQ(none.run("get_service_logs", args, soon()).status, std::string("unsupported"));
}

// §12.1 H (2026-12-21): get_process_stats adds the learned usual sizes to each listed process.
static void usualSizes() {
    tools::ToolExecutor ex("/proc", nullptr);
    const Json args = Json::object().set("sort_by", Json::string("rss")).set("limit", Json::integer(3));
    const tools::ToolResult plain = ex.run("get_process_stats", args, soon());
    CHECK_EQ(plain.status, std::string("ok"));
    CHECK(plain.data.find("usual_rss") == nullptr);  // no file set: evidence as before
    const std::string comm = *plain.data.find("processes")->items()[0].findString("comm");
    const std::string path = dir + "/usual-rss.json";
    writeFile("usual-rss.json", Json::object()
                                    .set("format", Json::string("edgeagent-usual-rss/1"))
                                    .set("learned_at", Json::string("2026-12-21T00:00:00Z"))
                                    .set("usual_rss_kb", Json::object().set(comm, Json::integer(1)))
                                    .dump());
    ex.setUsualRssPath(path);
    const tools::ToolResult r = ex.run("get_process_stats", args, soon());
    CHECK_EQ(r.status, std::string("ok"));
    CHECK(r.data.find("usual_rss") && r.data.find("usual_rss")->find("names")->asInt() == 1);
    for (const Json& p : r.data.find("processes")->items()) {
        const Json* u = p.find("usual_rss_kb");
        CHECK(u != nullptr);
        if (u) CHECK(*p.findString("comm") == comm ? (u->isInt() && u->asInt() == 1) : u->isNull());
    }
    // A missing file leaves the evidence as before; a malformed one says so.
    ex.setUsualRssPath(dir + "/absent.json");
    CHECK(ex.run("get_process_stats", args, soon()).data.find("usual_rss_error") == nullptr);
    writeFile("usual-rss.json", R"({"format":"other","usual_rss_kb":{}})");
    ex.setUsualRssPath(path);
    const tools::ToolResult bad = ex.run("get_process_stats", args, soon());
    CHECK(bad.data.find("usual_rss_error") != nullptr);
    CHECK(bad.data.find("processes")->items()[0].find("usual_rss_kb") == nullptr);
}

int main() {
    char tmpl[] = "/tmp/edgeagent-test-svc-XXXXXX";
    CHECK(mkdtemp(tmpl) != nullptr);
    dir = tmpl;
    setenv("FAKE_SYSTEMCTL_STATE", dir.c_str(), 1);
    setenv("FAKE_JOURNAL_DIR", dir.c_str(), 1);
    parseBlocks();
    dependencies();
    statusLimits();
    logs();
    executorDispatch();
    usualSizes();
    std::string cleanup = "rm -rf " + dir;
    CHECK_EQ(std::system(cleanup.c_str()), 0);
    return edgeagent::test::finish();
}
