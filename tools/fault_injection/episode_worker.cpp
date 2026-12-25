// episode-worker: an ordinary small service that can turn bad on a signal (S1, docs/design/telemetry-dataset.md).
//
//   episode-worker MIB PCT LOG_S [FLAG SECONDS MODE ARGS...]
//
// Always: holds MIB MiB, uses about PCT % of one core, and logs a routine line every LOG_S seconds. While the file
// FLAG exists it also does MODE, for SECONDS (0: as long as the flag is there):
//   cpu THREADS PCT             each thread uses PCT % of a core
//   leak KIB_S MAX_MIB          allocates and touches KIB_S a second, up to MAX_MIB, and keeps it
//   write DIR KIB_S MAX_MIB     writes and syncs a file, starting over at MAX_MIB
//   hold MIB                    allocates MIB at once and keeps it
//   crash CODE DELAY_MS         an error line, then exit(CODE), or 134/137/139 = SIGABRT/SIGKILL/SIGSEGV
// A restarted worker finds the flag still there: crash with Restart= is a crash loop.
// The harness runs it as a transient unit with an ordinary name. Not installed: test tooling only.

#include <algorithm>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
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
void onTerm(int) { g_stop = true; }

int64_t nowMs() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<int64_t>(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

long number(const char* s, long lo, long hi) {
    char* end = nullptr;
    const long v = std::strtol(s, &end, 10);
    if (!*s || *end || v < lo || v > hi) {
        std::fprintf(stderr, "episode-worker: '%s' is not a number from %ld to %ld\n", s, lo, hi);
        std::exit(2);
    }
    return v;
}

// Busy for pct % of each 100 ms.
void duty(long pct, const std::atomic<bool>& stop) {
    volatile unsigned long x = 0;
    while (!stop.load(std::memory_order_relaxed)) {
        const int64_t start = nowMs();
        while (nowMs() - start < pct)
            for (int i = 0; i < 2000; ++i) ++x;
        if (pct < 100) usleep(static_cast<useconds_t>((100 - pct) * 1000));
    }
}

using Block = std::unique_ptr<char[]>;
Block touched(size_t bytes) {
    Block b(new char[bytes]);
    std::memset(b.get(), 0x5a, bytes);
    return b;
}

struct Bad {
    std::string flag;
    long seconds = 0;
    std::vector<std::string> mode;
};

void runBad(const std::vector<std::string>& m, const std::atomic<bool>& stop, std::vector<Block>& kept) {
    auto arg = [&](size_t i, long lo, long hi) { return number(m.at(i).c_str(), lo, hi); };
    if (m[0] == "cpu") {
        std::vector<std::thread> t;
        const long pct = arg(2, 1, 100);
        for (long i = arg(1, 1, 6); i > 0; --i) t.emplace_back([pct, &stop] { duty(pct, stop); });
        for (auto& one : t) one.join();
    } else if (m[0] == "leak") {
        const size_t piece = static_cast<size_t>(arg(1, 1, 65536)) * 1024;
        const size_t max = static_cast<size_t>(arg(2, 1, 1024)) << 20;
        for (size_t have = 0; !stop && have + piece <= max; have += piece) {
            kept.push_back(touched(piece));
            sleep(1);
        }
    } else if (m[0] == "hold") {
        kept.push_back(touched(static_cast<size_t>(arg(1, 1, 1024)) << 20));
    } else if (m[0] == "write") {
        const std::string path = m.at(1) + "/" + std::to_string(getpid()) + ".dat";
        const size_t piece = static_cast<size_t>(arg(2, 1, 262144)) * 1024;
        const size_t max = static_cast<size_t>(arg(3, 1, 4096)) << 20;
        constexpr size_t kChunk = 64 * 1024;  // small, or the writer's own memory gives it away
        const Block data = touched(kChunk);
        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        size_t at = 0;
        while (fd >= 0 && !stop) {
            const int64_t start = nowMs();
            bool ok = true;
            for (size_t n = 0; ok && n < piece; n += kChunk) ok = pwrite(fd, data.get(), std::min(kChunk, piece - n), static_cast<off_t>(at + n)) > 0;
            if (!ok || fdatasync(fd) != 0) break;
            at = at + 2 * piece <= max ? at + piece : 0;
            const int64_t left = 1000 - (nowMs() - start);
            if (left > 0) usleep(static_cast<useconds_t>(left * 1000));
        }
        if (fd >= 0) close(fd);
        unlink(path.c_str());
    } else if (m[0] == "crash") {
        const int code = static_cast<int>(arg(1, 1, 255));
        usleep(static_cast<useconds_t>(arg(2, 0, 600000) * 1000));
        std::printf("<3>unhandled error, giving up (%d)\n", code);
        std::fflush(stdout);
        if (code == 134 || code == 137 || code == 139) {
            const int sig = code - 128;
            signal(sig, SIG_DFL);
            raise(sig);
        }
        _exit(code);
    }
    while (!stop) usleep(100000);
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGTERM, onTerm);
    std::signal(SIGINT, onTerm);
    Bad bad;
    if (argc != 4 && argc < 7) {
        std::fprintf(stderr, "usage: episode-worker MIB PCT LOG_S [FLAG SECONDS cpu|leak|write|hold|crash ARGS...]\n");
        return 2;
    }
    const long mib = number(argv[1], 0, 512);
    const long pct = number(argv[2], 0, 50);
    const long logS = number(argv[3], 1, 3600);
    if (argc >= 7) {
        bad.flag = argv[4];
        bad.seconds = number(argv[5], 0, 86400);
        bad.mode.assign(argv + 6, argv + argc);
        const size_t want = bad.mode[0] == "write" ? 4 : bad.mode[0] == "hold" ? 2 : 3;
        const bool known = bad.mode[0] == "cpu" || bad.mode[0] == "leak" || bad.mode[0] == "write" || bad.mode[0] == "hold" ||
                           bad.mode[0] == "crash";
        if (!known || bad.mode.size() != want) {
            std::fprintf(stderr, "episode-worker: bad mode\n");
            return 2;
        }
    }
    std::vector<Block> own;
    if (mib > 0) own.push_back(touched(static_cast<size_t>(mib) << 20));
    std::thread busy;
    if (pct > 0) busy = std::thread([pct] { duty(pct, g_stop); });
    std::printf("ready\n");
    std::fflush(stdout);

    std::vector<Block> kept;
    std::atomic<bool> badStop{false};
    std::thread doing;
    int64_t since = -1;  // the flag was first seen
    int64_t nextLog = nowMs() + logS * 1000;
    long done = 0;
    while (!g_stop) {
        const int64_t now = nowMs();
        const bool flag = !bad.flag.empty() && access(bad.flag.c_str(), F_OK) == 0;
        if (flag && since < 0) {
            since = now;
            badStop = false;
            doing = std::thread([&] { runBad(bad.mode, badStop, kept); });
        } else if (doing.joinable() && (!flag || (bad.seconds > 0 && now - since >= bad.seconds * 1000))) {
            badStop = true;
            doing.join();
            kept.clear();
        }
        if (!flag) since = -1;
        if (now >= nextLog) {
            nextLog += logS * 1000;
            ++done;
            std::printf("cycle %ld done, %ld items\n", done, 10 + done * 7 % 23);
            std::fflush(stdout);
        }
        usleep(100000);
    }
    badStop = true;
    if (doing.joinable()) doing.join();
    if (busy.joinable()) busy.join();
    return 0;
}
