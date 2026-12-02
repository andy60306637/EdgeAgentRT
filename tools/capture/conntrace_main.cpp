// edgeagent-conntrace: connection timeline for one service port from capture files (F14).
//
//   edgeagent-conntrace --port 8443 [--dir /var/lib/edgeagent-capture] [--boot current|all|BOOT8]
//   edgeagent-conntrace --port 8443 --file capture.pcap [--boot-realtime-us N]
//
// With --dir it reads the capture daemon's ring: the files of one boot (default: the current
// boot), in order, with that boot's time from the .meta.json files, so times are seconds since
// boot. Prints JSON (edgeagent::netcap::traceConnections). Needs no privileges beyond reading
// the files.

#include "edgeagent/json.hpp"
#include "edgeagent/netcap/conntrace.hpp"
#include "edgeagent/netcap/pcap.hpp"

#include <dirent.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace edgeagent;

namespace {

[[noreturn]] void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s --port N (--dir D [--boot current|all|BOOT8] | --file F [--boot-realtime-us N])\n", argv0);
    std::exit(2);
}

std::string readAll(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

}  // namespace

int main(int argc, char** argv) {
    long port = 0;
    std::string dir;
    std::string file;
    std::string boot = "current";
    long long bootRealtimeUs = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> std::string {
            if (i + 1 >= argc) usage(argv[0]);
            return argv[++i];
        };
        if (a == "--port") port = std::strtol(val().c_str(), nullptr, 10);
        else if (a == "--dir") dir = val();
        else if (a == "--file") file = val();
        else if (a == "--boot") boot = val();
        else if (a == "--boot-realtime-us") bootRealtimeUs = std::strtoll(val().c_str(), nullptr, 10);
        else usage(argv[0]);
    }
    if (port < 1 || port > 65535 || dir.empty() == file.empty()) usage(argv[0]);

    std::vector<std::string> paths;
    int64_t captureStartUs = 0;
    std::string bootUsed;
    if (!file.empty()) {
        paths.push_back(file);
    } else {
        if (boot == "current") boot = readAll("/proc/sys/kernel/random/boot_id").substr(0, 8);
        std::vector<std::string> names;
        if (DIR* d = opendir(dir.c_str())) {
            while (dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                if (n.size() > 5 && n.compare(n.size() - 5, 5, ".pcap") == 0 && (boot == "all" || n.rfind(boot + "-", 0) == 0))
                    names.push_back(n);
            }
            closedir(d);
        } else {
            std::fprintf(stderr, "edgeagent-conntrace: cannot open %s\n", dir.c_str());
            return 1;
        }
        std::sort(names.begin(), names.end());
        for (const auto& n : names) {
            paths.push_back(dir + "/" + n);
            const auto meta = parseJson(readAll(dir + "/" + n.substr(0, n.size() - 5) + ".meta.json"));
            if (meta.ok && boot != "all") {
                if (const Json* b = meta.value.find("boot_realtime_us"); b && b->isInt() && !bootRealtimeUs)
                    bootRealtimeUs = b->asInt();
                if (const Json* s = meta.value.find("file_start_realtime_us"); s && s->isInt() && !captureStartUs)
                    captureStartUs = s->asInt();
            }
        }
        bootUsed = boot;
    }

    std::vector<netcap::Packet> packets;
    Json files = Json::array();
    for (const auto& p : paths) {
        const auto r = netcap::readPcapFile(p);
        Json f = Json::object();
        f.set("file", Json::string(p.substr(p.rfind('/') + 1)));
        if (!r.ok) {
            f.set("error", Json::string(r.error));
        } else {
            f.set("tcp_packets", Json::integer(static_cast<int64_t>(r.stats.tcp)));
            packets.insert(packets.end(), r.packets.begin(), r.packets.end());
        }
        files.push(std::move(f));
    }

    netcap::TraceOptions o;
    o.servicePort = static_cast<uint16_t>(port);
    o.bootRealtimeUs = bootRealtimeUs;
    o.captureStartUs = captureStartUs;
    Json out = netcap::traceConnections(packets, o);
    if (!bootUsed.empty()) out.set("boot", Json::string(bootUsed));
    out.set("files", std::move(files));
    std::puts(out.dump().c_str());
    return 0;
}
