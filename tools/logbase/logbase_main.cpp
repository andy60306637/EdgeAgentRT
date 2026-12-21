// edgeagent-logbase: learn an application's normal log, and check a run against it (F13).
//
//   edgeagent-logbase learn --out BASELINE.json INPUT [--min-runs N] [--exclude-last]
//   edgeagent-logbase check --baseline BASELINE.json INPUT [--run last|N] [--now] [--high-only KEY,...]
//
// INPUT is one of
//   --journal FILE   `journalctl -u UNIT -o json` output ("-" = stdin); runs split per process
//   --text FILE --run-start STRING
//                    plain lines starting with "YYYY-MM-DD HH:MM:SS[.mmm]"; a line containing
//                    STRING starts a new run
// learn uses every run in the input (--exclude-last: all but the newest, e.g. a run still going).
// check prints the deviations of one run (default: the newest) as JSON; --now treats it as in
// progress at the current CLOCK_MONOTONIC time (journal timestamps use the same clock), so steps
// that are simply not due yet are not reported missing. Exit code 0 = normal, 1 = deviates, 2 = error.

#include "edgeagent/json.hpp"
#include "edgeagent/logbase/logbase.hpp"

#include <time.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>

using namespace edgeagent;

namespace {

[[noreturn]] void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s learn --out FILE (--journal FILE | --text FILE --run-start S) [--min-runs N] [--exclude-last]\n"
                 "       %s check --baseline FILE (--journal FILE | --text FILE --run-start S) [--run last|N] [--now]\n"
                 "             [--high-only KEY,...]\n",
                 argv0, argv0);
    std::exit(2);
}

std::string readInput(const std::string& path) {
    if (path == "-") return std::string(std::istreambuf_iterator<char>(std::cin), {});
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::fprintf(stderr, "edgeagent-logbase: cannot open %s\n", path.c_str());
        std::exit(2);
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) usage(argv[0]);
    const std::string cmd = argv[1];
    std::string out, baselinePath, journal, text, runStart, runSel = "last";
    size_t minRuns = 3;
    bool excludeLast = false, now = false;
    std::string highOnly;  // apps.d high_only: comma list of keys
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> std::string {
            if (i + 1 >= argc) usage(argv[0]);
            return argv[++i];
        };
        if (a == "--out") out = val();
        else if (a == "--baseline") baselinePath = val();
        else if (a == "--journal") journal = val();
        else if (a == "--text") text = val();
        else if (a == "--run-start") runStart = val();
        else if (a == "--run") runSel = val();
        else if (a == "--min-runs") minRuns = static_cast<size_t>(std::strtoul(val().c_str(), nullptr, 10));
        else if (a == "--exclude-last") excludeLast = true;
        else if (a == "--now") now = true;
        else if (a == "--high-only") highOnly = val();
        else usage(argv[0]);
    }
    if (journal.empty() == text.empty() || (!text.empty() && runStart.empty())) usage(argv[0]);

    size_t skipped = 0;
    std::vector<logbase::Run> runs =
        journal.empty() ? logbase::runsFromText(readInput(text), runStart) : logbase::runsFromJournal(readInput(journal), &skipped);

    if (cmd == "learn") {
        if (out.empty()) usage(argv[0]);
        if (excludeLast && !runs.empty()) runs.pop_back();
        logbase::LearnOptions o;
        o.minRuns = minRuns;
        const auto r = logbase::learn(runs, o);
        if (!r.ok) {
            std::fprintf(stderr, "edgeagent-logbase: %s\n", r.error.c_str());
            return 2;
        }
        std::ofstream f(out, std::ios::trunc);
        f << r.baseline.dump() << "\n";
        std::printf("learned from %zu runs: %zu spine steps, %zu templates\n", runs.size(),
                    r.baseline.find("spine")->items().size(), r.baseline.find("vocabulary")->items().size());
        return f ? 0 : 2;
    }
    if (cmd == "check") {
        if (baselinePath.empty() || runs.empty()) {
            if (runs.empty()) std::fprintf(stderr, "edgeagent-logbase: no runs in the input\n");
            usage(argv[0]);
        }
        const auto b = parseJson(readInput(baselinePath), JsonLimits{32, 1 << 20});
        if (!b.ok) {
            std::fprintf(stderr, "edgeagent-logbase: baseline: %s\n", b.error.c_str());
            return 2;
        }
        size_t idx = runs.size() - 1;
        if (runSel != "last") {
            idx = static_cast<size_t>(std::strtoul(runSel.c_str(), nullptr, 10));
            if (idx >= runs.size()) {
                std::fprintf(stderr, "edgeagent-logbase: run %zu of %zu\n", idx, runs.size());
                return 2;
            }
        }
        logbase::CheckOptions o;
        for (size_t from = 0; from <= highOnly.size() && !highOnly.empty();) {
            const size_t comma = std::min(highOnly.find(',', from), highOnly.size());
            if (comma > from) o.highOnly.insert(highOnly.substr(from, comma - from));
            from = comma + 1;
        }
        if (now) {
            timespec ts{};
            clock_gettime(CLOCK_MONOTONIC, &ts);
            o.nowMs = static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
        }
        Json result = logbase::check(b.value, runs[idx], o);
        result.set("run_index", Json::integer(static_cast<int64_t>(idx)));
        result.set("runs_in_input", Json::integer(static_cast<int64_t>(runs.size())));
        std::puts(result.dump().c_str());
        return *result.findString("verdict") == "normal" ? 0 : 1;
    }
    usage(argv[0]);
}
