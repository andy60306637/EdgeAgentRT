// P1 configuration evidence (unitconfig): masking, the parsers, the snapshot and its comparison,
// systemd's messages, the model's view, and that a secret reaches none of the outputs.

#include "check.hpp"
#include "edgeagent/investigate/assess.hpp"
#include "edgeagent/investigate/unitconfig.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/scheduler/investigation_runner.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

using namespace edgeagent;
using namespace edgeagent::investigate;

namespace {

std::string tmpdir() {
    char t[] = "/tmp/test-unitconfig-XXXXXX";
    return mkdtemp(t);
}

void put(const std::string& path, const std::string& content, mode_t mode = 0644) {
    for (size_t i = 1; i < path.size(); ++i)
        if (path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
    std::ofstream(path) << content;
    chmod(path.c_str(), mode);
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

std::string shown(const std::string& key, const std::string& value) {
    const MaskedValue m = maskValue(key, value, {});
    return m.whole ? "(whole)" : m.text;
}

void testMasking() {
    for (const char* k : {"password", "mqtt_password", "DB-PASSWD", "Api.Key", "apiKey", "api_token", "client_secret",
                          "wifi_psk", "Service.LoadCredential", "private_key_path"})
        CHECK(isSecretName(k, {}));
    for (const char* k : {"key_file", "listen_port", "keepalive_s", "version", "passes", "log4cplus.rootLogger"}) CHECK(!isSecretName(k, {}));
    CHECK(isSecretName("site_code", {"site_code"}));
    CHECK_EQ(shown("password", "hunter2"), std::string("(whole)"));
    CHECK_EQ(shown("fps", "30"), std::string("30"));
    CHECK_EQ(shown("url", "mqtts://dev:p@ss/w@broker:8883/x"), std::string("mqtts://dev:***@broker:8883/x"));
    CHECK_EQ(shown("url", "https://host:8443/a"), std::string("https://host:8443/a"));
    CHECK_EQ(shown("header", "Authorization: Bearer abc.def"), std::string("Authorization: Bearer ***"));
    // Everything after an embedded secret's name goes: where the value ends is not known for certain.
    CHECK_EQ(shown("Service.ExecStart", "/usr/bin/x --port 1 --password 'a b' --y"), std::string("/usr/bin/x --port 1 --password ***"));
    CHECK_EQ(shown("Service.ExecStart", "/usr/bin/x --password=a,b;c"), std::string("/usr/bin/x --password=***"));
    CHECK_EQ(shown("Service.Environment", "\"MQTT_TOKEN=a b\""), std::string("\"MQTT_TOKEN=***"));
    CHECK_EQ(shown("dsn", "host=db user=u password=x port=1"), std::string("host=db user=u password=***"));
    CHECK_EQ(shown("extra", "{\"password\": \"x\"}"), std::string("{\"password\":***"));
    CHECK_EQ(shown("cert", "-----BEGIN PRIVATE KEY----- MII"), std::string("(whole)"));
    CHECK_EQ(shown("note", "the token bucket is full"), std::string("the token bucket is full"));
    // RFC 4231, test case 2, and a key longer than a block (case 6).
    CHECK_EQ(hmacSha256Hex("Jefe", "what do ya want for nothing?"), std::string("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
    CHECK_EQ(hmacSha256Hex(std::string(131, '\xaa'), "Test Using Larger Than Block-Size Key - Hash Key First"),
             std::string("60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));
}

bool noted(const ParsedConfig& c, const std::string& part) {
    return std::any_of(c.notes.begin(), c.notes.end(), [&](const std::string& n) { return has(n, part); });
}

void testParsers() {
    ParsedConfig c = parseConfig("/e/app.conf", "# c\nfps = 30\ncolor = #fff  # why\n[net]\nport = 8443\n");
    CHECK_EQ(c.format, std::string("keyvalue"));
    CHECK_EQ(c.settings.size(), size_t{3});
    CHECK_EQ(c.settings[1].value, std::string("#fff"));
    CHECK_EQ(c.settings[2].key, std::string("net.port"));
    CHECK(c.notes.empty());
    CHECK(noted(parseConfig("/e/app.conf", "\xEF\xBB\xBF# c\nfps = 30\n"), "byte order mark"));
    CHECK(noted(parseConfig("/e/app.conf", "a = 1\r\nb = 2\r\n"), "CRLF"));
    CHECK(noted(parseConfig("/e/app.conf", "a = 1\na = 2\n"), "more than once"));
    CHECK(noted(parseConfig("/e/app.conf", ""), "is empty"));
    c = parseConfig("/e/app.conf", "a = 1\nlisten_po");  // caught half written
    CHECK(noted(c, "no newline") && noted(c, "line 2 is not a setting"));
    CHECK_EQ(c.settings.size(), size_t{1});
    c = parseConfig("/e/a.json", "{\"net\": {\"port\": 1, \"tags\": [\"x\", true]}}");
    CHECK_EQ(c.settings.size(), size_t{3});
    CHECK_EQ(c.settings[1].key, std::string("net.tags[0]"));
    // Formats we do not parse show nothing.
    CHECK(parseConfig("/e/a.yaml", "password:\n  x\n").opaque);
    CHECK(parseConfig("/e/a.conf", "<config>\n</config>\n").opaque);
    CHECK(parseConfig("/e/a.json", "{\"a\": ").opaque);
    CHECK(parseConfig("/e/a.conf", "a = 1\n-----BEGIN PRIVATE KEY-----\nMIIE==\n").opaque);
    CHECK(parseConfig("/e/a.conf", "one\ntwo\nthree\nfour\n").opaque);
    CHECK(parseConfig("/e/a.conf", std::string("a = 1\0b", 7)).opaque);

    const auto u = parseUnitFile("[Service]\nExecStart=/bin/a \\\n  --b\n# x\nMemoryMax=1\n[Unit]\nAfter=c.service\n");
    CHECK_EQ(u.size(), size_t{3});
    CHECK(has(u[0].value, "/bin/a") && has(u[0].value, "--b"));
    CHECK_EQ(u[2].key, std::string("Unit.After"));
    CHECK(isListDirective("Unit.After") && isListDirective("Service.ExecStart") && !isListDirective("Service.MemoryMax") &&
          !isListDirective("Unit.StartLimitBurst"));
}

std::string line(const std::string& msg, int64_t ms, int prio = 6) {
    return Json::object()
               .set("MESSAGE", Json::string(msg))
               .set("PRIORITY", Json::string(std::to_string(prio)))
               .set("__MONOTONIC_TIMESTAMP", Json::string(std::to_string(ms * 1000)))
               .dump() + "\n";
}

void testMessages() {
    // Texts as recorded on the board in C2 (systemd 255).
    const std::string u = "edgeagent-simapp.service: ";
    const std::string j = line(u + "Main process exited, code=exited, status=2/INVALIDARGUMENT", 50) +  // before the run
                          line("Starting EdgeAgentRT simulated product application...", 100) +
                          line(u + "Got notification message from PID 11, but reception only permitted for main PID 10", 110, 4) +
                          line(u + "Got notification message from PID 11, but reception only permitted for main PID 10", 120, 4) +
                          line(u + "Control process exited, code=exited, status=1/FAILURE", 130, 5) +
                          line(u + "Main process exited, code=exited, status=2/INVALIDARGUMENT", 140, 5) +
                          line(u + "Main process exited, code=killed, status=9/KILL", 150, 5) +
                          line(u + "Failed with result 'exit-code'.", 151, 4) + line(u + "Start request repeated too quickly.", 160, 4) + "not json\n";
    const Json m = systemdMessagesFromJournal(j, 100);
    CHECK_EQ(m.items().size(), size_t{6});
    if (m.items().size() != 6) return;
    CHECK_EQ(*m.items()[0].findString("kind"), std::string("notify_refused"));
    CHECK_EQ(m.items()[0].find("count")->asInt(), int64_t{2});
    CHECK_EQ(m.items()[0].find("last_boot_ms")->asInt(), int64_t{120});
    CHECK_EQ(*m.items()[1].findString("kind"), std::string("control_process_failed"));
    CHECK_EQ(*m.items()[3].findString("kind"), std::string("main_process_failed"));  // another exit, another entry
    CHECK_EQ(*m.items()[4].findString("kind"), std::string("other"));  // unforeseen, but shown
    CHECK_EQ(*m.items()[5].findString("kind"), std::string("start_limit"));
}

struct Rig {
    std::string d = tmpdir();
    AppConfig app;
    UnitConfigEnv env;

    Rig() {
        std::string err;
        const std::string text = "unit = app.service\nbaseline = " + d + "/lib/app.service.json\nconfig = " + d + "/etc/app.conf, " + d +
                                 "/etc/log.properties, " + d + "/etc/x.yaml\nprivate_files = " + d + "/etc/tls, " + d +
                                 "/etc/tls/key\nconfig_mask = site_code\n";
        CHECK(parseAppConfig(text, app, err));
        CHECK_EQ(app.configSnapshot, d + "/lib/app.service.config.json");
        put(d + "/etc/app.conf", "fps = 30\nidle_s = 300\nlisten = any\nmqtt_password = CANARY1\nsite_code = CANARY2\n");
        put(d + "/etc/x.yaml", "a: 1\npassword: CANARY3\n");
        put(d + "/etc/tls/key", "CANARY4");
        put(d + "/lib/unit/app.service", "[Unit]\nAfter=dep.service\n[Service]\nExecStart=/bin/app\nMemoryMax=256M\nEnvironment=API_TOKEN=CANARY5\n");
        put(d + "/lib/unit/dep.service", "[Service]\nExecStart=/bin/dep\n");
        mkdir((d + "/units").c_str(), 0755);
        // A systemctl that reports the files above, with the drop-ins found beside the units directory.
        put(d + "/systemctl",
            "#!/bin/sh\ncase \"$*\" in *Requisite*) echo 'After=dep.service'; exit 0;; esac\n"
            "for a in \"$@\"; do case $a in *.service)\n"
            "  echo \"Id=$a\"; echo \"FragmentPath=" + d + "/lib/unit/$a\"\n"
            "  echo \"DropInPaths=$(ls " + d + "/units/$a.d/*.conf 2>/dev/null | tr '\\n' ' ')\"\n"
            "  echo NeedDaemonReload=$(cat " + d + "/reload 2>/dev/null || echo no)\n"
            "  echo ProtectSystem=strict; echo 'ExecStart={ path=/bin/app ; argv[]=/bin/app --token CANARY6 ; ignore_errors=no ; pid=1 }'; echo;;\n"
            "esac; done\n", 0755);
        // Only the query for systemd's messages gets lines (the kernel log probe asks with -k).
        put(d + "/journalctl", "#!/bin/sh\ncase \"$*\" in *_PID=1*) cat " + d + "/journal 2>/dev/null;; esac; exit 0\n", 0755);
        env.systemctl = d + "/systemctl";
        env.journalctl = d + "/journalctl";
        env.unitDirs = {d + "/units"};
    }
    ~Rig() {
        if (std::system(("rm -rf " + d).c_str()) != 0) std::fprintf(stderr, "cannot remove %s\n", d.c_str());
    }
    int64_t deadline() const { return ipc::monotonicMs() + 10000; }
    void learn() {
        std::string err;
        const std::string key = randomHex(32);
        CHECK_EQ(key.size(), size_t{64});
        Json s = captureConfigState(app, env, key, deadline(), err);
        CHECK_EQ(err, std::string());
        put(app.configSnapshot, configSnapshotJson(app.unit, "2026-12-25T00:00:00Z", key, std::move(s)).dump());
    }
    Json get(int64_t sinceBootMs = 0, const std::string& part = "summary") {
        std::string err;
        Json j = getUnitConfig(app, env, part, sinceBootMs, deadline(), err);
        CHECK_EQ(err, std::string());
        return j;
    }
    std::string slurp(const std::string& p) {
        std::ifstream f(p);
        return std::string(std::istreambuf_iterator<char>(f), {});
    }
};

void testCompare() {
    Rig r;
    // Before a snapshot nothing is said to have changed.
    std::string s = r.get().dump();
    CHECK(has(s, "\"status\":\"absent\"") && has(s, "no snapshot of a normal state") && !has(s, "\"was\""));
    r.learn();
    s = r.get().dump();
    CHECK(has(s, "no difference from the snapshot in 3 configuration files, 2 private files and 2 units"));
    CHECK(has(s, "\"ProtectSystem\":\"strict\""));  // what it runs with, changed or not

    put(r.d + "/etc/app.conf", "\xEF\xBB\xBF" "fps = 30\nidle_s = 5\nmqtt_password = CANARY7\nsite_code = CANARY2\n");
    put(r.d + "/etc/log.properties", "log4cplus.rootLogger=WARN, F\n");
    put(r.d + "/etc/x.yaml", "a: 1\npassword: CANARY8\n");
    put(r.d + "/units/app.service.d/10-x.conf", "[Service]\nExecStart=\nExecStart=/bin/sh -c '/bin/app | tee -a log'\nMemoryMax=24M\n");
    put(r.d + "/units/dep.service.d/h.conf", "[Service]\nPrivateTmp=yes\n");
    put(r.d + "/units/clean.service", "[Service]\nType=oneshot\nExecStart=/bin/sh -c 'killall -q app'\n");
    put(r.d + "/units/clean.timer", "[Timer]\nOnCalendar=daily\n");
    CHECK(symlink("/usr/lib/systemd/system/a.service", (r.d + "/units/alias.service").c_str()) == 0);
    CHECK(rename((r.d + "/etc/tls").c_str(), (r.d + "/etc/old").c_str()) == 0);
    CHECK(symlink("/mnt/none/tls", (r.d + "/etc/tls").c_str()) == 0);
    put(r.d + "/journal", line("app.service: Start request repeated too quickly.", 100, 4));
    const Json e = r.get(1);
    s = e.dump();
    CHECK(has(s, "{\"key\":\"idle_s\",\"was\":\"300\",\"now\":\"5\"}"));
    CHECK(has(s, "{\"key\":\"listen\",\"was\":\"any\",\"now\":null}"));
    CHECK(has(s, "{\"key\":\"mqtt_password\",\"masked\":true,\"changed\":\"yes\"}"));
    CHECK(!has(s, "\"key\":\"site_code\"") && !has(s, "\"key\":\"fps\""));  // unchanged
    CHECK(has(s, "app.conf: starts with a UTF-8 byte order mark"));
    CHECK(has(s, "log.properties: the file did not exist when the snapshot was taken"));
    CHECK(has(s, "{\"key\":\"log4cplus.rootLogger\",\"was\":null,\"now\":\"WARN, F\"}"));
    CHECK(has(s, "\"changed_lines\":[2]"));
    CHECK(has(s, "/etc/tls: a link to /mnt/none/tls, which does not exist"));
    CHECK(has(s, "\"key\":\"Service.ExecStart\",\"was\":\"/bin/app\",\"now\":\"/bin/sh -c '/bin/app | tee -a log'\""));  // reset, not added
    CHECK(has(s, "\"key\":\"Service.MemoryMax\",\"was\":\"256M\",\"now\":\"24M\""));
    CHECK(has(s, "\"key\":\"Service.PrivateTmp\",\"was\":null,\"now\":\"yes\""));  // in a unit it only starts after
    CHECK(has(s, "clean.service: this unit was added") && has(s, "killall -q app") && has(s, "\"when\":\"OnCalendar=daily\""));
    CHECK(!has(s, "alias.service"));  // an alias of a unit in the image
    CHECK(has(s, "start limit reached"));
    CHECK(has(s, "\"changed_after_run_start\":true"));  // the run "started" at boot

    // A drop-in's setting that is set back, and files changed without a daemon-reload.
    unlink((r.d + "/units/app.service.d/10-x.conf").c_str());
    put(r.d + "/reload", "yes\n");
    s = r.get().dump();
    CHECK(!has(s, "\"Service.MemoryMax\"") && has(s, "daemon-reload needed"));

    // Parts.
    s = r.get(0, "app_config").dump();
    CHECK(has(s, "idle_s") && !has(s, "clean.service\","));
    CHECK(has(r.get(0, "systemd_messages").dump(), "start_limit"));
}

// 2026-12-26: a unit started with a configuration that differs from the snapshot is reported once.
void testConfigWatch() {
    Rig r;
    r.learn();
    const ConfigSnapshot snap = loadConfigSnapshot(r.app.configSnapshot, r.app.unit);
    auto diff = [&] {
        std::string err;
        const Json st = captureConfigState(r.app, r.env, snap.hmacKey, r.deadline(), err);
        CHECK_EQ(err, std::string());
        return configDifference(r.app.unit, snap, st);
    };
    const std::string conf = r.d + "/etc/app.conf";
    const std::string normal = r.slurp(conf);
    auto same = [&] {
        const ConfigDifference d = diff();
        return d.key.empty() && d.findings.empty();
    };
    CHECK(same());
    // Not a difference of this unit: a unit added elsewhere, a comment, a daemon-reload's worth of nothing.
    put(r.d + "/units/other.service", "[Service]\nExecStart=/bin/true\n");
    CHECK(same());
    put(conf, "# a comment\n" + normal);
    CHECK(same());

    put(conf, "fps = 30\nidle_s = 5\nlisten = any\nmqtt_password = CANARY1\nsite_code = CANARY2\n");
    const ConfigDifference a = diff();
    CHECK_EQ(a.findings.size(), size_t{1});
    CHECK(has(a.findings.front(), "app.conf: 1 setting differs"));
    CHECK_EQ(diff().key, a.key);
    put(conf, "fps = 30\nidle_s = 6\nlisten = any\nmqtt_password = CANARY1\nsite_code = CANARY2\n");
    CHECK(diff().key != a.key);  // another value
    put(conf, "fps = 30\nidle_s = 300\nlisten = any\nmqtt_password = CANARY7\nsite_code = CANARY2\n");
    const ConfigDifference secret = diff();
    put(conf, "fps = 30\nidle_s = 300\nlisten = any\nmqtt_password = CANARY8\nsite_code = CANARY2\n");
    CHECK(!secret.key.empty() && diff().key != secret.key);  // a masked value changed twice
    put(conf, normal);
    CHECK(same());
    put(r.d + "/units/dep.service.d/h.conf", "[Service]\nPrivateTmp=yes\n");
    CHECK(has(diff().findings.front(), "dep.service: 1 setting differs"));
    unlink((r.d + "/units/dep.service.d/h.conf").c_str());
    put(r.d + "/etc/tls/key", "CANARY9");
    CHECK(has(diff().findings.front(), "/etc/tls/key: changed since the snapshot"));
    unlink(conf.c_str());
    CHECK(has(diff().findings.front(), "app.conf: the file is gone"));
    CHECK(configDifference(r.app.unit, ConfigSnapshot{}, Json::object()).key.empty());  // no snapshot

    // The decision: once per difference, and only for a start that was not compared yet.
    const std::string u = "app.service", when = "2026-12-25T00:00:00Z";
    ConfigDifference b = a;
    b.key = "other";
    ConfigWatch w;
    CHECK(!w.due(0) && w.due(100));
    CHECK(w.feed(u, 100, when, {}, false).isNull());
    CHECK(!w.due(100) && w.due(200));
    CHECK(w.feed(u, 200, when, a, false).isNull());  // seen once: the files may be being written
    CHECK(w.due(200));
    const Json ev = w.feed(u, 200, when, a, false);
    CHECK_EQ(*ev.findString("type"), std::string("app_anomaly"));
    CHECK_EQ(*ev.findString("resource_id"), u);
    CHECK(!w.due(200));
    auto twice = [&](ConfigWatch& x, int64_t start, const ConfigDifference& d, bool covered) {
        x.feed(u, start, when, d, covered);
        return !x.feed(u, start, when, d, covered).isNull();
    };
    CHECK(!twice(w, 300, a, false));  // restarted with the same difference
    CHECK(twice(w, 400, b, false));   // another one
    ConfigWatch restarted, rebooted;
    restarted.load(parseJson(w.state().dump()).value, true);
    rebooted.load(parseJson(w.state().dump()).value, false);
    CHECK(!restarted.due(400) && rebooted.due(400));
    CHECK(!twice(rebooted, 50, b, false));
    CHECK(w.feed(u, 500, when, {}, false).isNull());  // back to the snapshot: armed again
    CHECK(twice(w, 600, b, false));
    ConfigWatch c;  // the start already raised an event: its report has the configuration
    CHECK(!twice(c, 100, a, true));
    CHECK(!twice(c, 200, a, false));
    // The report's summary says it first, also when the log shows nothing.
    const std::string sum = *rdFacts(ev, Json::array()).findString("summary");
    CHECK(has(sum, "differs from the snapshot of 2026-12-25T00:00:00Z: app.conf: 1 setting differs"));
}

void testOddFiles() {
    Rig r;
    r.learn();
    const std::string conf = r.d + "/etc/app.conf";
    // A FIFO in place of the file does not hang; a huge file is not read.
    unlink(conf.c_str());
    CHECK(mkfifo(conf.c_str(), 0644) == 0);
    const int64_t t0 = ipc::monotonicMs();
    CHECK(has(r.get().dump(), "app.conf: not read (not_regular)"));
    CHECK(ipc::monotonicMs() - t0 < 5000);
    unlink(conf.c_str());
    put(conf, std::string(70000, 'x'));
    CHECK(has(r.get().dump(), "app.conf: not read (too_large)"));
    unlink(conf.c_str());
    CHECK(has(r.get().dump(), "app.conf: the file is gone"));
    if (geteuid() != 0) {
        put(conf, "fps = 1\n", 0);
        CHECK(has(r.get().dump(), "agentd has no permission to read it"));
    }
    // Many changes: the evidence stays bounded and the model's view says what was cut.
    std::string big;
    for (int i = 0; i < 300; ++i) big += "key_" + std::to_string(i) + " = " + std::string(150, 'v') + "\n";
    unlink(conf.c_str());
    put(conf, big);
    const Json e = r.get();
    CHECK(e.dump().size() <= 16 * 1024);
    const Json v = compactUnitConfig(e);
    CHECK(v.dump().size() < 2500);
    CHECK(has(v.dump(), "6 of 30") && has(v.dump(), "the full list is in the report"));
}

// Two values that look the same once masked or cut must say that they differ.
void testSameText() {
    Rig r;
    const std::string tail(200, 'a');
    put(r.d + "/etc/app.conf", "url = mqtt://u:CANARY15@h/\nlist = " + tail + "1\nfps = 1\n");
    r.learn();
    put(r.d + "/etc/app.conf", "url = mqtt://u:CANARY16@h/\nlist = " + tail + "2\nfps = 2\n");
    const Json e = r.get();
    for (const std::string& s : {e.dump(), compactUnitConfig(e).dump()}) {
        CHECK(has(s, "\"was\":\"mqtt://u:***@h/\",\"now\":\"mqtt://u:***@h/\",\"note\":\"changed in a part that is masked or cut off\""));
        CHECK(has(s, "\"was\":\"1\",\"now\":\"2\"") && !has(s, "\"now\":\"2\",\"note\""));
        CHECK(!has(s, "CANARY"));
    }
    CHECK(has(compactUnitConfig(e).dump(), "aa\",\"note\"") || has(compactUnitConfig(e).dump(), "...\",\"note\""));
}

// The whole workflow with secrets in every place one can be: none may come out.
void testNoLeak() {
    Rig r;
    r.learn();
    put(r.d + "/etc/app.conf", "fps = 10\nmqtt_password = CANARY7\nsite_code = CANARY9\nurl = mqtt://u:CANARY10@h/\n");
    put(r.d + "/units/app.service.d/s.conf", "[Service]\nEnvironment=\"DB_PASSWORD=CANARY11 x\"\nExecStart=\nExecStart=/bin/app --token CANARY12\n");
    put(r.d + "/units/added.service", "[Service]\nExecStart=/bin/z --api-key=CANARY13\n");
    put(r.d + "/journal", line("app.service: Failed at step EXEC spawning /bin/z --password CANARY14", 100, 3));
    scheduler::InvestigationConfig cfg;
    scheduler::InvestigatedApp app;
    app.config = r.app;
    cfg.apps.push_back(app);
    cfg.systemctl = r.env.systemctl;
    cfg.probe.journalctl = r.env.journalctl;
    cfg.unitDirs = r.env.unitDirs;
    cfg.modelAssesses = false;
    tools::SystemctlQuery q(cfg.systemctl, nullptr, cfg.probe.journalctl);
    tools::ToolExecutor tools("/proc", &q);
    std::string traces;
    scheduler::InvestigationRunner runner(cfg, nullptr, tools, [&](const Json& t) { traces += t.dump(); });
    const Json ev = Json::object().set("type", Json::string("app_anomaly")).set("resource_id", Json::string("app.service"));
    const Json rep = runner.run(ev, "t1");
    const Json* obs = rep.find("observations");
    const Json compact = compactEvidence(ev, *obs);
    const std::string all = rep.dump() + traces + compact.dump() + r.slurp(r.app.configSnapshot);
    CHECK(!has(all, "CANARY"));
    for (size_t p = all.find("CANARY"); p != std::string::npos; p = all.find("CANARY", p + 1))
        std::fprintf(stderr, "leaked: ...%s\n", all.substr(p < 300 ? 0 : p - 300, 340).c_str());
    CHECK(has(compact.dump(), "get_unit_config") && has(compact.dump(), "\"mqtt_password\""));
    // The report says what the configuration check found, and where.
    const Json* c = rep.find("rd_report")->find("config");
    CHECK(c && has(c->dump(), "app.conf: 3 settings differ") == false && has(c->dump(), "settings differ from the snapshot"));
    CHECK(has(rep.find("rd_report")->find("timeline")->dump(), "\"source\":\"systemd\""));
    size_t n = 0;
    for (const Json& o : obs->items()) n += *o.findString("tool") == "get_unit_config";
    CHECK_EQ(n, size_t{1});
}

void testAppsKeys() {
    AppConfig c;
    std::string err;
    CHECK(!parseAppConfig("unit = a.service\nconfig = etc/x\n", c, err));
    CHECK(!parseAppConfig("unit = a.service\nconfig = /etc/*.conf\n", c, err));
    CHECK(!parseAppConfig("unit = a.service\nconfig = /etc/x/\n", c, err));
    AppConfig both;
    CHECK(!parseAppConfig("unit = a.service\nconfig = /e/k\nprivate_files = /e/k\n", both, err));
    CHECK(has(err, "both"));
    // The open mode may ask for one part; the unit and the time are agentd's.
    scheduler::InvestigatedApp app;
    CHECK(parseAppConfig("unit = a.service\n", app.config, err));
    const Json cat = scheduler::openToolCatalog(&app, Json::array());
    Json args;
    CHECK(scheduler::resolveOpenCall(cat, "get_unit_config", Json::object().set("part", Json::string("unit_files")), &app, 7, args, err));
    CHECK_EQ(args.dump(), std::string("{\"service_id\":\"a.service\",\"part\":\"unit_files\",\"since_boot_ms\":7}"));
    CHECK(!scheduler::resolveOpenCall(cat, "get_unit_config", Json::object().set("part", Json::string("/etc/shadow")), &app, 7, args, err));
}

}  // namespace

int main() {
    testMasking();
    testParsers();
    testMessages();
    testCompare();
    testConfigWatch();
    testOddFiles();
    testSameText();
    testNoLeak();
    testAppsKeys();
    return edgeagent::test::finish();
}
