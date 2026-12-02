#pragma once

// Reads the capture daemon's ring directory (edgeagent-capture): the files of one boot, in order,
// with that boot's time from the .meta.json files, and traces one service port over them.
// Shared by edgeagent-conntrace and agentd's connection monitor.

#include "edgeagent/json.hpp"
#include "edgeagent/netcap/conntrace.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace edgeagent::netcap {

// The first 8 characters of /proc/sys/kernel/random/boot_id ("" if unreadable): the prefix of the
// capture files written in this boot.
std::string currentBootPrefix(const std::string& procRoot = "/proc");

struct CaptureFile {
    std::string name;  // file name in the directory
    int64_t sizeBytes = 0;
};

// The .pcap files of `boot` (8 characters, or "all") in `dir`, oldest first.
std::vector<CaptureFile> listCaptureFiles(const std::string& dir, const std::string& boot);

// traceConnections over the files of `boot`, with the boot time from their metadata (boot != "all").
// Adds "boot" and "files" (name, tcp_packets or error). `ok` is false when the directory cannot be
// read.
struct CaptureTrace {
    bool ok = false;
    std::string error;
    Json trace;
};
CaptureTrace traceCaptureDir(const std::string& dir, const std::string& boot, TraceOptions options);

}  // namespace edgeagent::netcap
