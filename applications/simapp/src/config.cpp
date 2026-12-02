#include "simapp/config.hpp"

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>

namespace simapp {

namespace {

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r");
    if (b == std::string::npos) return "";
    const auto e = s.find_last_not_of(" \t\r");
    return s.substr(b, e - b + 1);
}

bool toInt(const std::string& v, int64_t lo, int64_t hi, int64_t& out) {
    if (v.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const long long n = std::strtoll(v.c_str(), &end, 10);
    if (errno || !end || *end || n < lo || n > hi) return false;
    out = n;
    return true;
}

}  // namespace

const char* videoSourceName(VideoSource v) {
    switch (v) {
        case VideoSource::Auto: return "auto";
        case VideoSource::Camera: return "camera";
        case VideoSource::Test: return "test";
        case VideoSource::None: return "none";
    }
    return "?";
}

ConfigResult parseConfig(const std::string& text) {
    ConfigResult r;
    Config& c = r.config;

    auto str = [](std::string& field) {
        return [&field](const std::string& v) {
            if (v.empty()) return false;
            field = v;
            return true;
        };
    };
    auto num = [](auto& field, int64_t lo, int64_t hi) {
        return [&field, lo, hi](const std::string& v) {
            int64_t n = 0;
            if (!toInt(v, lo, hi, n)) return false;
            field = static_cast<std::remove_reference_t<decltype(field)>>(n);
            return true;
        };
    };

    const std::map<std::string, std::function<bool(const std::string&)>> setters = {
        {"version", str(c.version)},
        {"state_dir", str(c.stateDir)},
        {"log_file", str(c.logFile)},
        {"log_properties", str(c.logProperties)},
        {"fault_log", str(c.faultLog)},
        {"scenario", str(c.scenario)},
        {"data_dir", str(c.dataDir)},
        {"min_free_mib", num(c.minFreeMib, 0, 1 << 20)},
        {"video_source",
         [&c](const std::string& v) {
             if (v == "auto") c.videoSource = VideoSource::Auto;
             else if (v == "camera") c.videoSource = VideoSource::Camera;
             else if (v == "test") c.videoSource = VideoSource::Test;
             else if (v == "none") c.videoSource = VideoSource::None;
             else return false;
             return true;
         }},
        {"sensor_id", num(c.sensorId, 0, 7)},
        {"width", num(c.width, 16, 8192)},
        {"height", num(c.height, 16, 8192)},
        {"fps", num(c.fps, 1, 240)},
        {"test_width", num(c.testWidth, 16, 8192)},
        {"test_height", num(c.testHeight, 16, 8192)},
        {"first_frame_timeout_ms", num(c.firstFrameTimeoutMs, 100, 60000)},
        {"interface", str(c.interface)},
        {"network_wait_ms", num(c.networkWaitMs, 0, 600000)},
        {"time_wait_ms", num(c.timeWaitMs, 0, 600000)},
        {"cert_file", str(c.certFile)},
        {"key_file", str(c.keyFile)},
        {"listen_address", str(c.listenAddress)},
        {"listen_port", num(c.listenPort, 1, 65535)},
        {"workers", num(c.workers, 1, 16)},
        {"conn_idle_s", num(c.connIdleS, 1, 86400)},
        {"peer_wait_ms", num(c.peerWaitMs, 0, 600000)},
        {"heartbeat_s", num(c.heartbeatS, 1, 3600)},
        {"stall_s", num(c.stallS, 2, 3600)},
        {"seed", num(c.seed, 0, 0xffffffffLL)},
        {"slow_frame_per_mille", num(c.slowFramePerMille, 0, 1000)},
    };

    std::istringstream in(text);
    std::string line;
    int lineNo = 0;
    while (std::getline(in, line)) {
        ++lineNo;
        const auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        line = trim(line);
        if (line.empty()) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            r.error = "line " + std::to_string(lineNo) + ": expected key=value";
            return r;
        }
        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));
        const auto it = setters.find(key);
        if (it == setters.end()) {
            r.error = "line " + std::to_string(lineNo) + ": unknown key '" + key + "'";
            return r;
        }
        if (!it->second(value)) {
            r.error = "line " + std::to_string(lineNo) + ": bad value for '" + key + "'";
            return r;
        }
    }
    r.ok = true;
    return r;
}

ConfigResult loadConfig(const std::string& path) {
    std::ifstream f(path);
    if (!f) {
        ConfigResult r;
        r.error = "cannot open " + path;
        return r;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return parseConfig(ss.str());
}

}  // namespace simapp
