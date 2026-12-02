#include "edgeagent/netcap/capture_dir.hpp"

#include "edgeagent/netcap/pcap.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace edgeagent::netcap {

namespace {

std::string readAll(const std::string& path, size_t maxBytes = 65536) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::string s(maxBytes, '\0');
    f.read(&s[0], static_cast<std::streamsize>(maxBytes));
    s.resize(static_cast<size_t>(f.gcount()));
    return s;
}

}  // namespace

std::string currentBootPrefix(const std::string& procRoot) {
    const std::string id = readAll(procRoot + "/sys/kernel/random/boot_id", 64);
    return id.size() >= 8 ? id.substr(0, 8) : std::string();
}

std::vector<CaptureFile> listCaptureFiles(const std::string& dir, const std::string& boot) {
    std::vector<CaptureFile> out;
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        if (n.size() <= 5 || n.compare(n.size() - 5, 5, ".pcap") != 0) continue;
        if (boot != "all" && n.rfind(boot + "-", 0) != 0) continue;
        struct stat st {};
        CaptureFile f;
        f.name = n;
        if (stat((dir + "/" + n).c_str(), &st) == 0) f.sizeBytes = st.st_size;
        out.push_back(std::move(f));
    }
    closedir(d);
    std::sort(out.begin(), out.end(), [](const CaptureFile& a, const CaptureFile& b) { return a.name < b.name; });
    return out;
}

CaptureTrace traceCaptureDir(const std::string& dir, const std::string& boot, TraceOptions options) {
    CaptureTrace r;
    if (DIR* d = opendir(dir.c_str())) {
        closedir(d);
    } else {
        r.error = "cannot open " + dir;
        return r;
    }
    std::vector<Packet> packets;
    Json files = Json::array();
    for (const auto& cf : listCaptureFiles(dir, boot)) {
        const std::string path = dir + "/" + cf.name;
        if (boot != "all") {
            const auto meta = parseJson(readAll(dir + "/" + cf.name.substr(0, cf.name.size() - 5) + ".meta.json"));
            if (meta.ok) {
                if (const Json* b = meta.value.find("boot_realtime_us"); b && b->isInt() && !options.bootRealtimeUs)
                    options.bootRealtimeUs = b->asInt();
                if (const Json* s = meta.value.find("file_start_realtime_us"); s && s->isInt() && !options.captureStartUs)
                    options.captureStartUs = s->asInt();
            }
        }
        const auto p = readPcapFile(path);
        Json f = Json::object();
        f.set("file", Json::string(cf.name));
        if (!p.ok) {
            f.set("error", Json::string(p.error));
        } else {
            f.set("tcp_packets", Json::integer(static_cast<int64_t>(p.stats.tcp)));
            packets.insert(packets.end(), p.packets.begin(), p.packets.end());
        }
        files.push(std::move(f));
    }
    r.trace = traceConnections(packets, options);
    r.trace.set("boot", Json::string(boot));
    r.trace.set("files", std::move(files));
    r.ok = true;
    return r;
}

}  // namespace edgeagent::netcap
