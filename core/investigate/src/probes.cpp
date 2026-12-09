#include "edgeagent/investigate/probes.hpp"

#include <dirent.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/timex.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "edgeagent/tools/registry.hpp"

namespace edgeagent::investigate {

namespace {

Json str(std::string s) { return Json::string(std::move(s)); }

bool readFile(const std::string& path, std::string& out, size_t maxBytes = 1 << 20) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(maxBytes, '\0');
    f.read(&out[0], static_cast<std::streamsize>(maxBytes));
    out.resize(static_cast<size_t>(f.gcount()));
    return !f.bad();
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

// A one-line sysfs attribute; "" when unreadable (e.g. carrier of a down link: EINVAL).
std::string attr(const std::string& path) {
    std::string s;
    return readFile(path, s, 4096) ? trim(s) : std::string();
}

bool exists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0;
}

std::vector<std::string> listDir(const std::string& dir) {
    std::vector<std::string> out;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n != "." && n != "..") out.push_back(n);
        }
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> defaultAddresses(const std::string& iface) {
    std::vector<std::string> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || iface != a->ifa_name) continue;
        char buf[INET6_ADDRSTRLEN] = {};
        if (a->ifa_addr->sa_family == AF_INET) {
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr, buf, sizeof buf);
        } else if (a->ifa_addr->sa_family == AF_INET6) {
            inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(a->ifa_addr)->sin6_addr, buf, sizeof buf);
        } else {
            continue;
        }
        out.emplace_back(buf);
    }
    freeifaddrs(list);
    return out;
}

int defaultKernelClockSynced() {
    timex t {};
    const int state = adjtimex(&t);  // modes = 0: read only
    if (state < 0) return -1;
    return (state == TIME_ERROR || (t.status & STA_UNSYNC)) ? 0 : 1;
}

// Listening TCP ports from /proc/net/tcp{,6} (state 0A), each with the listening socket's uid
// (-1 if the line has none).
std::map<int, long> listeningPorts(const std::string& procRoot) {
    std::map<int, long> out;
    for (const char* f : {"/net/tcp", "/net/tcp6"}) {
        std::string s;
        if (!readFile(procRoot + f, s, 4 << 20)) continue;
        std::istringstream in(s);
        std::string line;
        std::getline(in, line);  // header
        while (std::getline(in, line)) {
            std::istringstream ls(line);
            std::string sl, local, remote, state, queues, timer, retr, uid;
            if (!(ls >> sl >> local >> remote >> state)) continue;
            if (state != "0A") continue;
            const auto colon = local.rfind(':');
            if (colon == std::string::npos) continue;
            long u = -1;
            if ((ls >> queues >> timer >> retr >> uid) && !uid.empty() && std::all_of(uid.begin(), uid.end(), ::isdigit))
                u = std::strtol(uid.c_str(), nullptr, 10);
            const int port = static_cast<int>(std::strtol(local.c_str() + colon + 1, nullptr, 16));
            if (!out.count(port) || out[port] < 0) out[port] = u;
        }
    }
    return out;
}

std::string defaultRouteIface(const std::string& procRoot) {
    std::string s;
    if (!readFile(procRoot + "/net/route", s, 1 << 20)) return {};
    std::istringstream in(s);
    std::string line;
    std::getline(in, line);
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string iface, dest, gw, flags;
        if ((ls >> iface >> dest >> gw >> flags) && dest == "00000000") return iface;
    }
    return {};
}

std::vector<std::string> wordsOf(const std::string& text) {
    std::vector<std::string> out;
    std::string w;
    for (char c : text) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
            w.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        } else if (!w.empty()) {
            out.push_back(w);
            w.clear();
        }
    }
    if (!w.empty()) out.push_back(w);
    return out;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool reportsProblem(const std::string& line) {
    const std::string l = lower(line);
    for (const char* w : {"error", "fail", "timeout", "timed out", "out of memory", "oom-kill", "killed process",
                          "i/o error", "not responding", "watchdog"}) {
        if (l.find(w) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

namespace {
std::map<std::string, std::set<std::string>>& extraAreaWords() {
    static std::map<std::string, std::set<std::string>> words;
    return words;
}
std::map<std::string, std::set<std::string>>& extraAreaPhrases() {
    static std::map<std::string, std::set<std::string>> phrases;
    return phrases;
}
}  // namespace

void addAreaWord(const std::string& area, const std::string& word) {
    std::string w;
    for (char c : word) w.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (w.empty()) return;
    extraAreaWords()[area].insert(w);
    // a log template has the number replaced (sim0 -> sim<n>), so its word is the stem
    std::string stem = w;
    while (!stem.empty() && std::isdigit(static_cast<unsigned char>(stem.back()))) stem.pop_back();
    if (stem.size() >= 2 && stem != w) extraAreaWords()[area].insert(stem);
}

void addAreaPhrase(const std::string& area, const std::string& phrase) {
    if (phrase.size() >= 4) extraAreaPhrases()[area].insert(phrase);
}

std::vector<std::string> areasOf(const std::string& text) {
    static const std::set<std::string> network = {
        "network", "interface", "link", "carrier", "ethernet", "peer", "peers", "connection", "connections",
        "connect", "connected", "socket", "listen", "listening", "tls", "ssl", "https", "http", "handshake",
        "dns", "route", "netdev", "tcp", "udp", "nic", "phy"};
    static const std::set<std::string> time = {"clock", "ntp", "timesync", "timesyncd", "certificate", "cert",
                                               "expired", "rtc", "synchronised", "synchronized", "unsynchronised"};
    static const std::set<std::string> storage = {"storage", "disk", "volume", "filesystem", "space", "writable",
                                                  "mount", "mmc", "mmcblk", "nvme", "ext4", "inode", "inodes",
                                                  "blk", "sector", "partition"};
    static const std::set<std::string> video = {"video", "camera", "sensor", "frame", "frames", "fps",
                                                "pipeline", "gst", "gstreamer", "v4l2", "csi", "nvcsi", "argus",
                                                "imx219", "imx477", "vi5", "isp", "capture"};
    static const std::set<std::string> memory = {"memory", "rss", "oom", "leak", "alloc", "allocation", "heap",
                                                 "swap", "mib", "rss_kib", "malloc"};
    std::vector<std::string> out;
    auto add = [&](const char* a) {
        if (std::find(out.begin(), out.end(), a) == out.end()) out.push_back(a);
    };
    for (const auto& w : wordsOf(text)) {
        if (network.count(w) || w.rfind("eth", 0) == 0 || w.rfind("enp", 0) == 0 || w.rfind("wlan", 0) == 0)
            add("network");
        if (time.count(w)) add("time");
        if (time.count(w) && (w == "certificate" || w == "cert")) add("network");
        if (storage.count(w)) add("storage");
        if (video.count(w) || w.rfind("video", 0) == 0) add("video");
        if (memory.count(w)) add("memory");
        for (const auto& [area, words] : extraAreaWords())
            if (words.count(w)) add(area.c_str());
    }
    for (const auto& [area, phrases] : extraAreaPhrases())
        for (const auto& ph : phrases)
            if (text.find(ph) != std::string::npos) add(area.c_str());
    return out;
}

Json probeNetwork(const ProbeEnv& env, const std::string& iface, const std::vector<int>& ports, long ownerUid) {
    Json out = Json::object();
    Json findings = Json::array();
    bool abnormal = false;
    auto problem = [&](std::string s) {
        abnormal = true;
        findings.push(str(std::move(s)));
    };
    out.set("interface", str(iface));
    const std::string base = env.sysRoot + "/class/net/" + iface;
    if (iface.empty() || !exists(base)) {
        out.set("present", Json::boolean(false));
        problem("interface " + iface + " does not exist");
    } else {
        out.set("present", Json::boolean(true));
        const std::string oper = attr(base + "/operstate");
        const std::string flagsText = attr(base + "/flags");
        const long flags = flagsText.empty() ? 0 : std::strtol(flagsText.c_str(), nullptr, 0);
        const bool up = (flags & IFF_UP) != 0;
        const std::string carrier = attr(base + "/carrier");
        out.set("admin_up", Json::boolean(up));
        out.set("operstate", str(oper));
        out.set("carrier", carrier.empty() ? Json() : Json::boolean(carrier == "1"));
        if (!up) problem("interface " + iface + " is administratively down");
        else if (carrier == "0") problem("interface " + iface + " has no carrier");
        // A dummy or loopback interface reports operstate "unknown" while working.
        else if (oper == "down" || oper == "lowerlayerdown") problem("interface " + iface + " is " + oper);
        Json stats = Json::object();
        for (const char* k : {"rx_packets", "tx_packets", "rx_errors", "tx_errors", "rx_dropped", "tx_dropped"}) {
            const std::string v = attr(base + "/statistics/" + k);
            if (!v.empty()) stats.set(k, Json::integer(std::strtoll(v.c_str(), nullptr, 10)));
        }
        out.set("statistics", std::move(stats));
        const auto addrs = env.addresses ? env.addresses(iface) : defaultAddresses(iface);
        Json a = Json::array();
        for (const auto& x : addrs) a.push(str(x));
        out.set("addresses", std::move(a));
        if (up && addrs.empty()) problem("interface " + iface + " has no address");
    }
    const std::string route = defaultRouteIface(env.procRoot);
    out.set("default_route_interface", route.empty() ? Json() : str(route));
    if (!ports.empty()) {
        const auto listening = listeningPorts(env.procRoot);
        Json p = Json::array();
        for (int port : ports) {
            const auto it = listening.find(port);
            const bool l = it != listening.end();
            Json e = Json::object().set("port", Json::integer(port)).set("listening", Json::boolean(l));
            if (l && it->second >= 0) e.set("listener_uid", Json::integer(it->second));
            // Another user holds the application's port: the application cannot bind it.
            const bool other = l && ownerUid >= 0 && it->second >= 0 && it->second != ownerUid;
            if (other) {
                e.set("held_by_other", Json::boolean(true));
                problem("TCP port " + std::to_string(port) + " is held by uid " + std::to_string(it->second) +
                        ", not by the application's user (uid " + std::to_string(ownerUid) + ")");
            }
            p.push(std::move(e));
            // Not a network problem: whether the application listens is the application's state.
            if (!l) findings.push(str("nothing listens on TCP port " + std::to_string(port)));
        }
        out.set("ports", std::move(p));
    }
    out.set("status", str(abnormal ? "abnormal" : "normal"));
    out.set("findings", std::move(findings));
    return out;
}

namespace {

// One line of /proc/self/mountinfo: the mount point, the file system type and whether the file
// system itself (the superblock, after " - ") is read-only. The per-mount options are not used:
// agentd runs with ProtectSystem=strict, so in its own mount namespace / is a read-only bind of a
// read-write file system (C1 held-out results, 2026-12-04).
struct MountEntry {
    std::string point, fstype;
    bool superReadOnly = false;
};

std::string unescapeMount(const std::string& s) {  // mountinfo escapes space, tab, newline, \ as \ooo
    std::string r;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 3 < s.size() && std::isdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isdigit(static_cast<unsigned char>(s[i + 2])) && std::isdigit(static_cast<unsigned char>(s[i + 3]))) {
            r.push_back(static_cast<char>((s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0')));
            i += 3;
        } else {
            r.push_back(s[i]);
        }
    }
    return r;
}

std::vector<MountEntry> readMountInfo(const ProbeEnv& env) {
    std::vector<MountEntry> v;
    std::string text;
    if (!readFile(env.procRoot + "/self/mountinfo", text, 1 << 20)) return v;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::vector<std::string> f;
        std::string w;
        while (ls >> w) f.push_back(w);
        size_t sep = 0;
        for (size_t i = 6; i < f.size(); ++i)
            if (f[i] == "-") {
                sep = i;
                break;
            }
        if (sep == 0 || sep + 3 >= f.size()) continue;  // fields 0-5, optional fields, "-", type, source, super options
        MountEntry e;
        e.point = unescapeMount(f[4]);
        e.fstype = f[sep + 1];
        std::istringstream opts(f[sep + 3]);
        std::string o;
        while (std::getline(opts, o, ','))
            if (o == "ro") e.superReadOnly = true;
        v.push_back(std::move(e));
    }
    return v;
}

}  // namespace

Json probeStorage(const ProbeEnv& env, const std::vector<std::string>& paths) {
    Json out = Json::object();
    Json findings = Json::array();
    bool abnormal = false;
    const std::vector<MountEntry> mounts = readMountInfo(env);
    // The configured paths and every mount below them: a file system mounted under the app's
    // storage path (a full or read-only volume on its data directory) is where it writes, and the
    // configured path's own file system says nothing about it.
    std::vector<std::string> checked;
    auto add = [&checked](const std::string& x) {
        if (std::find(checked.begin(), checked.end(), x) == checked.end()) checked.push_back(x);
    };
    for (const auto& path : paths) {
        add(path);
        const std::string base = path.size() > 1 && path.back() == '/' ? path.substr(0, path.size() - 1) : path;
        for (const auto& m : mounts)
            if (base != "/" && m.point.size() > base.size() && m.point.rfind(base + "/", 0) == 0) add(m.point);
    }
    Json list = Json::array();
    for (const auto& path : checked) {
        Json p = Json::object();
        p.set("path", str(path));
        struct statvfs v {};
        if (statvfs(path.c_str(), &v) != 0) {
            if (errno == EACCES) {  // agentd's own permissions: says nothing about the storage
                p.set("inspected", Json::boolean(false));
                findings.push(str(path + " cannot be inspected by agentd (permission)"));
            } else {
                p.set("present", Json::boolean(false));
                abnormal = true;
                findings.push(str(path + " does not exist or cannot be read"));
            }
            list.push(std::move(p));
            continue;
        }
        const double total = static_cast<double>(v.f_blocks) * static_cast<double>(v.f_frsize);
        const double avail = static_cast<double>(v.f_bavail) * static_cast<double>(v.f_frsize);
        const double freePct = total > 0 ? 100.0 * avail / total : 0;
        const double inodePct = v.f_files > 0 ? 100.0 * static_cast<double>(v.f_favail) / static_cast<double>(v.f_files) : 100;
        bool ro = (v.f_flag & ST_RDONLY) != 0;  // agentd's own view; replaced below when mountinfo is readable
        p.set("present", Json::boolean(true));
        p.set("total_mib", Json::integer(static_cast<int64_t>(total / 1048576)));
        p.set("free_mib", Json::integer(static_cast<int64_t>(avail / 1048576)));
        p.set("free_pct", Json::number(freePct, 1));
        p.set("inodes_free_pct", Json::number(inodePct, 1));
        // The mount it lives on: the longest mount point that prefixes the path (the last one listed
        // when mounts are stacked). Read-only means the file system itself is.
        const MountEntry* best = nullptr;
        for (const auto& m : mounts) {
            const std::string& mp = m.point;
            const bool prefix = path == mp || (path.rfind(mp, 0) == 0 && (mp == "/" || path[mp.size()] == '/'));
            if (prefix && (!best || mp.size() >= best->point.size())) best = &m;
        }
        if (best) {
            ro = best->superReadOnly;
            p.set("mount", str(best->point)).set("fstype", str(best->fstype));
        }
        p.set("read_only", Json::boolean(ro));
        // Pseudo file systems without blocks (e.g. an empty tmpfs reports blocks) still count.
        if (ro) {
            abnormal = true;
            findings.push(str(path + " is on a read-only file system"));
        }
        if (total > 0 && (freePct < 5.0 || avail < 16.0 * 1048576)) {
            abnormal = true;
            findings.push(str(path + " has " + std::to_string(static_cast<int64_t>(avail / 1048576)) + " MiB free"));
        }
        if (inodePct < 5.0) {
            abnormal = true;
            findings.push(str(path + " has few free inodes"));
        }
        list.push(std::move(p));
    }
    out.set("paths", std::move(list));
    out.set("status", str(abnormal ? "abnormal" : "normal"));
    out.set("findings", std::move(findings));
    return out;
}

Json probeVideo(const ProbeEnv& env, const std::string& cameraI2c) {
    Json out = Json::object();
    Json findings = Json::array();
    bool abnormal = false;
    Json devs = Json::array();
    for (const auto& n : listDir(env.sysRoot + "/class/video4linux")) {
        Json d = Json::object();
        d.set("node", str(n));
        d.set("name", str(attr(env.sysRoot + "/class/video4linux/" + n + "/name")));
        d.set("dev_present", Json::boolean(exists(env.devRoot + "/" + n)));
        devs.push(std::move(d));
    }
    if (devs.items().empty()) {
        abnormal = true;
        findings.push(str("no video device"));
    }
    out.set("devices", std::move(devs));
    if (!cameraI2c.empty()) {
        const std::string dev = env.sysRoot + "/bus/i2c/devices/" + cameraI2c;
        const bool present = exists(dev);
        const bool bound = present && exists(dev + "/driver");
        Json c = Json::object();
        c.set("i2c", str(cameraI2c)).set("present", Json::boolean(present)).set("driver_bound", Json::boolean(bound));
        if (present) c.set("name", str(attr(dev + "/name")));
        out.set("camera", std::move(c));
        if (!present) {
            abnormal = true;
            findings.push(str("camera I2C device " + cameraI2c + " does not exist"));
        } else if (!bound) {
            abnormal = true;
            findings.push(str("camera I2C device " + cameraI2c + " has no driver bound"));
        }
    }
    out.set("status", str(abnormal ? "abnormal" : "normal"));
    out.set("findings", std::move(findings));
    return out;
}

Json probeTime(const ProbeEnv& env, int64_t minWallS) {
    Json out = Json::object();
    Json findings = Json::array();
    bool abnormal = false;
    const int64_t now = env.wallClockS ? env.wallClockS() : static_cast<int64_t>(std::time(nullptr));
    const bool flag = exists(env.runRoot + "/systemd/timesync/synchronized");
    const int kernel = env.kernelClockSynced ? env.kernelClockSynced() : defaultKernelClockSynced();
    out.set("timesyncd_synchronized", Json::boolean(flag));
    out.set("kernel_synchronized", kernel < 0 ? Json() : Json::boolean(kernel == 1));
    if (!flag && kernel != 1) {
        abnormal = true;
        findings.push(str("the system clock is not synchronised"));
    }
    const std::string rtc = attr(env.sysRoot + "/class/rtc/rtc0/since_epoch");
    if (!rtc.empty()) {
        const int64_t r = std::strtoll(rtc.c_str(), nullptr, 10);
        out.set("rtc_present", Json::boolean(true));
        out.set("rtc_minus_system_s", Json::integer(r - now));
        if (std::llabs(r - now) > 60) {
            abnormal = true;
            findings.push(str("the RTC and the system clock differ by " + std::to_string(r - now) + " s"));
        }
    } else {
        out.set("rtc_present", Json::boolean(false));
    }
    if (now < minWallS) {
        abnormal = true;
        findings.push(str("the system clock is before this software was built"));
    }
    std::string up;
    if (readFile(env.procRoot + "/uptime", up, 256)) out.set("uptime_s", Json::integer(std::strtoll(up.c_str(), nullptr, 10)));
    out.set("system_time_s", Json::integer(now));
    out.set("status", str(abnormal ? "abnormal" : "normal"));
    out.set("findings", std::move(findings));
    return out;
}

Json probeKernelLog(const ProbeEnv& env, const std::string& area, int maxLines, int64_t sinceMs, int64_t deadlineMs) {
    Json out = Json::object();
    out.set("area", str(area));
    out.set("untrusted", Json::boolean(true));
    const auto r = tools::runCapture({env.journalctl, "-k", "-b", "-o", "short-monotonic", "--no-pager", "-q", "-n", "3000"},
                                     deadlineMs, env.cancel, 1 << 20);
    if (!r.error.empty() || !r.exited || r.exit_code != 0) {
        out.set("status", str("unknown"));
        out.set("error", str(r.timed_out ? "journalctl timed out" : r.error.empty() ? "journalctl failed" : r.error));
        out.set("findings", Json::array());
        return out;
    }
    std::vector<std::pair<int64_t, std::string>> hits;
    std::istringstream in(r.out);
    std::string line;
    while (std::getline(in, line)) {
        // "[   12.345678] host kernel: message"
        int64_t tMs = -1;
        if (line.size() > 2 && line[0] == '[') {
            tMs = static_cast<int64_t>(std::strtod(line.c_str() + 1, nullptr) * 1000);
        }
        const auto k = line.find("kernel: ");
        const std::string msg = k == std::string::npos ? line : line.substr(k + 8);
        const auto areas = areasOf(msg);
        const bool match = area == "any" ? reportsProblem(msg)
                                         : std::find(areas.begin(), areas.end(), area) != areas.end() ||
                                               (area == "memory" && lower(msg).find("out of memory") != std::string::npos);
        if (match) hits.emplace_back(tMs, msg.substr(0, 200));
    }
    if (hits.size() > static_cast<size_t>(maxLines)) hits.erase(hits.begin(), hits.end() - maxLines);
    Json lines = Json::array();
    Json findings = Json::array();
    bool abnormal = false;
    for (const auto& [t, msg] : hits) {
        lines.push(Json::object().set("t_boot_ms", Json::integer(t)).set("text", str(msg)));
        if (t >= sinceMs && reportsProblem(msg)) {
            abnormal = true;
            if (findings.items().size() < 3) findings.push(str("kernel: " + msg.substr(0, 120)));
        }
    }
    out.set("lines", std::move(lines));
    out.set("since_boot_ms", Json::integer(sinceMs));
    out.set("status", str(abnormal ? "abnormal" : "normal"));
    out.set("findings", std::move(findings));
    return out;
}

}  // namespace edgeagent::investigate
