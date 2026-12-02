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
#include "edgeagent/netcap/capture_dir.hpp"
#include "edgeagent/netcap/conntrace.hpp"
#include "edgeagent/netcap/pcap.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace edgeagent;

namespace {

[[noreturn]] void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s --port N (--dir D [--boot current|all|BOOT8] | --file F [--boot-realtime-us N])\n", argv0);
    std::exit(2);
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

    netcap::TraceOptions o;
    o.servicePort = static_cast<uint16_t>(port);
    o.bootRealtimeUs = bootRealtimeUs;
    Json out;
    if (!file.empty()) {
        const auto r = netcap::readPcapFile(file);
        if (!r.ok) {
            std::fprintf(stderr, "edgeagent-conntrace: %s: %s\n", file.c_str(), r.error.c_str());
            return 1;
        }
        out = netcap::traceConnections(r.packets, o);
    } else {
        if (boot == "current") boot = netcap::currentBootPrefix();
        const auto r = netcap::traceCaptureDir(dir, boot, o);
        if (!r.ok) {
            std::fprintf(stderr, "edgeagent-conntrace: %s\n", r.error.c_str());
            return 1;
        }
        out = r.trace;
    }
    std::puts(out.dump().c_str());
    return 0;
}
