#include "edgeagent/investigate/appconf.hpp"

#include "edgeagent/investigate/probes.hpp"

#include <dirent.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace edgeagent::investigate {

namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> splitList(const std::string& v) {
    std::vector<std::string> out;
    std::stringstream ss(v);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item = trim(item);
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

bool safeName(const std::string& s, const char* extra) {
    if (s.empty() || s.size() > 128) return false;
    return std::all_of(s.begin(), s.end(), [&](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || std::strchr(extra, c) != nullptr;
    });
}

}  // namespace

std::string defaultBaselinePath(const std::string& unit) { return "/var/lib/edgeagent/baselines/" + unit + ".json"; }

bool parseAppConfig(const std::string& text, AppConfig& out, std::string& error) {
    std::istringstream in(text);
    std::string line;
    int n = 0;
    bool videoSet = false;
    while (std::getline(in, line)) {
        ++n;
        if (const auto h = line.find('#'); h != std::string::npos) line.resize(h);
        line = trim(line);
        if (line.empty()) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            error = "line " + std::to_string(n) + ": expected key = value";
            return false;
        }
        const std::string k = trim(line.substr(0, eq));
        const std::string v = trim(line.substr(eq + 1));
        auto bad = [&](const char* what) {
            error = "line " + std::to_string(n) + ": " + k + ": " + what;
            return false;
        };
        if (k == "unit") {
            if (!safeName(v, "-_.@:") || v.find('.') == std::string::npos) return bad("not a unit name");
            out.unit = v;
        } else if (k == "baseline") {
            if (v.empty() || v[0] != '/') return bad("must be an absolute path");
            out.baseline = v;
        } else if (k == "interface") {
            if (!safeName(v, "-_.") || v.size() > 15) return bad("not an interface name");
            out.interface = v;
        } else if (k == "ports") {
            out.ports.clear();
            for (const auto& p : splitList(v)) {
                char* end = nullptr;
                const long x = std::strtol(p.c_str(), &end, 10);
                if (!end || *end || x < 1 || x > 65535) return bad("ports are 1..65535");
                out.ports.push_back(static_cast<int>(x));
            }
        } else if (k == "storage") {
            out.storage.clear();
            for (const auto& p : splitList(v)) {
                if (p[0] != '/') return bad("paths must be absolute");
                out.storage.push_back(p);
            }
        } else if (k == "camera_i2c") {
            if (!safeName(v, "-")) return bad("expected an I2C device name like 7-0010");
            out.cameraI2c = v;
        } else if (k == "video") {
            if (v != "yes" && v != "no") return bad("yes or no");
            out.video = v == "yes";
            videoSet = true;
        } else if (k == "high_only") {
            out.highOnly.clear();
            for (const auto& key : splitList(v)) {
                if (!safeName(key, "-_.")) return bad("not a value key like rss_kib");
                out.highOnly.push_back(key);
            }
        } else if (k == "config" || k == "private_files") {
            auto& paths = k == "config" ? out.configFiles : out.privateFiles;
            paths = splitList(v);
            if (paths.size() > 8) return bad("at most 8 files");
            for (const auto& p : paths)
                if (p[0] != '/' || p.find_first_of("*?") != std::string::npos || p.back() == '/')
                    return bad("absolute file paths, no wildcards");
        } else if (k == "config_mask") {
            out.configMask = splitList(v);
        } else if (k == "poll_s") {
            const long x = std::strtol(v.c_str(), nullptr, 10);
            if (x < 1 || x > 3600) return bad("1..3600");
            out.pollS = static_cast<int>(x);
        } else {
            return bad("unknown key");
        }
    }
    if (out.unit.empty()) {
        error = "unit is required";
        return false;
    }
    if (out.baseline.empty()) out.baseline = defaultBaselinePath(out.unit);
    out.configSnapshot = out.baseline.substr(0, out.baseline.rfind('/') + 1) + out.unit + ".config.json";
    for (const auto& p : out.configFiles)
        if (std::find(out.privateFiles.begin(), out.privateFiles.end(), p) != out.privateFiles.end()) {
            error = p + " is in both config and private_files";
            return false;
        }
    if (!videoSet) out.video = !out.cameraI2c.empty();
    if (std::find(out.storage.begin(), out.storage.end(), "/") == out.storage.end()) out.storage.insert(out.storage.begin(), "/");
    return true;
}

std::vector<AppConfig> loadAppConfigs(const std::string& dir, std::vector<std::string>& errors) {
    std::vector<std::string> names;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.size() > 5 && n.compare(n.size() - 5, 5, ".conf") == 0) names.push_back(n);
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    std::vector<AppConfig> out;
    for (const auto& n : names) {
        std::ifstream f(dir + "/" + n);
        std::stringstream ss;
        ss << f.rdbuf();
        AppConfig c;
        c.file = dir + "/" + n;
        std::string err;
        if (!f || !parseAppConfig(ss.str(), c, err)) {
            errors.push_back(n + ": " + (f ? err : "cannot read"));
            continue;
        }
        if (std::any_of(out.begin(), out.end(), [&](const AppConfig& o) { return o.unit == c.unit; })) {
            errors.push_back(n + ": unit " + c.unit + " already configured");
            continue;
        }
        out.push_back(std::move(c));
    }
    return out;
}

void markAppAreas(const AppConfig& c) {
    if (!c.interface.empty()) addAreaWord("network", c.interface);
    for (const auto& path : c.storage) addAreaPhrase("storage", path);
}

}  // namespace edgeagent::investigate
