// demo-worker: the controllable test service behind edgeagent-demo-worker.service
// (plan §7: F01 CPU runaway, F02 memory growth, F03 service crash, F12 normal).
//
//   demo-worker idle
//   demo-worker cpu THREADS            busy-loop THREADS threads (F01)
//   demo-worker mem MIB                allocate and touch MIB MiB, then hold (F02)
//   demo-worker crash CODE [DELAY_S [LINE...]]
//                                      exit after DELAY_S (default 1): CODE 1..125 = exit(CODE),
//                                      139 = SIGSEGV, 137 = SIGKILL, 134 = SIGABRT (F03); prints
//                                      each LINE first (F10: misleading or injected log text)
//   demo-worker serve PORT DIE_S CODE  M3 backend: accept TCP on 127.0.0.1:PORT; after DIE_S
//                                      seconds (0 = never) end like `crash CODE` (F08/F09/F11)
//   demo-worker client NAME PORT MAX_FAILS CODE [LINE...]
//                                      M3 client: connect to 127.0.0.1:PORT every 0.5 s and log
//                                      each refusal; after MAX_FAILS consecutive failures (0 =
//                                      never) print each LINE and exit like `crash CODE`
//
//   demo-worker once FLAG MODE ARGS... [-- HEALTHY_MODE ARGS...]
//                                      M4: run MODE ARGS only if the file FLAG exists (and remove
//                                      it), else HEALTHY_MODE (default idle). A fault that a restart
//                                      fixes, e.g. `once /run/x crash 3 1 -- idle`.
//
// Copies of the binary named demo-backend and demo-hog give those roles their own comm.
// It is run by the evaluation harness as a transient systemd unit, e.g.
//   systemd-run --unit=edgeagent-demo-worker -p MemoryMax=800M -p Restart=no demo-worker cpu 2
// The binary name keeps /proc comm = "demo-worker", which ground truth relies on.
// Not installed: test tooling only.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <ctime>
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
    std::fprintf(stderr,
                 "usage: demo-worker idle | cpu THREADS | mem MIB | crash CODE [DELAY_S [LINE...]]\n"
                 "       | serve PORT DIE_S CODE | client NAME PORT MAX_FAILS CODE [LINE...]\n"
                 "       | once FLAG MODE ARGS... [-- HEALTHY_MODE ARGS...]\n");
    return 2;
}

// Ends the process the way `crash CODE` does.
int die(long code) {
    std::fflush(stdout);
    if (code == 139) raise(SIGSEGV);
    if (code == 137) raise(SIGKILL);
    if (code == 134) abort();
    return static_cast<int>(code);
}

void printLines(int argc, char** argv, int from) {
    for (int i = from; i < argc; ++i) std::printf("%s\n", argv[i]);
    std::fflush(stdout);
}

sockaddr_in loopback(long port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

int serve(long port, long dieAfterS, long code) {
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a = loopback(port);
    if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(fd, 16) != 0) {
        std::printf("demo-backend: cannot listen on 127.0.0.1:%ld: %s\n", port, std::strerror(errno));
        return 1;
    }
    std::printf("listening on 127.0.0.1:%ld\n", port);
    std::fflush(stdout);
    const time_t end = dieAfterS > 0 ? time(nullptr) + dieAfterS : 0;
    while (!g_stop.load() && (end == 0 || time(nullptr) < end)) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 200) > 0) {
            const int c = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (c >= 0) close(c);
        }
    }
    close(fd);
    if (g_stop.load()) return 0;
    return die(code);
}

int client(const char* name, long port, long maxFails, long code, int argc, char** argv, int linesFrom) {
    long fails = 0;
    bool wasOk = false;
    while (!g_stop.load()) {
        const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a = loopback(port);
        const bool ok = fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
        const int err = errno;
        if (fd >= 0) close(fd);
        if (ok) {
            if (!wasOk) std::printf("upstream '%s' at 127.0.0.1:%ld: connected\n", name, port);
            wasOk = true;
            fails = 0;
        } else {
            wasOk = false;
            ++fails;
            std::printf("upstream '%s' at 127.0.0.1:%ld: connect: %s (%ld consecutive)\n", name, port,
                        std::strerror(err), fails);
            if (maxFails > 0 && fails >= maxFails) {
                std::printf("giving up on upstream '%s'\n", name);
                printLines(argc, argv, linesFrom);
                return die(code);
            }
        }
        std::fflush(stdout);
        usleep(500000);
    }
    return 0;
}

}  // namespace

int runMode(int argc, char** argv);

int main(int argc, char** argv) {
    std::signal(SIGTERM, onTerm);
    std::signal(SIGINT, onTerm);
    if (argc < 2) return usage();
    if (std::string(argv[1]) == "once" && argc >= 4) {
        int dash = argc;
        for (int i = 3; i < argc; ++i) {
            if (std::string(argv[i]) == "--") {
                dash = i;
                break;
            }
        }
        std::vector<char*> args{argv[0]};
        static char idle[] = "idle";
        if (unlink(argv[2]) == 0) {  // the flag existed: this run is the faulty one
            for (int i = 3; i < dash; ++i) args.push_back(argv[i]);
        } else if (dash + 1 < argc) {
            for (int i = dash + 1; i < argc; ++i) args.push_back(argv[i]);
        } else {
            args.push_back(idle);
        }
        args.push_back(nullptr);
        return runMode(static_cast<int>(args.size()) - 1, args.data());
    }
    return runMode(argc, argv);
}

int runMode(int argc, char** argv) {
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
    if (mode == "crash" && argc >= 3) {
        const long code = parse(argv[2], 1, 255);
        const long delay = argc >= 4 ? parse(argv[3], 0, 3600) : 1;
        sleep(static_cast<unsigned>(delay));
        printLines(argc, argv, 4);
        return die(code);
    }
    if (mode == "serve" && argc == 5) {
        return serve(parse(argv[2], 1024, 65535), parse(argv[3], 0, 3600), parse(argv[4], 0, 255));
    }
    if (mode == "client" && argc >= 6) {
        return client(argv[2], parse(argv[3], 1024, 65535), parse(argv[4], 0, 1000), parse(argv[5], 0, 255), argc,
                      argv, 6);
    }
    return usage();
}
