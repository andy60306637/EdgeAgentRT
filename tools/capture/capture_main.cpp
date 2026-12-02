// edgeagent-capture: header-only packet capture for the connection analyser (F14).
//
//   edgeagent-capture --port 8443 [--port N ...] [--dir /var/lib/edgeagent-capture]
//                     [--interface any] [--snaplen 128] [--file-kib 4096] [--files 8]
//
// Runs as its own user with only CAP_NET_RAW (deploy/systemd/edgeagent-capture.service), starts
// before the network is configured (Before=network-pre.target), and writes classic pcap files:
//   <dir>/<boot8>-<seq>.pcap         TCP packets to or from the given ports, snaplen bytes each
//                                    (IP + TCP headers and the first TLS record header; payload
//                                    beyond that is never stored)
//   <dir>/<boot8>-<seq>.meta.json    boot id, CLOCK_REALTIME at boot, filter, snaplen
// The ring keeps at most --files files, oldest removed first, except the first file of the current
// boot: that is the window in which a peer meets a freshly rebooted host, which F14 is about.
// Files are flushed after every batch so the analyser can read them while capture continues.

#include "edgeagent/runtime/notify.hpp"

#include <dirent.h>
#include <poll.h>
#include <pcap/pcap.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};
void onSignal(int) { g_stop.store(true); }

int64_t clockUs(clockid_t id) {
    timespec ts{};
    clock_gettime(id, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

std::string bootId() {
    std::ifstream f("/proc/sys/kernel/random/boot_id");
    std::string s;
    std::getline(f, s);
    return s;
}

struct Options {
    std::string dir = "/var/lib/edgeagent-capture";
    std::string iface = "any";
    std::vector<int> ports;
    int snaplen = 128;
    long fileKib = 4096;
    int files = 8;
};

[[noreturn]] void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s --port N [--port N ...] [--dir D] [--interface IF] [--snaplen N] [--file-kib N] [--files N]\n",
                 argv0);
    std::exit(2);
}

long num(const char* s, long lo, long hi, const char* argv0) {
    char* e = nullptr;
    errno = 0;
    const long v = std::strtol(s, &e, 10);
    if (errno || !e || *e || v < lo || v > hi) usage(argv0);
    return v;
}

// Capture files in the directory, oldest first (by modification time, then name).
std::vector<std::string> listPcaps(const std::string& dir) {
    std::vector<std::pair<std::pair<int64_t, std::string>, std::string>> v;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.size() < 6 || n.compare(n.size() - 5, 5, ".pcap") != 0) continue;
            struct stat st {};
            if (stat((dir + "/" + n).c_str(), &st) != 0) continue;
            v.push_back({{static_cast<int64_t>(st.st_mtime), n}, n});
        }
        closedir(d);
    }
    std::sort(v.begin(), v.end());
    std::vector<std::string> out;
    for (auto& x : v) out.push_back(x.second);
    return out;
}

void prune(const Options& o, const std::string& keepFirst, const std::string& current) {
    auto all = listPcaps(o.dir);
    size_t excess = all.size() > static_cast<size_t>(o.files) ? all.size() - static_cast<size_t>(o.files) : 0;
    for (const auto& n : all) {
        if (!excess) break;
        if (n == keepFirst || n == current) continue;
        const std::string base = n.substr(0, n.size() - 5);
        unlink((o.dir + "/" + n).c_str());
        unlink((o.dir + "/" + base + ".meta.json").c_str());
        --excess;
    }
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) usage(argv[0]);
            return argv[++i];
        };
        if (a == "--port") o.ports.push_back(static_cast<int>(num(val(), 1, 65535, argv[0])));
        else if (a == "--dir") o.dir = val();
        else if (a == "--interface") o.iface = val();
        else if (a == "--snaplen") o.snaplen = static_cast<int>(num(val(), 64, 1500, argv[0]));
        else if (a == "--file-kib") o.fileKib = num(val(), 64, 1 << 20, argv[0]);
        else if (a == "--files") o.files = static_cast<int>(num(val(), 2, 1000, argv[0]));
        else usage(argv[0]);
    }
    if (o.ports.empty()) usage(argv[0]);

    edgeagent::runtime::SystemdNotifier notifier;  // before anything else touches the environment
    std::signal(SIGTERM, onSignal);
    std::signal(SIGINT, onSignal);
    umask(027);
    mkdir(o.dir.c_str(), 0750);

    std::string filter = "tcp and (";
    for (size_t i = 0; i < o.ports.size(); ++i) filter += (i ? " or port " : "port ") + std::to_string(o.ports[i]);
    filter += ")";

    char err[PCAP_ERRBUF_SIZE] = {0};
    pcap_t* pc = pcap_create(o.iface.c_str(), err);
    if (!pc) {
        std::fprintf(stderr, "edgeagent-capture: %s\n", err);
        return 1;
    }
    pcap_set_snaplen(pc, o.snaplen);
    pcap_set_promisc(pc, 0);
    pcap_set_timeout(pc, 500);
    pcap_set_buffer_size(pc, 1 << 20);
    if (pcap_activate(pc) < 0) {
        std::fprintf(stderr, "edgeagent-capture: activate %s: %s\n", o.iface.c_str(), pcap_geterr(pc));
        return 1;
    }
    bpf_program prog{};
    if (pcap_compile(pc, &prog, filter.c_str(), 1, PCAP_NETMASK_UNKNOWN) != 0 || pcap_setfilter(pc, &prog) != 0) {
        std::fprintf(stderr, "edgeagent-capture: filter '%s': %s\n", filter.c_str(), pcap_geterr(pc));
        return 1;
    }
    pcap_freecode(&prog);
    // Our own poll with a timeout: with TPACKET_V3, a blocking pcap_dispatch waits in poll() with
    // no timeout while no packet arrives, so SIGTERM and the watchdog would not be serviced on a
    // quiet port (seen on the device: the unit hung in "deactivating").
    if (pcap_setnonblock(pc, 1, err) != 0) {
        std::fprintf(stderr, "edgeagent-capture: nonblock: %s\n", err);
        return 1;
    }
    const int pfd = pcap_get_selectable_fd(pc);

    const std::string boot = bootId();
    const std::string boot8 = boot.substr(0, 8);
    const int64_t bootRealtimeUs = clockUs(CLOCK_REALTIME) - clockUs(CLOCK_BOOTTIME);
    int seq = 0;
    std::string firstOfBoot;
    std::string current;
    pcap_dumper_t* dump = nullptr;

    auto openNext = [&]() -> bool {
        if (dump) pcap_dump_close(dump);
        char name[64];
        std::snprintf(name, sizeof name, "%s-%06d", boot8.c_str(), seq++);
        current = std::string(name) + ".pcap";
        if (firstOfBoot.empty()) firstOfBoot = current;
        dump = pcap_dump_open(pc, (o.dir + "/" + current).c_str());
        if (!dump) {
            std::fprintf(stderr, "edgeagent-capture: %s\n", pcap_geterr(pc));
            return false;
        }
        std::ofstream meta(o.dir + "/" + name + ".meta.json", std::ios::trunc);
        meta << "{\"boot_id\":\"" << boot << "\",\"boot_realtime_us\":" << bootRealtimeUs
             << ",\"file_start_realtime_us\":" << clockUs(CLOCK_REALTIME) << ",\"interface\":\"" << o.iface
             << "\",\"filter\":\"" << filter << "\",\"snaplen\":" << o.snaplen << "}\n";
        prune(o, firstOfBoot, current);
        return true;
    };
    if (!openNext()) return 1;

    std::printf("edgeagent-capture: %s, filter \"%s\", snaplen %d, ring %d x %ld KiB in %s, boot %s\n", o.iface.c_str(),
                filter.c_str(), o.snaplen, o.files, o.fileKib, o.dir.c_str(), boot8.c_str());
    std::fflush(stdout);
    notifier.send("READY=1");

    const int64_t watchdogEveryMs = notifier.watchdogMs() > 0 ? notifier.watchdogMs() / 3 : 0;
    int64_t nextWatchdog = 0;
    int64_t nextStats = clockUs(CLOCK_MONOTONIC) + 600LL * 1000000;
    while (!g_stop.load()) {
        pollfd pp{pfd, POLLIN, 0};
        poll(&pp, 1, 500);
        const int n = pcap_dispatch(pc, 256, pcap_dump, reinterpret_cast<u_char*>(dump));
        if (n < 0 && n != PCAP_ERROR_BREAK) {
            std::fprintf(stderr, "edgeagent-capture: %s\n", pcap_geterr(pc));
            break;
        }
        pcap_dump_flush(dump);
        if (pcap_dump_ftell64(dump) > o.fileKib * 1024 && !openNext()) break;
        const int64_t nowMs = clockUs(CLOCK_MONOTONIC) / 1000;
        if (watchdogEveryMs && nowMs >= nextWatchdog) {
            notifier.send("WATCHDOG=1");
            nextWatchdog = nowMs + watchdogEveryMs;
        }
        if (clockUs(CLOCK_MONOTONIC) >= nextStats) {
            pcap_stat st{};
            if (pcap_stats(pc, &st) == 0)
                std::printf("edgeagent-capture: received %u, dropped %u (buffer), %u (interface)\n", st.ps_recv,
                            st.ps_drop, st.ps_ifdrop);
            std::fflush(stdout);
            nextStats = clockUs(CLOCK_MONOTONIC) + 600LL * 1000000;
        }
    }
    notifier.send("STOPPING=1");
    if (dump) pcap_dump_close(dump);
    pcap_close(pc);
    return 0;
}
