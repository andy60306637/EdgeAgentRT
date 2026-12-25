// logbase (F13): template normalisation, learning a baseline and checking runs against it.

#include "check.hpp"
#include "edgeagent/logbase/logbase.hpp"

#include <algorithm>
#include <string>
#include <vector>

using namespace edgeagent;
using namespace edgeagent::logbase;

namespace {

Run makeRun(int pid, std::vector<std::pair<int64_t, std::string>> lines, int64_t start = 1000) {
    Run r;
    r.pid = pid;
    r.startMs = start;
    for (auto& [t, m] : lines) r.entries.push_back(Entry{start + t, pid, false, m});
    return r;
}

// A normal run: init steps, then heartbeats every 1 s. `jitter` varies timings and numbers.
Run normalRun(int pid, int jitter, int heartbeats = 5) {
    std::vector<std::pair<int64_t, std::string>> l = {
        {0, "INFO [main] code=I010 - loading config (step 1/9)"},
        {2 + jitter, "INFO [init] code=I040 - waiting for an address on sim0 (step 4/9)"},
        {300 + 40 * jitter, "INFO [init] code=I049 - sim0 up, address 10.99.0." + std::to_string(2 + jitter) + " (" +
                                std::to_string(300 + 40 * jitter) + " ms)"},
        {310 + 40 * jitter, "INFO [init] code=I069 - certificate ok, valid until Jan  1 15:11:40 2027 GMT"},
        {320 + 40 * jitter, "INFO [init] code=I099 - ready in " + std::to_string(320 + 40 * jitter) + " ms"},
    };
    for (int i = 1; i <= heartbeats; ++i)
        l.push_back({1000 * i, "INFO [health] code=H100 - heartbeat uptime_s=" + std::to_string(i) +
                                   " fps=" + std::to_string(29 + (i + jitter) % 2) + ".9 rss_kib=" + std::to_string(18500 + 50 * jitter)});
    if (jitter % 2) l.push_back({1500, "WARN [video] code=V150 - slow frame: processing took 77 ms"});
    return makeRun(pid, l);
}

bool hasKind(const Json& r, const std::string& kind, const std::string& tmplPart = "") {
    for (const Json& d : r.find("deviations")->items())
        if (*d.findString("kind") == kind) {
            if (tmplPart.empty()) return true;
            for (const char* f : {"template", "to"})
                if (const std::string* t = d.findString(f); t && t->find(tmplPart) != std::string::npos) return true;
        }
    return false;
}

void normalizes() {
    const auto n = normalize("2026-12-02 15:23:29.364 INFO  [net-worker-1] simapp.net code=N100 - connection opened: "
                             "peer=192.168.0.177:44288 conn=12 TLSv1.3 boot 2a853f1e rss_kib=18512 fps=29.9");
    CHECK_EQ(n.tmpl, std::string("INFO [net-worker-<n>] simapp.net code=N100 - connection opened: peer=<ip> conn=<n> "
                                 "TLSv<n> boot <x> rss_kib=<n> fps=<n>"));
    CHECK_EQ(n.values.size(), static_cast<size_t>(3));
    CHECK_EQ(n.values[0].first, std::string("conn"));
    CHECK_EQ(n.values[1].first, std::string("rss_kib"));
    CHECK(n.values[2].second > 29.8 && n.values[2].second < 30.0);
    // same template for different numbers, sentence punctuation kept outside the value
    CHECK_EQ(normalize("retry 3 of 5.").tmpl, normalize("retry 4 of 5.").tmpl);
    CHECK_EQ(normalize("took 812 ms").tmpl, std::string("took <n> ms"));
}

void learnsSpineAndRanges() {
    std::vector<Run> runs = {normalRun(10, 0), normalRun(11, 1), normalRun(12, 2), normalRun(13, 3)};
    const auto r = learn(runs);
    CHECK(r.ok);
    const auto& spine = r.baseline.find("spine")->items();
    CHECK_EQ(spine.size(), static_cast<size_t>(5));  // I010, I040, I049, I069, I099; not H100 (repeated), not V150 (some runs)
    CHECK(spine[2].findString("template")->find("I049") != std::string::npos);
    CHECK_EQ(r.baseline.find("periodic")->items().size(), static_cast<size_t>(1));
    // uptime_s only rises within a run: a counter, not range-checked (a longer run stays normal)
    CHECK_EQ(r.baseline.find("counter_keys")->items().size(), static_cast<size_t>(1));
    CHECK_EQ(r.baseline.find("counter_keys")->items()[0].asString(), std::string("uptime_s"));
    const Json longRun = check(r.baseline, normalRun(15, 1, 12));
    CHECK_EQ(*longRun.findString("verdict"), std::string("normal"));
    // a rising key that steps down: its rate is below the learned range, unless the key is high_only
    Run back = normalRun(16, 1, 8);
    for (auto& e : back.entries)
        if (const auto at = e.message.find("uptime_s="); at != std::string::npos && e.tMs - back.startMs >= 5000) {
            const int i = static_cast<int>((e.tMs - back.startMs) / 1000);
            e.message.replace(at + 9, e.message.find(' ', at) - at - 9, std::to_string(i - 3));
        }
    CHECK(hasKind(check(r.baseline, back), "rate_out_of_range", "H100"));
    CheckOptions highUptime;
    highUptime.highOnly = {"uptime_s"};
    CHECK(!hasKind(check(r.baseline, back, highUptime), "rate_out_of_range"));
    CHECK(!learn({normalRun(1, 0)}).ok);  // too few runs

    // a fifth normal run is normal
    const Json ok = check(r.baseline, normalRun(14, 2));
    CHECK_EQ(*ok.findString("verdict"), std::string("normal"));
    CHECK_EQ(ok.find("spine")->find("reached")->asInt(), 5);
}

void detectsDeviations() {
    const auto b = learn({normalRun(10, 0), normalRun(11, 1), normalRun(12, 2), normalRun(13, 3)}).baseline;

    // slow network stage: I040 -> I049 takes 4 s
    Run slow = normalRun(20, 1);
    for (auto& e : slow.entries)
        if (e.message.find("I040") == std::string::npos && e.tMs - slow.startMs >= 300) e.tMs += 4000;
    const Json s = check(b, slow);
    CHECK(hasKind(s, "spine_slow", "I049"));

    // crash after the network stage: later steps missing, the run stops after I049
    Run crash = makeRun(21, {{0, "INFO [main] code=I010 - loading config (step 1/9)"},
                             {2, "INFO [init] code=I040 - waiting for an address on sim0 (step 4/9)"},
                             {300, "INFO [init] code=I049 - sim0 up, address 10.99.0.2 (300 ms)"}});
    crash.entries.push_back(Entry{crash.startMs + 310, 1, true, "edgeagent-simapp.service: Main process exited, code=dumped, status=6/ABRT"});
    const Json c = check(b, crash);
    CHECK(hasKind(c, "spine_stopped", "I069"));  // one deviation: stopped after I049, I069 never came
    CHECK(!hasKind(c, "spine_missing"));
    CHECK_EQ(*c.find("spine")->findString("last_reached"), std::string("INFO [init] code=I049 - sim<n> up, address <ip> (<n> ms)"));
    CHECK(c.find("spine")->find("then")->items().size() == 1);  // the supervisor line
    bool supervisorNovel = false;
    for (const Json& d : c.find("deviations")->items())
        if (*d.findString("kind") == "novel" && *d.findString("level") == "error") supervisorNovel = true;
    CHECK(supervisorNovel);

    // the same crashed run, checked while still young, is not "missing" yet
    CheckOptions young;
    young.nowMs = crash.startMs + 320;
    CHECK(!hasKind(check(b, crash, young), "spine_stopped"));

    // a step skipped in the middle is reported on its own
    Run skip = normalRun(23, 1);
    skip.entries.erase(skip.entries.begin() + 3);  // drop I069, keep I099
    CHECK(hasKind(check(b, skip), "spine_missing", "I069"));

    // a new error line, a retry storm, a leak, a stopped heartbeat
    Run odd = normalRun(22, 2, 8);
    odd.entries.push_back(Entry{odd.startMs + 2500, 22, false, "ERROR [fault] code=N145 - upstream connection lost (errno 113)"});
    for (int i = 0; i < 6; ++i)
        odd.entries.push_back(Entry{odd.startMs + 2600 + i, 22, false, "WARN [video] code=V150 - slow frame: processing took 90 ms"});
    for (auto& e : odd.entries)
        if (e.message.find("H100") != std::string::npos && e.tMs - odd.startMs >= 6000)
            e.message.replace(e.message.find("rss_kib=") + 8, 5, "99000");
    odd.entries.push_back(Entry{odd.startMs + 14000, 22, false, "INFO [main] code=S900 - shutdown complete"});
    const Json d = check(b, odd);
    CHECK(hasKind(d, "novel", "N145"));
    CHECK(hasKind(d, "count_high", "V150"));
    CHECK(hasKind(d, "value_out_of_range", "H100"));
    CHECK(hasKind(d, "periodic_stopped", "H100"));
    // errors are listed before infos among novel lines
    const auto& devs = d.find("deviations")->items();
    for (const Json& x : devs)
        if (*x.findString("kind") == "novel") {
            CHECK_EQ(*x.findString("level"), std::string("error"));
            break;
        }
}

void splitsJournalRuns() {
    const std::string j =
        "{\"MESSAGE\":\"Starting app...\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"1000000\"}\n"
        "{\"MESSAGE\":\"a 1\",\"_PID\":\"100\",\"__MONOTONIC_TIMESTAMP\":\"1100000\"}\n"
        "{\"MESSAGE\":\"b 2\",\"_PID\":\"100\",\"__MONOTONIC_TIMESTAMP\":\"1200000\"}\n"
        "{\"MESSAGE\":\"app.service: Main process exited, code=dumped, status=6/ABRT\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"1300000\"}\n"
        "{\"MESSAGE\":\"Started app.\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"2000000\"}\n"
        "{\"MESSAGE\":\"a 1\",\"_PID\":\"200\",\"__MONOTONIC_TIMESTAMP\":\"2100000\"}\n"
        "not json\n"
        "{\"MESSAGE\":\"b 3\",\"_PID\":\"200\",\"__MONOTONIC_TIMESTAMP\":\"2150000\"}\n";
    size_t skipped = 0;
    const auto runs = runsFromJournal(j, &skipped);
    CHECK_EQ(runs.size(), static_cast<size_t>(2));
    CHECK_EQ(skipped, static_cast<size_t>(1));
    if (runs.size() == 2) {
        CHECK_EQ(runs[0].pid, 100);
        CHECK_EQ(runs[0].entries.size(), static_cast<size_t>(4));  // Starting, a, b, exited
        CHECK(runs[0].entries[3].supervisor);
        CHECK_EQ(runs[1].pid, 200);
        CHECK_EQ(runs[1].startMs, 2000);
    }
    // Type=notify: "Started" is logged after the app's init lines, and must not open a run
    const std::string n =
        "{\"MESSAGE\":\"Starting app...\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"1000000\"}\n"
        "{\"MESSAGE\":\"init 1\",\"_PID\":\"300\",\"__MONOTONIC_TIMESTAMP\":\"1100000\"}\n"
        "{\"MESSAGE\":\"Started app.\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"1500000\"}\n"
        "{\"MESSAGE\":\"beat 1\",\"_PID\":\"300\",\"__MONOTONIC_TIMESTAMP\":\"2000000\"}\n"
        "{\"MESSAGE\":\"Stopping app...\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"3000000\"}\n"
        "{\"MESSAGE\":\"app.service: Deactivated successfully.\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"3100000\"}\n"
        "{\"MESSAGE\":\"Starting app...\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"4000000\"}\n"
        "{\"MESSAGE\":\"init 1\",\"_PID\":\"301\",\"__MONOTONIC_TIMESTAMP\":\"4100000\"}\n";
    const auto nr = runsFromJournal(n);
    CHECK_EQ(nr.size(), static_cast<size_t>(2));
    if (nr.size() == 2) {
        CHECK_EQ(nr[0].entries.size(), static_cast<size_t>(6));  // Starting, init, Started, beat, Stopping, Deactivated
        CHECK_EQ(nr[0].entries[2].message, std::string("Started app."));
        CHECK_EQ(nr[1].entries.size(), static_cast<size_t>(2));  // Starting, init
        CHECK_EQ(nr[1].startMs, 4000);
    }

    const auto text = runsFromText("2026-12-02 10:00:00.000 x START\n2026-12-02 10:00:00.250 y\n"
                                   "2026-12-02 10:00:01.000 x START\nno timestamp\n",
                                   "START");
    CHECK_EQ(text.size(), static_cast<size_t>(2));
    if (text.size() == 2) CHECK_EQ(text[0].entries[1].tMs - text[0].startMs, 250);
    {
        // at boot the service manager's "Starting" comes seconds before the app's first line: until
        // then it is a run of its own with pid 0; after a finished run it does not join that run
        const std::string boot =
            "{\"MESSAGE\":\"Starting app...\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"7300000\"}\n";
        auto b0 = runsFromJournal(boot);
        CHECK_EQ(b0.size(), static_cast<size_t>(1));
        CHECK_EQ(b0[0].pid, 0);
        const std::string restart =
            "{\"MESSAGE\":\"INFO code=I010 - init\",\"_PID\":\"300\",\"__MONOTONIC_TIMESTAMP\":\"1000000\"}\n"
            "{\"MESSAGE\":\"app.service: Deactivated successfully.\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"2000000\"}\n"
            "{\"MESSAGE\":\"Starting app...\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"3000000\"}\n";
        auto r = runsFromJournal(restart);
        CHECK_EQ(r.size(), static_cast<size_t>(2));
        CHECK_EQ(r[0].entries.size(), static_cast<size_t>(2));  // init, Deactivated
        CHECK_EQ(r[1].pid, 0);
        // "Started" after the app's init lines (Type=notify) is still the running app's run
        const std::string started =
            "{\"MESSAGE\":\"Starting app...\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"1000000\"}\n"
            "{\"MESSAGE\":\"INFO code=I099 - ready\",\"_PID\":\"400\",\"__MONOTONIC_TIMESTAMP\":\"2000000\"}\n"
            "{\"MESSAGE\":\"Started app.\",\"_PID\":\"1\",\"__MONOTONIC_TIMESTAMP\":\"2001000\"}\n";
        auto st = runsFromJournal(started);
        CHECK_EQ(st.size(), static_cast<size_t>(1));
        CHECK_EQ(st[0].entries.size(), static_cast<size_t>(3));
    }
}

}  // namespace

// A heartbeat whose text names a state: no one template is in every run, but the code is, so the
// family is periodic (a long run is not "count_high"; a freeze is "periodic_stopped"). A burst of a
// rarely seen line is still "count_high".
void countsScaleWithRunLength() {
    auto run = [](int pid, int seconds, bool running) {
        std::vector<std::pair<int64_t, std::string>> l = {
            {0, "INFO [main] code=I010 - loading config (step 1/9)"},
            {300, "INFO [init] code=I099 - ready in 300 ms"},
        };
        for (int i = 1; i <= seconds; ++i)
            l.push_back({1000 * i, std::string("INFO [health] code=H100 - heartbeat state=") + (running ? "running" : "degraded")});
        return makeRun(pid, l);
    };
    Run withRetry = run(1, 20, true);
    withRetry.entries.push_back(Entry{withRetry.startMs + 4000, 1, false, "WARN [net] code=W300 - retrying upstream"});
    const auto b = learn({withRetry, run(2, 20, false), run(3, 20, true), run(4, 5, false)}).baseline;
    // neither state's template is in every run, but the code H100 is: one periodic family
    CHECK_EQ(b.find("periodic")->items().size(), static_cast<size_t>(1));
    CHECK_EQ(*b.find("periodic")->items()[0].findString("family"), std::string("code H100"));
    CHECK(!hasKind(check(b, run(5, 600, true)), "count_high"));  // 10 min at the learned rate
    // a line seen once in the learning runs, then 30 times within 20 s: still count_high
    Run burst = run(6, 20, true);
    for (int i = 0; i < 30; ++i)
        burst.entries.push_back(Entry{burst.startMs + 5000 + i, 6, false, "WARN [net] code=W300 - retrying upstream"});
    CHECK(hasKind(check(b, burst), "count_high", "W300"));
    // the whole app freezes: no heartbeat of either state for 30 s while the run goes on
    Run frozen = run(7, 20, false);
    CheckOptions later;
    later.nowMs = frozen.startMs + 50000;
    const Json f = check(b, frozen, later);
    CHECK(hasKind(f, "periodic_stopped", "H100"));
    CHECK(!hasKind(check(b, run(8, 20, true), CheckOptions{}), "periodic_stopped"));

    // values are learned per family: a state seen in few runs still gets the family's range
    auto withRss = [&](int pid, int seconds, bool running, int rss) {
        Run r = run(pid, seconds, running);
        for (auto& e : r.entries)
            if (e.message.find("H100") != std::string::npos) e.message += " rss_kib=" + std::to_string(rss + static_cast<int>(e.tMs % 7));
        return r;
    };
    const auto b4 = learn({withRss(31, 20, false, 50000), withRss(32, 20, false, 58000), withRss(33, 20, true, 52600)}).baseline;
    CHECK(!hasKind(check(b4, withRss(34, 20, true, 60000)), "value_out_of_range"));  // above the running runs, inside the family
    CHECK(hasKind(check(b4, withRss(35, 20, true, 90000)), "value_out_of_range", "H100"));
    // below the range: a deviation unless the key is high_only (apps.d, 2026-12-21: simapp's RSS
    // drops when agentd loads its model); above it still is
    CHECK(hasKind(check(b4, withRss(36, 20, true, 30000)), "value_out_of_range", "H100"));
    CheckOptions highRss;
    highRss.highOnly = {"rss_kib"};
    CHECK(!hasKind(check(b4, withRss(37, 20, true, 30000), highRss), "value_out_of_range"));
    CHECK(hasKind(check(b4, withRss(38, 20, true, 90000), highRss), "value_out_of_range", "H100"));
    CheckOptions highOther;
    highOther.highOnly = {"fps"};
    CHECK(hasKind(check(b4, withRss(39, 20, true, 30000), highOther), "value_out_of_range", "H100"));

    // a library's buffered stdout lines (no log code) land at varying places among the app's init
    // lines: the app's coded steps stay in the spine
    auto withLib = [&](int pid, int libAt) {
        std::vector<std::pair<int64_t, std::string>> l = {
            {0, "INFO [main] code=I010 - loading config"},
            {100, "INFO [init] code=I039 - camera ok"},
            {200, "INFO [init] code=I040 - waiting for an address"},
            {300, "INFO [init] code=I049 - address ok"},
            {400, "INFO [init] code=I099 - ready"},
        };
        l.insert(l.begin() + libAt, {static_cast<int64_t>(libAt * 100 - 50), "GST_ARGUS: Available Sensor modes :"});
        l.insert(l.begin() + libAt + 1, {static_cast<int64_t>(libAt * 100 - 40), "GST_ARGUS: Running with following settings:"});
        return makeRun(pid, l);
    };
    auto withModes = [&](int pid, int libAt) {
        Run r = withLib(pid, libAt);
        for (int m = 0; m < 5; ++m)  // a burst at start, 3+ per run but not a routine
            r.entries.push_back(Entry{r.startMs + 90 + m, pid, false, "GST_ARGUS: 3280 x 2464 FR = 21 fps"});
        for (int h = 1; h <= 4; ++h) r.entries.push_back(Entry{r.startMs + 1000 * h, pid, false, "INFO [health] code=H100 - heartbeat"});
        std::stable_sort(r.entries.begin(), r.entries.end(), [](const Entry& x, const Entry& y) { return x.tMs < y.tMs; });
        return r;
    };
    const auto b5 = learn({withModes(41, 1), withModes(42, 3), withModes(43, 5)}).baseline;
    std::string spine5;
    for (const Json& st : b5.find("spine")->items()) spine5 += *st.findString("template") + "|";
    for (const char* code : {"I010", "I039", "I040", "I049", "I099"}) CHECK(spine5.find(code) != std::string::npos);
    CHECK(spine5.find("GST_ARGUS") == std::string::npos);  // the app has coded lines: library lines stay out

    // two steps written within the slack of each other may swap places: not spine_order
    {
        auto two = [&](int pid, bool swap) {
            std::vector<std::pair<int64_t, std::string>> l = {
                {0, "INFO [main] code=I010 - loading config"},
                {500, swap ? "INFO [video] code=V100 - pipeline running" : "INFO [init] code=I099 - ready"},
                {502, swap ? "INFO [init] code=I099 - ready" : "INFO [video] code=V100 - pipeline running"},
                {900, "INFO [main] code=S900 - shutdown complete"},
            };
            return makeRun(pid, l);
        };
        const auto b6 = learn({two(51, false), two(52, false), two(53, false)}).baseline;
        CHECK(!hasKind(check(b6, two(54, true)), "spine_order"));
    }

    // the shutdown step comes after the routine began (untimed): a run in progress long past the
    // learned runs' length has not "stopped"; a finished run without it has
    auto withEnd = [&](int pid, int seconds) {
        Run r = run(pid, seconds, true);
        r.entries.push_back(Entry{r.startMs + 1000 * seconds + 200, pid, false, "INFO [main] code=S900 - shutdown complete"});
        return r;
    };
    // a benign warning once per run in the steady state (fixed seed): not a spine step, so a run
    // stopped before it came is not missing it
    auto withWarn = [&](int pid, int seconds) {
        Run r = withEnd(pid, seconds);
        r.entries.push_back(Entry{r.startMs + 8500, pid, false, "WARN [video] code=V150 - slow frame: processing took 54 ms"});
        std::stable_sort(r.entries.begin(), r.entries.end(), [](const Entry& x, const Entry& y) { return x.tMs < y.tMs; });
        return r;
    };
    const auto b3 = learn({withWarn(21, 20), withWarn(22, 25), withWarn(23, 30)}).baseline;
    for (const Json& st : b3.find("spine")->items()) CHECK(st.findString("template")->find("V150") == std::string::npos);
    const Json shortRun = check(b3, withEnd(24, 5));
    CHECK(!hasKind(shortRun, "spine_missing"));
    CHECK(!hasKind(shortRun, "spine_stopped"));

    const auto b2 = learn({withEnd(11, 20), withEnd(12, 25), withEnd(13, 30)}).baseline;
    Run longRun = run(14, 600, true);
    CheckOptions running;
    running.nowMs = longRun.startMs + 600500;
    const Json longCheck = check(b2, longRun, running);
    CHECK_EQ(*longCheck.findString("verdict"), std::string("normal"));
    CHECK(hasKind(check(b2, run(15, 20, true)), "spine_stopped", "S900"));

    // 2026-12-26: systemd's CPU time of a stopped unit has more parts after a minute; not a deviation
    auto stopped = [&](int pid, int seconds, const std::string& cpu) {
        Run r = withEnd(pid, seconds);
        r.entries.push_back(Entry{r.startMs + 1000 * seconds + 300, 1, true, "app.service: Consumed " + cpu + " CPU time."});
        return r;
    };
    const auto b7 = learn({stopped(61, 20, "812ms"), stopped(62, 25, "21.5s"), stopped(63, 30, "33.938s")}).baseline;
    for (const char* cpu : {"5s", "23min 33.938s", "1h 2min 3.4s", "2d 1h 5min 7s"}) {
        const Json c = check(b7, stopped(64, 25, cpu));
        CHECK_EQ(*c.findString("verdict"), std::string("normal"));
    }
}

int main() {
    normalizes();
    learnsSpineAndRanges();
    detectsDeviations();
    countsScaleWithRunLength();
    splitsJournalRuns();
    return edgeagent::test::finish();
}
