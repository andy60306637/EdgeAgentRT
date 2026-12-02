#include "simapp/init.hpp"

#include "simapp/log.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/timex.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <fstream>
#include <thread>

namespace simapp {

namespace {

const auto kLog = [] { return logs::get("simapp.init"); };

bool mkdirs(const std::string& dir) {
    std::string cur;
    for (size_t i = 1; i <= dir.size(); ++i) {
        if (i == dir.size() || dir[i] == '/') {
            cur = dir.substr(0, i);
            if (mkdir(cur.c_str(), 0750) != 0 && errno != EEXIST) return false;
        }
    }
    return true;
}

}  // namespace

InitRunner::InitRunner(const Config& config, Status& status, Faults& faults, Video& video, NetServer& net,
                       std::function<void()> startNetThreads)
    : config_(config), status_(status), faults_(faults), video_(video), net_(net),
      startNetThreads_(std::move(startNetThreads)) {}

void InitRunner::begin(int step, const char* stage, const char* code, const std::string& message) {
    step_ = step;
    stageStartMs_ = monoMs();
    if (beat_) beat_->tick();
    logs::info(kLog(), code, message + " (step " + std::to_string(step) + "/9)");
    faults_.atStage(stage);
}

void InitRunner::done(const char* code, const std::string& message) {
    if (beat_) beat_->tick();
    logs::info(kLog(), code,
               message + " (step " + std::to_string(step_) + "/9, " + std::to_string(monoMs() - stageStartMs_) + " ms)");
}

bool InitRunner::storage() {
    begin(2, "storage", "I020", "checking storage " + config_.dataDir);
    if (!mkdirs(config_.dataDir)) {
        logs::error(kLog(), "E026", "cannot create " + config_.dataDir + ": " + std::strerror(errno) + "; recording disabled");
        status_.addDegraded("storage");
        return false;
    }
    struct statvfs vfs {};
    if (statvfs(config_.dataDir.c_str(), &vfs) == 0) {
        const int64_t freeMib = static_cast<int64_t>(vfs.f_bavail) * static_cast<int64_t>(vfs.f_frsize) / (1024 * 1024);
        if (freeMib < config_.minFreeMib) {
            logs::error(kLog(), "E025", "only " + std::to_string(freeMib) + " MiB free on " + config_.dataDir +
                                            " (need " + std::to_string(config_.minFreeMib) + "); recording disabled");
            status_.addDegraded("storage");
            return false;
        }
        const std::string probe = config_.dataDir + "/.probe";
        std::ofstream f(probe, std::ios::trunc);
        f << "simapp storage probe\n";
        f.flush();
        if (!f) {
            logs::error(kLog(), "E026", "write test failed on " + config_.dataDir + "; recording disabled");
            status_.addDegraded("storage");
            return false;
        }
        f.close();
        unlink(probe.c_str());
        done("I029", "storage ok, " + std::to_string(freeMib) + " MiB free");
        return true;
    }
    logs::error(kLog(), "E026", "cannot stat " + config_.dataDir + ": " + std::strerror(errno));
    status_.addDegraded("storage");
    return false;
}

bool InitRunner::device(InitResult& result) {
    begin(3, "device", "I030", std::string("opening video source (") + videoSourceName(config_.videoSource) + ")");
    if (config_.videoSource == VideoSource::None) {
        done("I031", "video disabled by configuration");
        return true;
    }
    std::string detail;
    int64_t first = 0;
    if (config_.videoSource == VideoSource::Camera || config_.videoSource == VideoSource::Auto) {
        const std::string node = "/dev/video" + std::to_string(config_.sensorId);
        struct stat st {};
        const bool present = stat(node.c_str(), &st) == 0;
        if (present && video_.start(VideoSource::Camera, detail, first)) {
            result.videoStarted = true;
            done("I039", "camera sensor-id=" + std::to_string(config_.sensorId) + " " + std::to_string(config_.width) +
                             "x" + std::to_string(config_.height) + "@" + std::to_string(config_.fps) +
                             ", first frame after " + std::to_string(first) + " ms");
            return true;
        }
        if (!present) detail = "camera not detected: " + node + " does not exist";
        if (config_.videoSource == VideoSource::Camera) {
            logs::error(kLog(), "E035", detail + "; video disabled");
            status_.addDegraded("video");
            return false;
        }
        logs::warn(kLog(), "W031", detail + "; falling back to a test pattern");
    }
    if (video_.start(VideoSource::Test, detail, first)) {
        result.videoStarted = true;
        status_.addDegraded("camera");
        done("I039", "test pattern " + std::to_string(config_.testWidth) + "x" + std::to_string(config_.testHeight) + "@" +
                         std::to_string(config_.fps) + ", first frame after " + std::to_string(first) + " ms");
        return true;
    }
    logs::error(kLog(), "E036", "test pattern failed: " + detail + "; video disabled");
    status_.addDegraded("video");
    return false;
}

bool InitRunner::interfaceAddress(const std::string& iface, std::string& address, std::string& problem) {
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) {
        problem = std::string("getifaddrs: ") + std::strerror(errno);
        return false;
    }
    bool found = false;
    bool up = false;
    for (ifaddrs* a = list; a; a = a->ifa_next) {
        if (!a->ifa_name || iface != a->ifa_name) continue;
        found = true;
        if (a->ifa_flags & IFF_UP) up = true;
        if ((a->ifa_flags & IFF_UP) && a->ifa_addr && a->ifa_addr->sa_family == AF_INET) {
            char ip[INET_ADDRSTRLEN] = {0};
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr, ip, sizeof ip);
            address = ip;
        }
    }
    freeifaddrs(list);
    if (!address.empty()) return true;
    problem = !found ? "interface " + iface + " not found" : !up ? iface + " is down" : "no IPv4 address on " + iface;
    return false;
}

bool InitRunner::network() {
    begin(4, "network", "I040", "waiting for an address on " + config_.interface);
    int retry = 0;
    std::string problem;
    for (;;) {
        if (beat_) beat_->tick();
        address_.clear();
        if (interfaceAddress(config_.interface, address_, problem)) {
            done("I049", config_.interface + " up, address " + address_);
            return true;
        }
        if (monoMs() - stageStartMs_ >= config_.networkWaitMs || status_.stop.load()) break;
        logs::warn(kLog(), "W041", problem + ", retry " + std::to_string(++retry));
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    logs::error(kLog(), "E045", "network not ready after " + std::to_string(config_.networkWaitMs) + " ms: " + problem);
    return false;
}

bool InitRunner::clockSynchronised() {
    timex tx{};
    tx.modes = 0;
    const int state = adjtimex(&tx);
    return state != TIME_ERROR && !(tx.status & STA_UNSYNC);
}

bool InitRunner::time() {
    begin(5, "time", "I050", "waiting for clock synchronisation");
    bool warned = false;
    for (;;) {
        if (beat_) beat_->tick();
        if (clockSynchronised()) {
            done("I059", "clock synchronised");
            return true;
        }
        if (monoMs() - stageStartMs_ >= config_.timeWaitMs || status_.stop.load()) break;
        if (!warned) logs::warn(kLog(), "W051", "clock not synchronised yet");
        warned = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    logs::warn(kLog(), "W055", "continuing with an unsynchronised clock; timestamps may be wrong");
    status_.addDegraded("time");
    return false;
}

int InitRunner::tls() {
    begin(6, "tls", "I060", "loading certificate " + config_.certFile);
    CertInfo info;
    std::string detail;
    const int rc = net_.loadTls(info, detail);
    if (rc == 1) logs::error(kLog(), "E065", "cannot load TLS credentials: " + detail);
    if (rc == 2) logs::error(kLog(), "E066", detail + " (subject " + info.subject + ")");
    if (rc == 3) logs::error(kLog(), "E067", detail + " (subject " + info.subject + "; is the clock right?)");
    if (rc == 0) done("I069", "certificate ok, subject " + info.subject + ", valid until " + info.notAfter);
    return rc;
}

bool InitRunner::listen() {
    const std::string bindAddress = config_.listenAddress == "interface" ? address_
                                    : config_.listenAddress == "any"     ? std::string("0.0.0.0")
                                                                         : config_.listenAddress;
    begin(7, "listen", "I070", "opening HTTPS service on " + bindAddress + ":" + std::to_string(config_.listenPort));
    std::string detail;
    if (!net_.listen(bindAddress, detail)) {
        logs::error(kLog(), "E075", "cannot listen: " + detail);
        return false;
    }
    startNetThreads_();
    done("I079", "HTTPS service listening on " + bindAddress + ":" + std::to_string(config_.listenPort) + " with " +
                     std::to_string(config_.workers) + " workers");
    return true;
}

void InitRunner::peer() {
    begin(8, "peer", "I080", "waiting for the peer to register");
    while (!status_.peerSeen.load() && monoMs() - stageStartMs_ < config_.peerWaitMs && !status_.stop.load()) {
        if (beat_) beat_->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (status_.peerSeen.load()) {
        done("I089", "peer registered");
    } else {
        logs::warn(kLog(), "W085", "no peer registered within " + std::to_string(config_.peerWaitMs) +
                                       " ms; continuing, the peer may connect later");
    }
}

InitResult InitRunner::run(Beat& beat) {
    logs::nameThread("init");
    beat_ = &beat;
    beat.start();
    InitResult r;
    const int64_t t0 = monoMs();

    storage();
    if (status_.stop.load()) return r;
    device(r);
    if (status_.stop.load()) return r;
    if (!network()) {
        r.exitCode = 3;
        beat.finish();
        return r;
    }
    time();
    if (tls() != 0) {
        r.exitCode = 4;
        beat.finish();
        return r;
    }
    if (!listen()) {
        r.exitCode = 5;
        beat.finish();
        return r;
    }
    peer();

    begin(9, "ready", "I090", "starting service");
    const auto degraded = status_.degraded();
    std::string d;
    for (const auto& x : degraded) d += (d.empty() ? "" : ",") + x;
    logs::info(kLog(), "I099",
               "ready in " + std::to_string(monoMs() - t0) + " ms" + (d.empty() ? "" : ", degraded: " + d));
    status_.ready.store(true);
    beat.finish();
    return r;
}

}  // namespace simapp
