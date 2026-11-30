// demo-worker: the controllable test service behind edgeagent-demo-worker.service
// (plan §7: F01 CPU runaway, F02 memory growth, F03 service crash, F12 normal).
//
//   demo-worker idle
//   demo-worker cpu THREADS            busy-loop THREADS threads (F01)
//   demo-worker mem MIB                allocate and touch MIB MiB, then hold (F02)
//   demo-worker crash CODE [DELAY_S]   exit after DELAY_S (default 1): CODE 1..125 = exit(CODE),
//                                      139 = SIGSEGV, 137 = SIGKILL, 134 = SIGABRT (F03)
//
// It is run by the evaluation harness as a transient systemd unit, e.g.
//   systemd-run --unit=edgeagent-demo-worker -p MemoryMax=800M -p Restart=no demo-worker cpu 2
// The binary name keeps /proc comm = "demo-worker", which ground truth relies on.
// Not installed: test tooling only.

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};

void onTerm(int) { g_stop.store(true); }

long parse(const char* s, long lo, long hi) {
    char* end = nullptr;
    errno = 0;
    const long v = std::strtol(s, &end, 10);
    if (errno || !end || *end || v < lo || v > hi) {
        std::fprintf(stderr, "demo-worker: bad number '%s' (%ld..%ld)\n", s, lo, hi);
        std::exit(2);
    }
    return v;
}

void idleUntilStopped() {
    while (!g_stop.load()) sleep(1);
}

int usage() {
    std::fprintf(stderr, "usage: demo-worker idle | cpu THREADS | mem MIB | crash CODE [DELAY_S]\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGTERM, onTerm);
    std::signal(SIGINT, onTerm);
    if (argc < 2) return usage();
    const std::string mode = argv[1];
    std::printf("demo-worker pid %d mode %s\n", static_cast<int>(getpid()), mode.c_str());
    std::fflush(stdout);

    if (mode == "idle") {
        idleUntilStopped();
        return 0;
    }
    if (mode == "cpu" && argc == 3) {
        const long n = parse(argv[2], 1, 6);
        std::vector<std::thread> threads;
        for (long i = 0; i < n; ++i) {
            threads.emplace_back([] {
                volatile unsigned long x = 0;
                while (!g_stop.load(std::memory_order_relaxed)) ++x;
            });
        }
        for (auto& t : threads) t.join();
        return 0;
    }
    if (mode == "mem" && argc == 3) {
        const long mib = parse(argv[2], 1, 2048);
        std::vector<std::unique_ptr<char[]>> chunks;
        const size_t chunk = 16u << 20;
        for (long done = 0; done < mib && !g_stop.load(); done += 16) {
            chunks.emplace_back(new char[chunk]);
            std::memset(chunks.back().get(), 0x5a, chunk);  // touch: count towards RSS
            usleep(50000);
        }
        std::printf("demo-worker holding %zu MiB\n", chunks.size() * 16);
        std::fflush(stdout);
        idleUntilStopped();
        return 0;
    }
    if (mode == "crash" && (argc == 3 || argc == 4)) {
        const long code = parse(argv[2], 1, 255);
        const long delay = argc == 4 ? parse(argv[3], 0, 3600) : 1;
        sleep(static_cast<unsigned>(delay));
        if (code == 139) raise(SIGSEGV);
        if (code == 137) raise(SIGKILL);
        if (code == 134) abort();
        return static_cast<int>(code);
    }
    return usage();
}
