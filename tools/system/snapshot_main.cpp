// edgeagent-snapshot: print one system snapshot as JSON evidence.
//
//   edgeagent-snapshot [--sample-ms N] [--top N] [--proc-root DIR]
//   edgeagent-snapshot --replay BEFORE_DIR AFTER_DIR [--top N]
//
// Live mode samples procfs twice, N ms apart. Replay mode reads two recorded
// procfs trees (each with a sample.meta clock file) and must produce the same
// bytes every time: that is what makes the evidence reproducible.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

#include "edgeagent/resource/snapshot.hpp"

namespace {

void usage(const char* prog) {
    std::cerr << "usage: " << prog << " [--sample-ms N] [--top N] [--proc-root DIR]\n"
              << "       " << prog << " --replay BEFORE_DIR AFTER_DIR [--top N]\n";
}

bool parseInt(const char* text, long min, long max, long& out) {
    char* end = nullptr;
    long v = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || v < min || v > max) return false;
    out = v;
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    using namespace edgeagent::resource;

    long sampleMs = 1000;
    long topN = 5;
    std::string procRoot = "/proc";
    std::string replayBefore;
    std::string replayAfter;

    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (std::strcmp(arg, "--sample-ms") == 0) {
            const char* v = next();
            if (!v || !parseInt(v, 10, 60000, sampleMs)) return usage(argv[0]), 2;
        } else if (std::strcmp(arg, "--top") == 0) {
            const char* v = next();
            if (!v || !parseInt(v, 0, 100, topN)) return usage(argv[0]), 2;
        } else if (std::strcmp(arg, "--proc-root") == 0) {
            const char* v = next();
            if (!v) return usage(argv[0]), 2;
            procRoot = v;
        } else if (std::strcmp(arg, "--replay") == 0) {
            const char* b = next();
            const char* a = next();
            if (!b || !a) return usage(argv[0]), 2;
            replayBefore = b;
            replayAfter = a;
        } else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    SnapshotOptions options;
    options.top_n = static_cast<size_t>(topN);

    Sample before;
    Sample after;
    if (!replayBefore.empty()) {
        SampleClock cb, ca;
        if (!loadSampleClock(replayBefore + "/sample.meta", cb) ||
            !loadSampleClock(replayAfter + "/sample.meta", ca)) {
            std::cerr << "replay: missing or invalid sample.meta\n";
            return 1;
        }
        before = ProcfsReader(replayBefore).read(cb);
        after = ProcfsReader(replayAfter).read(ca);
    } else {
        ProcfsReader reader(procRoot);
        before = reader.read(systemClock());
        std::this_thread::sleep_for(std::chrono::milliseconds(sampleMs));
        after = reader.read(systemClock());
    }

    std::cout << toJson(computeSnapshot(before, after, options)) << '\n';
    return 0;
}
