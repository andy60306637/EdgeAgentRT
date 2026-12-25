#include "edgeagent/investigate/unitconfig.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "edgeagent/investigate/sha256.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/tools/registry.hpp"

namespace edgeagent::investigate {

namespace {

constexpr size_t kMaxFileBytes = 64 * 1024;
constexpr size_t kMaxSettings = 400;       // per file, in the snapshot
constexpr size_t kMaxShown = 40;           // changes per file or unit in the evidence
constexpr size_t kMaxValue = 200;          // characters of a value in the evidence
constexpr size_t kMaxNewUnits = 8;
constexpr size_t kMaxEvidenceBytes = 16 * 1024;

Json str(const std::string& s) { return Json::string(s); }

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string squash(const std::string& s) {  // lower case, letters and digits only
    std::string out;
    for (char ch : s)
        if (std::isalnum(static_cast<unsigned char>(ch))) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    return out;
}

// One line of printable text: control characters become spaces, cut on a UTF-8 boundary.
std::string clean(const std::string& in, size_t max) {
    std::string out;
    for (char ch : in) {
        const auto c = static_cast<unsigned char>(ch);
        out.push_back(c < 0x20 || c == 0x7f ? ' ' : ch);
    }
    if (out.size() > max) {
        size_t cut = max;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
        out += "...";
    }
    return out;
}

std::string baseName(const std::string& p) {
    const auto s = p.rfind('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

bool endsWith(const std::string& s, const std::string& e) {
    return s.size() >= e.size() && s.compare(s.size() - e.size(), e.size(), e) == 0;
}

bool startsWith(const std::string& s, const std::string& p) { return s.compare(0, p.size(), p) == 0; }

std::string sval(const Json& j, const char* k) {
    const std::string* s = j.findString(k);
    return s ? *s : std::string();
}

int64_t ival(const Json& j, const char* k, int64_t dflt = 0) {
    const Json* v = j.find(k);
    return v && v->isInt() ? v->asInt() : dflt;
}

const std::vector<Json>& list(const Json& j, const char* k) {
    static const std::vector<Json> none;
    const Json* v = j.find(k);
    return v && v->isArray() ? v->items() : none;
}

bool validUtf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (n == 0 || i + n > s.size()) return false;
        for (size_t k = 1; k < n; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += n;
    }
    return true;
}

int64_t ctimeMs(const struct stat& st) { return static_cast<int64_t>(st.st_ctim.tv_sec) * 1000 + st.st_ctim.tv_nsec / 1000000; }

struct FileRead {
    std::string status;  // ok | absent | unreadable | too_large | not_regular
    std::string text;
    int64_t ctimeMs = 0;
};

// O_NONBLOCK and fstat: a FIFO or a device in place of the file cannot hang agentd.
FileRead readRegular(const std::string& path) {
    FileRead r;
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) {
        r.status = errno == ENOENT || errno == ENOTDIR ? "absent" : "unreadable";
        return r;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        r.status = "not_regular";
        close(fd);
        return r;
    }
    r.ctimeMs = ctimeMs(st);
    char buf[8192];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        r.text.append(buf, static_cast<size_t>(n));
        if (r.text.size() > kMaxFileBytes) break;
    }
    close(fd);
    r.status = n < 0 ? "unreadable" : r.text.size() > kMaxFileBytes ? "too_large" : "ok";
    if (r.status != "ok") r.text.clear();
    return r;
}

std::string linkTarget(const std::string& path) {
    char buf[PATH_MAX];
    const ssize_t n = readlink(path.c_str(), buf, sizeof buf);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

// A setting as state: {"key", "value"} or {"key", "masked": true, "hmac"}; a partly masked value has both.
Json settingJson(const Setting& s, const std::vector<std::string>& extra, const std::string& hmacKey) {
    Json j = Json::object().set("key", str(clean(s.key, 100)));
    const MaskedValue m = maskValue(s.key, s.value, extra);
    if (m.whole) j.set("masked", Json::boolean(true));
    else j.set("value", str(clean(m.text, 1000)));
    if (m.whole || m.partly || s.value.size() > 1000) j.set("hmac", str(hmacSha256Hex(hmacKey, s.value)));
    return j;
}

void flattenJson(const Json& v, const std::string& path, std::vector<Setting>& out) {
    if (out.size() >= kMaxSettings) return;
    if (v.isObject()) {
        for (const auto& [k, x] : v.members()) flattenJson(x, path.empty() ? k : path + "." + k, out);
    } else if (v.isArray()) {
        size_t i = 0;
        for (const Json& x : v.items()) flattenJson(x, path + "[" + std::to_string(i++) + "]", out);
    } else {
        out.push_back({path, v.isString() ? v.asString() : v.dump()});
    }
}

bool plausibleKey(const std::string& k) {
    if (k.empty() || k.size() > 64) return false;
    return std::all_of(k.begin(), k.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || std::strchr("_-./@:[] ", c) != nullptr;
    });
}

std::string argvOfShow(const std::string& execStart) {  // "{ path=... ; argv[]=A B ; ignore_errors=no ; ..."
    const auto a = execStart.find("argv[]=");
    if (a == std::string::npos) return {};
    const auto e = execStart.find(" ; ignore_errors=", a);
    return execStart.substr(a + 7, e == std::string::npos ? std::string::npos : e - a - 7);
}

const char* const kEffective[] = {"Type",           "NotifyAccess",    "Restart",       "WatchdogUSec", "TimeoutStartUSec",
                                  "StartLimitBurst", "StartLimitIntervalUSec", "User",  "ProtectSystem", "ReadWritePaths",
                                  "PrivateTmp",     "LoadState",       "ExecStart"};

// The unit and its drop-ins: declared assignments with their file, and the effective settings.
Json unitJson(const std::string& relation, const tools::UnitProps& p, const std::vector<std::string>& extra,
              const std::string& hmacKey) {
    auto prop = [&](const char* k) {
        auto it = p.find(k);
        return it == p.end() ? std::string() : it->second;
    };
    Json u = Json::object();
    u.set("unit", str(prop("Id"))).set("relation", str(relation));
    std::vector<std::string> files;
    if (!prop("FragmentPath").empty()) files.push_back(prop("FragmentPath"));
    {
        std::istringstream in(prop("DropInPaths"));
        std::string f;
        while (in >> f && files.size() < 17) files.push_back(f);
    }
    Json fj = Json::array();
    // key -> assignments that are in force, in order
    std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> keys;
    for (const std::string& f : files) {
        const FileRead r = readRegular(f);
        Json one = Json::object().set("path", str(f));
        if (r.status != "ok") one.set("status", str(r.status));
        one.set("ctime_ms", Json::integer(r.ctimeMs));
        fj.push(std::move(one));
        for (const Setting& s : parseUnitFile(r.text)) {
            auto it = std::find_if(keys.begin(), keys.end(), [&](const auto& k) { return k.first == s.key; });
            if (it == keys.end()) it = keys.insert(keys.end(), {s.key, {}});
            if (s.value.empty() || !isListDirective(s.key)) it->second.clear();
            if (!s.value.empty()) it->second.emplace_back(s.value, f);
        }
    }
    u.set("files", std::move(fj));
    Json as = Json::array();
    for (const auto& [key, values] : keys)
        for (const auto& [value, file] : values) {
            if (as.items().size() >= kMaxSettings) break;
            as.push(settingJson({key, value}, extra, hmacKey).set("file", str(file)));
        }
    u.set("settings", std::move(as));
    Json eff = Json::array();
    for (const char* k : kEffective) {
        if (p.find(k) == p.end()) continue;
        std::string v = prop(k);
        if (std::strcmp(k, "ExecStart") == 0) v = argvOfShow(v);
        eff.push(settingJson({k, v}, extra, hmacKey));
    }
    u.set("effective", std::move(eff));
    u.set("needs_daemon_reload", Json::boolean(prop("NeedDaemonReload") == "yes"));
    return u;
}

bool isWatchedUnitFile(const std::string& name) {
    for (const char* e : {".service", ".timer", ".socket", ".path"})
        if (endsWith(name, e)) return true;
    return false;
}

// Unit files added to the system besides the image's. A link into the image (an enablement or an
// alias) is not an added unit; a link elsewhere (systemctl link) and /dev/null (masked) are.
Json addedUnitFiles(const UnitConfigEnv& env, const std::vector<std::string>& extra, const std::string& hmacKey) {
    std::vector<std::pair<int64_t, Json>> found;
    for (const std::string& dir : env.unitDirs) {
        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        while (dirent* e = readdir(d)) {
            const std::string name = e->d_name;
            if (!isWatchedUnitFile(name)) continue;
            const std::string path = dir + "/" + name;
            struct stat st {};
            if (lstat(path.c_str(), &st) != 0) continue;
            Json u = Json::object().set("unit", str(clean(name, 100))).set("file", str(path));
            if (S_ISLNK(st.st_mode)) {
                const std::string t = linkTarget(path);
                if (startsWith(t, "/usr/lib/systemd/") || startsWith(t, "/lib/systemd/") || (!t.empty() && t[0] != '/')) continue;
                u.set("link_target", str(t));
            } else if (!S_ISREG(st.st_mode)) {
                continue;
            }
            u.set("ctime_ms", Json::integer(ctimeMs(st)));
            Json exec = Json::array();
            const FileRead r = readRegular(path);
            std::string triggers;
            for (const Setting& s : parseUnitFile(r.text)) {
                if (startsWith(s.key, "Service.Exec") && !s.value.empty() && exec.items().size() < 4) exec.push(settingJson(s, extra, hmacKey));
                if ((startsWith(s.key, "Timer.On")) && triggers.empty()) triggers = s.key.substr(6) + "=" + s.value;
            }
            if (!exec.items().empty()) u.set("exec", std::move(exec));
            if (!triggers.empty()) u.set("when", str(clean(triggers, 100)));
            found.emplace_back(ctimeMs(st), std::move(u));
        }
        closedir(d);
    }
    std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    Json out = Json::array();
    for (auto& f : found)
        if (out.items().size() < 200) out.push(std::move(f.second));
    return out;
}

Json privateFileJson(const std::string& path) {
    Json j = Json::object().set("path", str(path));
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0) {
        return j.set("status", str(errno == ENOENT || errno == ENOTDIR ? "absent" : "unreadable"));
    }
    j.set("status", str("ok"));
    j.set("type", str(S_ISLNK(st.st_mode) ? "link" : S_ISDIR(st.st_mode) ? "directory" : S_ISREG(st.st_mode) ? "file" : "other"));
    if (S_ISLNK(st.st_mode)) {
        j.set("target", str(linkTarget(path)));
        struct stat t {};
        if (stat(path.c_str(), &t) == 0) j.set("target_exists", Json::boolean(true));
        else if (errno == ENOENT || errno == ENOTDIR) j.set("target_exists", Json::boolean(false));
    } else {
        char mode[8];
        std::snprintf(mode, sizeof mode, "%04o", static_cast<unsigned>(st.st_mode & 07777));
        j.set("mode", str(mode));
        std::vector<char> buf(4096);
        struct passwd pw {}, *pr = nullptr;
        struct group gr {}, *gp = nullptr;
        const std::string user = getpwuid_r(st.st_uid, &pw, buf.data(), buf.size(), &pr) == 0 && pr ? pr->pw_name : std::to_string(st.st_uid);
        const std::string grp = getgrgid_r(st.st_gid, &gr, buf.data(), buf.size(), &gp) == 0 && gp ? gp->gr_name : std::to_string(st.st_gid);
        j.set("owner", str(user + ":" + grp));
    }
    return j.set("ctime_ms", Json::integer(ctimeMs(st)));
}

// ---- Comparison ----

struct Shown {
    std::string value;  // displayable
    std::string id;     // what is compared
    bool masked = false;
    std::string file;
};

// key -> its values in order, joined for display. Repeated keys and list directives stay one entry.
std::vector<std::pair<std::string, Shown>> byKey(const std::vector<Json>& settings) {
    std::vector<std::pair<std::string, Shown>> out;
    for (const Json& s : settings) {
        const std::string k = sval(s, "key");
        auto it = std::find_if(out.begin(), out.end(), [&](const auto& e) { return e.first == k; });
        const bool first = it == out.end();
        if (first) it = out.insert(out.end(), {k, Shown{}});
        const bool masked = s.find("masked") != nullptr;
        const std::string id = s.findString("hmac") ? sval(s, "hmac") : "=" + sval(s, "value");
        it->second.id += (first ? "" : "\n") + id;
        it->second.value += (first ? "" : " | ") + (masked ? std::string("***") : sval(s, "value"));
        it->second.masked = it->second.masked || masked;
        if (s.findString("file")) it->second.file = sval(s, "file");
    }
    return out;
}

// A changed setting whose two texts look the same differs where the reader cannot see it.
void noteSameText(Json& change) {
    const Json *w = change.find("was"), *n = change.find("now");
    if (w && n && w->isString() && n->isString() && w->asString() == n->asString())
        change.set("note", str("changed in a part that is masked or cut off"));
}

Json changesOf(const std::vector<Json>& was, const std::vector<Json>& now, bool withFile) {
    const auto a = byKey(was), b = byKey(now);
    auto in = [](const auto& v, const std::string& k) {
        return std::find_if(v.begin(), v.end(), [&](const auto& e) { return e.first == k; });
    };
    Json out = Json::array();
    auto add = [&](const std::string& key, const Shown* w, const Shown* n) {
        Json c = Json::object().set("key", str(key));
        if ((w && w->masked) || (n && n->masked)) {
            c.set("masked", Json::boolean(true)).set("changed", str(!w ? "added" : !n ? "removed" : "yes"));
        } else {
            c.set("was", w ? str(clean(w->value, kMaxValue)) : Json());
            c.set("now", n ? str(clean(n->value, kMaxValue)) : Json());
            noteSameText(c);
        }
        if (withFile && n && !n->file.empty()) c.set("file", str(n->file));
        out.push(std::move(c));
    };
    for (const auto& [k, n] : b) {
        const auto w = in(a, k);
        if (w == a.end()) add(k, nullptr, &n);
        else if (w->second.id != n.id) add(k, &w->second, &n);
    }
    for (const auto& [k, w] : a)
        if (in(b, k) == b.end()) add(k, &w, nullptr);
    return out;
}

const Json* entry(const Json& state, const char* listKey, const char* idKey, const std::string& id) {
    for (const Json& e : list(state, listKey))
        if (sval(e, idKey) == id) return &e;
    return nullptr;
}

Json capped(Json changes, Json& holder, const char* name) {
    const size_t n = changes.items().size();
    if (n <= kMaxShown) return changes;
    Json out = Json::array();
    for (size_t i = 0; i < kMaxShown; ++i) out.push(changes.items()[i]);
    holder.set(name, Json::integer(static_cast<int64_t>(n)));
    return out;
}

std::string plural(size_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); }

struct Kind {
    const char* text;
    const char* kind;
    const char* finding;
};
// systemd 255's messages (core/manager.c, unit.c, service.c, job.c).
const Kind kKinds[] = {
    {"Got notification message from PID", "notify_refused", "systemd refused the application's notifications: they did not come from the main process"},
    {"Start request repeated too quickly", "start_limit", "systemd refused to start the unit again: start limit reached"},
    {"Watchdog timeout", "watchdog_timeout", "systemd stopped the unit: no watchdog notification in time"},
    {"start operation timed out", "start_timeout", "systemd stopped the unit: it did not report ready in time"},
    {"Control process exited", "control_process_failed", "a control process of the unit (ExecStartPre or similar) failed, not the application itself"},
    {"Main process exited", "main_process_failed", nullptr},
    {"Dependency failed for", "dependency_failed", "a unit it depends on failed to start"},
    {"Scheduled restart job", "restart_scheduled", nullptr},
};

}  // namespace

bool isSecretName(const std::string& name, const std::vector<std::string>& extra) {
    static const char* const kWords[] = {"password", "passwd", "pwd", "passphrase", "secret", "token",
                                         "apikey", "privatekey", "credential", "psk"};
    const std::string n = squash(name);
    for (const char* w : kWords)
        if (n.find(w) != std::string::npos) return true;
    return std::any_of(extra.begin(), extra.end(), [&](const std::string& e) {
        const std::string w = squash(e);
        return !w.empty() && n.find(w) != std::string::npos;
    });
}

MaskedValue maskValue(const std::string& key, const std::string& value, const std::vector<std::string>& extra) {
    MaskedValue m;
    if (value.empty()) return m;
    if (isSecretName(key, extra) || value.find("-----BEGIN") != std::string::npos) {
        m.whole = true;
        return m;
    }
    m.text = value;
    auto hideFrom = [&](size_t at) {
        m.text = m.text.substr(0, at) + "***";
        m.partly = true;
    };
    // scheme://user:password@host. The password may itself hold '/' or '@', so up to the last '@' of
    // the word.
    for (size_t p = m.text.find("://"); p != std::string::npos; p = m.text.find("://", p + 3)) {
        size_t e = p + 3;
        while (e < m.text.size() && !std::isspace(static_cast<unsigned char>(m.text[e])) && m.text[e] != '"' && m.text[e] != '\'') ++e;
        const size_t at = m.text.rfind('@', e == 0 ? 0 : e - 1);
        const size_t colon = m.text.find(':', p + 3);
        if (at == std::string::npos || at < p + 3 || colon == std::string::npos || colon > at) continue;
        m.text.replace(colon + 1, at - colon - 1, "***");
        m.partly = true;
    }
    auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.'; };
    for (size_t i = 0; i < m.text.size();) {
        if (!word(m.text[i])) {
            ++i;
            continue;
        }
        size_t e = i;
        while (e < m.text.size() && word(m.text[e])) ++e;
        const std::string w = m.text.substr(i, e - i);
        if (squash(w) == "bearer" && e < m.text.size() && m.text[e] == ' ') {
            hideFrom(e + 1);
            break;
        }
        if (isSecretName(w, extra)) {
            size_t q = e;
            while (q < m.text.size() && (m.text[q] == '"' || m.text[q] == '\'')) ++q;  // "password": "x"
            while (q < m.text.size() && m.text[q] == ' ') ++q;
            const bool assigned = q < m.text.size() && (m.text[q] == '=' || m.text[q] == ':');
            const bool option = w[0] == '-' && e < m.text.size() && m.text[e] == ' ';
            if (assigned || option) {
                hideFrom(assigned ? q + 1 : e + 1);
                break;
            }
        }
        i = e;
    }
    return m;
}

ParsedConfig parseConfig(const std::string& path, const std::string& text) {
    ParsedConfig c;
    std::string t = text;
    if (startsWith(t, "\xEF\xBB\xBF")) {
        c.notes.push_back("starts with a UTF-8 byte order mark");
        t.erase(0, 3);
    }
    if (t.find('\0') != std::string::npos) c.notes.push_back("contains a NUL byte");
    else if (!validUtf8(t)) c.notes.push_back("is not valid UTF-8");
    if (t.find("\r\n") != std::string::npos) c.notes.push_back("has CRLF line ends");
    if (!t.empty() && t.back() != '\n') c.notes.push_back("its last line has no newline (possibly cut short)");
    if (trim(t).empty()) c.notes.push_back("is empty");

    auto opaque = [&] {
        c.opaque = true;
        c.format = "opaque";
        c.settings.clear();
        return c;
    };
    // Fail closed: in a format we do not parse we cannot tell which text belongs to a secret.
    for (const char* e : {".yaml", ".yml", ".toml", ".xml"})
        if (endsWith(path, e)) return opaque();
    if (t.find("-----BEGIN") != std::string::npos || t.find('\0') != std::string::npos) return opaque();
    const std::string head = trim(t.substr(0, 256));
    if (!head.empty() && head[0] == '<') return opaque();
    if (endsWith(path, ".json") || (!head.empty() && head[0] == '{')) {
        const auto p = parseJson(t, JsonLimits{32, kMaxFileBytes});
        if (!p.ok) {
            c.notes.push_back("is not valid JSON");
            return opaque();
        }
        c.format = "json";
        flattenJson(p.value, "", c.settings);
        return c;
    }

    c.format = "keyvalue";
    std::istringstream in(t);
    std::string line, section;
    int n = 0, bad = 0, content = 0;
    std::vector<int> badLines;
    std::set<std::string> seen, twice;
    while (std::getline(in, line)) {
        ++n;
        const std::string s = trim(line);
        if (s.empty() || s[0] == '#' || s[0] == ';' || s[0] == '!') continue;
        ++content;
        if (s.front() == '[' && s.back() == ']') {
            section = trim(s.substr(1, s.size() - 2));
            continue;
        }
        const auto eq = s.find_first_of("=:");
        // "key: value" and "key = value": whichever separator comes first ends the key.
        std::string key = eq == std::string::npos ? std::string() : trim(s.substr(0, eq));
        if (!plausibleKey(key)) {
            ++bad;
            if (badLines.size() < 5) badLines.push_back(n);
            continue;
        }
        std::string value = trim(s.substr(eq + 1));
        // A comment after the value, only when set apart: "#" can be part of a value.
        for (size_t h = value.find('#'); h != std::string::npos; h = value.find('#', h + 1))
            if (h > 0 && std::isspace(static_cast<unsigned char>(value[h - 1]))) {
                value = trim(value.substr(0, h));
                break;
            }
        const std::string full = section.empty() ? key : section + "." + key;
        if (!seen.insert(full).second) twice.insert(full);
        if (c.settings.size() < kMaxSettings) c.settings.push_back({full, value});
    }
    if (bad >= 3 && bad * 5 > content) return opaque();
    for (int l : badLines) c.notes.push_back("line " + std::to_string(l) + " is not a setting");
    for (const auto& k : twice)
        if (c.notes.size() < 8) c.notes.push_back("sets " + clean(k, 60) + " more than once");
    return c;
}

std::vector<Setting> parseUnitFile(const std::string& text) {
    std::vector<Setting> out;
    std::istringstream in(text);
    std::string line, section, joined;
    auto take = [&](const std::string& raw) {
        const std::string s = trim(raw);
        if (s.empty()) return;
        if (s.front() == '[' && s.back() == ']') {
            section = s.substr(1, s.size() - 2);
            return;
        }
        const auto eq = s.find('=');
        if (eq == std::string::npos || section.empty()) return;
        const std::string k = trim(s.substr(0, eq));
        if (plausibleKey(k)) out.push_back({section + "." + k, trim(s.substr(eq + 1))});
    };
    while (std::getline(in, line)) {
        const std::string s = trim(line);
        if (!s.empty() && (s[0] == '#' || s[0] == ';')) continue;  // also inside a continued line, as systemd does
        if (!line.empty() && line.back() == '\\') {
            joined += line.substr(0, line.size() - 1) + " ";
            continue;
        }
        take(joined + line);
        joined.clear();
    }
    if (!joined.empty()) take(joined);
    return out;
}

bool isListDirective(const std::string& key) {
    const auto dot = key.find('.');
    const std::string k = dot == std::string::npos ? key : key.substr(dot + 1);
    for (const char* p : {"Exec", "Condition", "Assert", "Environment", "Listen", "On", "IPAddress", "Load", "Set"})
        if (startsWith(k, p)) return true;
    static const std::set<std::string> kLists = {
        "After", "Before", "Wants", "Requires", "Requisite", "BindsTo", "PartOf", "Upholds", "Conflicts", "Documentation",
        "PassEnvironment", "UnsetEnvironment", "ReadWritePaths", "ReadOnlyPaths", "InaccessiblePaths", "NoExecPaths",
        "BindPaths", "BindReadOnlyPaths", "TemporaryFileSystem", "SupplementaryGroups", "CapabilityBoundingSet",
        "AmbientCapabilities", "SystemCallFilter", "SystemCallArchitectures", "RestrictAddressFamilies",
        "RestrictNamespaces", "DeviceAllow", "StateDirectory", "RuntimeDirectory", "LogsDirectory", "CacheDirectory",
        "ConfigurationDirectory", "WantedBy", "RequiredBy", "UpheldBy", "Also", "Alias", "PathExists", "PathChanged",
        "PathModified", "JoinsNamespaceOf", "RequiresMountsFor", "PropagatesReloadTo", "ReloadPropagatedFrom"};
    return kLists.count(k) > 0;
}

std::string hmacSha256Hex(const std::string& key, const std::string& data) {
    auto raw = [](const std::string& hex) {
        std::string out;
        for (size_t i = 0; i + 1 < hex.size(); i += 2) out.push_back(static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16)));
        return out;
    };
    std::string k = key.size() > 64 ? raw(sha256Hex(key)) : key;
    k.resize(64, '\0');
    std::string inner = k, outer = k;
    for (auto& ch : inner) ch = static_cast<char>(ch ^ 0x36);
    for (auto& ch : outer) ch = static_cast<char>(ch ^ 0x5c);
    return sha256Hex(outer + raw(sha256Hex(inner + data)));
}

std::string randomHex(size_t bytes) {
    std::ifstream f("/dev/urandom", std::ios::binary);
    std::string out;
    for (size_t i = 0; i < bytes; ++i) {
        const int c = f.get();
        if (c == EOF) return {};
        char h[3];
        std::snprintf(h, sizeof h, "%02x", static_cast<unsigned>(c & 0xff));
        out += h;
    }
    return out;
}

Json captureConfigState(const AppConfig& app, const UnitConfigEnv& env, const std::string& hmacKey, int64_t deadlineMs,
                        std::string& error) {
    const auto& extra = app.configMask;
    Json state = Json::object();
    Json cfg = Json::array();
    for (const std::string& path : app.configFiles) {
        const FileRead r = readRegular(path);
        Json f = Json::object().set("file", str(path)).set("status", str(r.status));
        if (const std::string t = linkTarget(path); !t.empty()) f.set("link_target", str(t));
        if (r.ctimeMs) f.set("ctime_ms", Json::integer(r.ctimeMs));
        if (r.status == "ok") {
            const ParsedConfig p = parseConfig(path, r.text);
            f.set("format", str(p.format));
            Json notes = Json::array();
            for (const auto& n : p.notes) notes.push(str(n));
            f.set("notes", std::move(notes));
            f.set("hmac", str(hmacSha256Hex(hmacKey, r.text)));
            if (p.opaque) {
                Json lines = Json::array();
                std::istringstream in(r.text);
                std::string l;
                while (std::getline(in, l) && lines.items().size() < 2000) lines.push(str(hmacSha256Hex(hmacKey, l).substr(0, 16)));
                f.set("lines", std::move(lines));
            } else {
                Json ss = Json::array();
                for (const Setting& s : p.settings) ss.push(settingJson(s, extra, hmacKey));
                f.set("settings", std::move(ss));
            }
        }
        cfg.push(std::move(f));
    }
    state.set("config", std::move(cfg));
    Json priv = Json::array();
    for (const std::string& path : app.privateFiles) priv.push(privateFileJson(path));
    state.set("private_files", std::move(priv));

    // The unit and the units it declares a relation to.
    std::vector<std::pair<std::string, std::string>> units = {{app.unit, "self"}};
    tools::SystemctlQuery q(env.systemctl, env.cancel, env.journalctl);
    const tools::ToolResult deps = q.dependencies(app.unit, deadlineMs);
    if (deps.status == "ok")
        for (const Json& d : list(deps.data, "dependencies")) units.emplace_back(sval(d, "unit"), sval(d, "relation"));
    std::vector<std::string> argv = {env.systemctl, "show", "--no-pager"};
    for (const char* p : {"Id", "FragmentPath", "DropInPaths", "NeedDaemonReload"}) {
        argv.emplace_back("-p");
        argv.emplace_back(p);
    }
    for (const char* p : kEffective) {
        argv.emplace_back("-p");
        argv.emplace_back(p);
    }
    for (const auto& u : units) argv.push_back(u.first);
    const auto c = tools::runCapture(argv, deadlineMs, env.cancel, 131072);
    Json uj = Json::array();
    if (c.exited && c.exit_code == 0) {
        for (const auto& props : tools::parseSystemctlShow(c.out)) {
            const auto id = props.find("Id");
            if (id == props.end()) continue;
            for (const auto& u : units)
                if (u.first == id->second) uj.push(unitJson(u.second, props, extra, hmacKey));
        }
    } else {
        error = "systemctl show failed";
    }
    state.set("units", std::move(uj));
    state.set("unit_files", addedUnitFiles(env, extra, hmacKey));
    return state;
}

Json configSnapshotJson(const std::string& unit, const std::string& learnedAt, const std::string& hmacKey, Json state) {
    return Json::object()
        .set("format", str("edgeagent-unitconfig/1"))
        .set("unit", str(unit))
        .set("learned_at", str(learnedAt))
        .set("hmac_key", str(hmacKey))
        .set("state", std::move(state));
}

ConfigSnapshot loadConfigSnapshot(const std::string& path, const std::string& unit) {
    ConfigSnapshot s;
    std::ifstream f(path);
    if (!f) {
        s.status = access(path.c_str(), F_OK) == 0 ? "unreadable" : "absent";
        return s;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    const auto p = parseJson(ss.str(), JsonLimits{32, 1 << 16});
    s.status = "unreadable";
    if (!p.ok || sval(p.value, "format") != "edgeagent-unitconfig/1" || sval(p.value, "unit") != unit || !p.value.find("state")) return s;
    s.status = "ok";
    s.learnedAt = sval(p.value, "learned_at");
    s.hmacKey = sval(p.value, "hmac_key");
    s.state = *p.value.find("state");
    return s;
}

Json systemdMessagesFromJournal(const std::string& jsonLines, int64_t sinceBootMs) {
    struct Group {
        std::string kind, id, text;
        int64_t count = 0, first = 0, last = 0;
    };
    std::vector<Group> groups;
    std::istringstream in(jsonLines);
    std::string line;
    while (std::getline(in, line)) {
        const auto p = parseJson(line, JsonLimits{8, 65536});
        if (!p.ok) continue;
        const std::string msg = sval(p.value, "MESSAGE");
        const int64_t t = std::strtoll(sval(p.value, "__MONOTONIC_TIMESTAMP").c_str(), nullptr, 10) / 1000;
        if (msg.empty() || t < sinceBootMs) continue;
        std::string kind, id;
        for (const Kind& k : kKinds)
            if (kind.empty() && msg.find(k.text) != std::string::npos) kind = k.kind;
        if (kind.empty()) {
            const std::string priority = sval(p.value, "PRIORITY");
            if (priority.empty() || std::atoi(priority.c_str()) > 4) continue;
            kind = "other";
            for (char ch : msg) id.push_back(std::isdigit(static_cast<unsigned char>(ch)) ? '#' : ch);
        } else if (const auto at = msg.find("exited, "); at != std::string::npos) {
            id = msg.substr(at);  // a different exit status is a different entry
        }
        auto it = std::find_if(groups.begin(), groups.end(), [&](const Group& g) { return g.kind == kind && g.id == id; });
        if (it == groups.end()) it = groups.insert(groups.end(), Group{kind, id, "", 0, t, t});
        ++it->count;
        it->last = t;
        it->text = msg;
    }
    Json out = Json::array();
    for (const Group& g : groups) {
        if (out.items().size() >= 20) break;
        const MaskedValue m = maskValue("", g.text, {});
        out.push(Json::object()
                     .set("kind", str(g.kind))
                     .set("count", Json::integer(g.count))
                     .set("first_boot_ms", Json::integer(g.first))
                     .set("last_boot_ms", Json::integer(g.last))
                     .set("text", str(clean(m.whole ? "***" : m.text, kMaxValue))));
    }
    return out;
}

Json systemdMessages(const std::string& unit, const UnitConfigEnv& env, int64_t sinceBootMs, int64_t deadlineMs,
                     std::string& error) {
    const auto r = tools::runCapture({env.journalctl, "-b", "-q", "--no-pager", "-o", "json", "-n", "200",
                                      "--output-fields=MESSAGE,PRIORITY,__MONOTONIC_TIMESTAMP", "_PID=1", "UNIT=" + unit},
                                     deadlineMs, env.cancel, 1 << 20);
    if (!r.exited || r.exit_code != 0) {
        error = "journalctl failed";
        return Json::array();
    }
    return systemdMessagesFromJournal(r.out, sinceBootMs);
}

Json unitConfigEvidence(const std::string& unit, const ConfigSnapshot& snapshot, const Json& state, Json messages,
                        int64_t runStartWallMs, std::vector<std::string>* changed) {
    const bool have = snapshot.status == "ok";
    std::vector<std::string> findings;
    size_t differences = 0;
    auto say = [&](std::string s, bool difference = true, bool fromSnapshot = true) {
        if (changed && difference && fromSnapshot) changed->push_back(s);
        findings.push_back(std::move(s));
        if (difference) ++differences;
    };
    // The run started before the file reached its present state: it read something else.
    auto changedAfterStart = [&](int64_t ctime) { return runStartWallMs > 0 && ctime > runStartWallMs + 500; };

    Json files = Json::array();
    for (const Json& f : list(state, "config")) {
        const std::string path = sval(f, "file"), name = baseName(path), status = sval(f, "status");
        const Json* w = have ? entry(snapshot.state, "config", "file", path) : nullptr;
        Json out = Json::object().set("file", str(path)).set("status", str(status));
        if (f.findString("link_target")) out.set("link_target", *f.find("link_target"));
        bool show = status != "ok" && status != "absent";
        if (have && !w) say(name + ": not in the snapshot (declared in apps.d after it was taken)", false);
        const std::string wasStatus = w ? sval(*w, "status") : "";
        const std::string since = wasStatus == "ok" ? "; it could be read when the snapshot was taken" : "";
        if (status == "unreadable") say(name + ": agentd has no permission to read it" + since, !since.empty());
        if (status == "too_large" || status == "not_regular") say(name + ": not read (" + status + ")" + since, !since.empty());
        if (w && wasStatus == "ok" && status == "absent") {
            say(name + ": the file is gone; it existed when the snapshot was taken");
            show = true;
        }
        if (w && wasStatus == "absent" && status != "absent") {
            say(name + ": the file did not exist when the snapshot was taken");
            out.set("new_file", Json::boolean(true));
            show = true;
        }
        if (status == "ok") {
            const bool after = changedAfterStart(ival(f, "ctime_ms"));
            const bool same = w && sval(*w, "hmac") == sval(f, "hmac");
            if (after) {
                out.set("changed_after_run_start", Json::boolean(true));
                say(name + ": written after the investigated run started, so the run read something else" +
                        (same ? " (it is now as in the snapshot)" : ""),
                    true);
                show = true;
            }
            Json notes = Json::array();
            for (const Json& n : list(f, "notes")) {
                const auto& old = w ? list(*w, "notes") : list(Json(), "");
                const bool known = std::any_of(old.begin(), old.end(), [&](const Json& o) { return o.asString() == n.asString(); });
                notes.push(n);
                if (!known) {
                    say(name + ": " + n.asString(), have);
                    show = true;
                }
            }
            if (!notes.items().empty()) out.set("notes", std::move(notes));
            if (w && !same) {
                if (sval(f, "format") == "opaque" || sval(*w, "format") == "opaque") {
                    const auto &a = list(*w, "lines"), &b = list(f, "lines");
                    Json lines = Json::array();
                    for (size_t i = 0; i < std::max(a.size(), b.size()) && lines.items().size() < 20; ++i)
                        if (i >= a.size() || i >= b.size() || a[i].asString() != b[i].asString())
                            lines.push(Json::integer(static_cast<int64_t>(i + 1)));
                    out.set("changed_lines", std::move(lines));
                    out.set("values", str("not shown: a format agentd does not parse"));
                    if (wasStatus == "ok") say(name + ": differs from the snapshot (format not parsed; no values shown)");
                    show = true;
                } else {
                    Json ch = changesOf(list(*w, "settings"), list(f, "settings"), false);
                    const size_t n = ch.items().size();
                    if (n && wasStatus == "ok") {
                        std::string keys;  // by name: this sentence is all an event or a summary shows
                        for (size_t i = 0; i < std::min<size_t>(n, 3); ++i) keys += (i ? ", " : "") + clean(sval(ch.items()[i], "key"), 60);
                        say(name + ": " + plural(n, "setting differs", "settings differ") + " from the snapshot (" + keys + (n > 3 ? ", ..." : "") + ")");
                    }
                    if (!n && wasStatus == "ok" && list(out, "notes").empty())
                        say(name + ": differs from the snapshot, but no setting does (comments or layout)", false);
                    if (n) out.set("changes", capped(std::move(ch), out, "changes_total"));
                    show = true;
                }
            }
        }
        if (show) files.push(std::move(out));
    }

    Json priv = Json::array();
    for (const Json& f : list(state, "private_files")) {
        const std::string path = sval(f, "path");
        const Json* w = have ? entry(snapshot.state, "private_files", "path", path) : nullptr;
        const bool dangling = f.find("target_exists") && !f.find("target_exists")->asBool();
        std::vector<std::string> what;
        if (w)
            for (const char* k : {"status", "type", "target", "mode", "owner"})
                if (sval(*w, k) != sval(f, k)) what.push_back(std::string(k) + " was " + (sval(*w, k).empty() ? "none" : sval(*w, k)));
        const bool touched = w && what.empty() && ival(*w, "ctime_ms") != ival(f, "ctime_ms");
        if (what.empty() && !touched && !dangling) continue;
        Json out = f;
        if (!what.empty()) {
            std::string s;
            for (const auto& x : what) s += (s.empty() ? "" : ", ") + x;
            out.set("changed", str(s));
        } else if (touched) {
            out.set("changed", str("written or replaced since the snapshot; the content is not read"));
        }
        if (dangling) say(path + ": a link to " + sval(f, "target") + ", which does not exist", have, touched || !what.empty());
        else if (sval(f, "status") == "absent") say(path + ": is gone");
        else say(path + ": changed since the snapshot (" + (what.empty() ? "written or replaced" : what.front()) + ")");
        priv.push(std::move(out));
    }

    Json units = Json::array();
    for (const Json& u : list(state, "units")) {
        const std::string name = sval(u, "unit");
        const Json* w = have ? entry(snapshot.state, "units", "unit", name) : nullptr;
        const Json* reload = u.find("needs_daemon_reload");
        const bool stale = reload && reload->asBool();
        Json out = Json::object().set("unit", str(name)).set("relation", *u.find("relation"));
        Json addedFiles = Json::array(), goneFiles = Json::array();
        auto has = [](const std::vector<Json>& v, const std::string& p) {
            return std::any_of(v.begin(), v.end(), [&](const Json& f) { return sval(f, "path") == p; });
        };
        Json changes = Json::array();
        if (w) {
            for (const Json& f : list(u, "files"))
                if (!has(list(*w, "files"), sval(f, "path"))) addedFiles.push(str(sval(f, "path")));
            for (const Json& f : list(*w, "files"))
                if (!has(list(u, "files"), sval(f, "path"))) goneFiles.push(str(sval(f, "path")));
            changes = changesOf(list(*w, "settings"), list(u, "settings"), true);
            // A changed default or `systemctl set-property` shows only in the effective settings.
            if (changes.items().empty())
                for (Json c : changesOf(list(*w, "effective"), list(u, "effective"), false).items()) changes.push(c.set("effective", Json::boolean(true)));
        } else if (!have && list(u, "files").size() > 1) {
            Json drop = Json::array();
            for (size_t i = 1; i < list(u, "files").size(); ++i) drop.push(str(sval(list(u, "files")[i], "path")));
            out.set("drop_ins", std::move(drop));
            units.push(out);
        }
        const size_t n = changes.items().size();
        const bool self = sval(u, "relation") == "self";
        if (self && w == nullptr && !have) out.set("effective", *u.find("effective"));
        if (stale) say(name + ": its files changed, but systemd still uses the old ones (daemon-reload needed)");
        if (n || !addedFiles.items().empty() || !goneFiles.items().empty()) {
            say(name + ": " + plural(n, "setting differs", "settings differ") + " from the snapshot" +
                (addedFiles.items().empty() ? "" : " (added file " + baseName(addedFiles.items().front().asString()) + ")") +
                (goneFiles.items().empty() ? "" : " (removed file " + baseName(goneFiles.items().front().asString()) + ")"));
            if (!addedFiles.items().empty()) out.set("added_files", std::move(addedFiles));
            if (!goneFiles.items().empty()) out.set("removed_files", std::move(goneFiles));
            out.set("changes", capped(std::move(changes), out, "changes_total"));
            if (stale) out.set("needs_daemon_reload", Json::boolean(true));
            units.push(std::move(out));
        } else if (stale) {
            units.push(out.set("needs_daemon_reload", Json::boolean(true)));
        }
    }

    Json added = Json::array();
    size_t addedTotal = 0;
    if (have)
        for (const Json& u : list(state, "unit_files")) {
            const Json* w = entry(snapshot.state, "unit_files", "file", sval(u, "file"));
            if (w && ival(*w, "ctime_ms") == ival(u, "ctime_ms")) continue;
            if (++addedTotal > kMaxNewUnits) continue;
            Json out = u;
            // Shown as text, not as settings.
            Json ex = Json::array();
            for (const Json& e : list(u, "exec")) ex.push(str(e.find("masked") ? "***" : clean(sval(e, "value"), kMaxValue)));
            if (u.find("exec")) out.set("exec", std::move(ex));
            if (w) out.set("changed", Json::boolean(true));
            say(sval(u, "unit") + (w ? ": this unit was changed since the snapshot" : ": this unit was added since the snapshot") +
                    " (it may have nothing to do with the problem)",
                true, false);
            added.push(std::move(out));
        }

    for (const Json& m : messages.items())
        for (const Kind& k : kKinds)
            if (k.finding && sval(m, "kind") == k.kind)
                if (std::find(findings.begin(), findings.end(), k.finding) == findings.end()) say(k.finding, false);

    const size_t nc = list(state, "config").size(), np = list(state, "private_files").size(), nu = list(state, "units").size();
    if (!have)
        findings.insert(findings.begin(), snapshot.status == "absent"
                                              ? "no snapshot of a normal state was taken, so what changed is not known"
                                              : "the snapshot cannot be read, so what changed is not known");
    else if (differences == 0)
        findings.insert(findings.begin(), "no difference from the snapshot in " + plural(nc, "configuration file", "configuration files") + ", " +
                                              plural(np, "private file", "private files") + " and " + plural(nu, "unit", "units"));

    Json d = Json::object();
    d.set("service_id", str(unit)).set("untrusted", Json::boolean(true));
    Json snap = Json::object().set("status", str(snapshot.status));
    if (have) snap.set("learned_at", str(snapshot.learnedAt));
    d.set("snapshot", std::move(snap));
    d.set("checked", Json::object()
                         .set("config", Json::integer(static_cast<int64_t>(nc)))
                         .set("private_files", Json::integer(static_cast<int64_t>(np)))
                         .set("units", Json::integer(static_cast<int64_t>(nu))));
    Json fj = Json::array();
    for (const auto& f : findings) fj.push(str(clean(f, 240)));
    d.set("findings", std::move(fj));
    d.set("app_config", std::move(files));
    d.set("private_files", std::move(priv));
    d.set("unit_files", std::move(units));
    d.set("new_units", std::move(added));
    if (addedTotal > kMaxNewUnits) d.set("new_units_total", Json::integer(static_cast<int64_t>(addedTotal)));
    // What the unit runs with now, changed or not: a sandbox or a notify setting can matter unchanged.
    if (const Json* self = entry(state, "units", "relation", "self")) {
        Json eff = Json::object();
        for (const Json& e : list(*self, "effective")) eff.set(sval(e, "key"), str(e.find("masked") ? "***" : clean(sval(e, "value"), kMaxValue)));
        d.set("effective", std::move(eff));
    }
    d.set("systemd_messages", std::move(messages));
    return d;
}

ConfigDifference configDifference(const std::string& unit, const ConfigSnapshot& snapshot, const Json& state) {
    ConfigDifference d;
    if (snapshot.status != "ok") return d;
    const Json e = unitConfigEvidence(unit, snapshot, state, Json::array(), 0, &d.findings);
    if (d.findings.empty()) return d;
    std::string all;
    for (const auto& f : d.findings) all += f + "\n";
    all += e.find("private_files")->dump();
    // The values too. A masked or cut one looks the same after a second change, so a file or unit that
    // differs also counts with all it holds.
    for (const Json& f : list(e, "app_config")) {
        all += f.dump();
        if (const Json* s = entry(state, "config", "file", sval(f, "file"))) all += sval(*s, "hmac");
    }
    for (const Json& u : list(e, "unit_files")) {
        all += u.dump();
        if (const Json* s = entry(state, "units", "unit", sval(u, "unit")))
            if (const Json* set = s->find("settings")) all += set->dump();
    }
    d.key = sha256Hex(all);
    return d;
}

Json ConfigWatch::feed(const std::string& unit, int64_t startMs, const std::string& learnedAt, const ConfigDifference& d,
                       bool covered) {
    if (d.key.empty()) {
        seen_.clear();
        reported_.clear();
        checkedStart_ = startMs;
        return Json();
    }
    const std::string key = learnedAt + "|" + d.key;
    const bool confirmed = key == seen_;
    seen_ = key;
    if (!confirmed) return Json();
    checkedStart_ = startMs;
    if (key == reported_) return Json();
    reported_ = key;
    if (covered) return Json();
    Json what = Json::array();
    for (const auto& f : d.findings)
        if (what.items().size() < 5) what.push(str(clean(f, 240)));
    Json c = Json::object().set("snapshot_learned_at", str(learnedAt)).set("differences", std::move(what));
    c.set("total", Json::integer(static_cast<int64_t>(d.findings.size())));
    return Json::object()
        .set("type", str("app_anomaly"))
        .set("source", str("app_monitor"))
        .set("severity", str("warning"))
        .set("resource_id", str(unit))
        .set("data", Json::object().set("config_changed", std::move(c)));
}

Json ConfigWatch::state() const {
    return Json::object().set("start_ms", Json::integer(checkedStart_)).set("reported", str(reported_));
}

void ConfigWatch::load(const Json& state, bool sameBoot) {
    reported_ = sval(state, "reported");
    checkedStart_ = sameBoot ? ival(state, "start_ms") : 0;
}

Json getUnitConfig(const AppConfig& app, const UnitConfigEnv& env, const std::string& part, int64_t sinceBootMs,
                   int64_t deadlineMs, std::string& error) {
    ConfigSnapshot snap = loadConfigSnapshot(app.configSnapshot, app.unit);
    if (snap.hmacKey.empty()) snap.hmacKey = randomHex(32);
    Json state = Json::object();
    if (part != "systemd_messages") state = captureConfigState(app, env, snap.hmacKey, deadlineMs, error);
    if (!error.empty()) return Json();
    Json messages = Json::array();
    if (part == "summary" || part == "systemd_messages") messages = systemdMessages(app.unit, env, sinceBootMs, deadlineMs, error);
    if (!error.empty()) return Json();
    struct timespec now {};
    clock_gettime(CLOCK_REALTIME, &now);
    const int64_t wall = static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
    const int64_t runStart = sinceBootMs > 0 ? wall - (ipc::monotonicMs() - sinceBootMs) : 0;
    Json d = part == "systemd_messages"
                 ? Json::object().set("service_id", str(app.unit)).set("untrusted", Json::boolean(true)).set("systemd_messages", std::move(messages))
                 : unitConfigEvidence(app.unit, snap, state, std::move(messages), runStart);
    d.set("part", str(part));
    auto drop = [&](std::initializer_list<const char*> keys) {
        for (const char* k : keys) d.set(k, Json::array());
    };
    if (part == "app_config") drop({"unit_files", "new_units"});
    if (part == "unit_files") drop({"app_config", "private_files"});
    // Bounded whatever the files hold: the longest list gives way first.
    while (d.dump().size() > kMaxEvidenceBytes) {
        const char* longest = nullptr;
        size_t most = 0;
        for (const char* k : {"app_config", "unit_files", "new_units", "systemd_messages", "private_files"}) {
            const size_t n = d.find(k) ? d.find(k)->dump().size() : 0;
            if (n > most && !list(d, k).empty()) {
                most = n;
                longest = k;
            }
        }
        if (!longest) break;
        Json shorter = Json::array();
        const auto& items = list(d, longest);
        if (items.size() > 1) {
            for (size_t i = 0; i < items.size() / 2; ++i) shorter.push(items[i]);
        } else {
            Json one = items.front();
            const auto& ch = list(one, "changes");
            if (ch.size() > 1) {
                Json half = Json::array();
                for (size_t i = 0; i < ch.size() / 2; ++i) half.push(ch[i]);
                if (!one.find("changes_total")) one.set("changes_total", Json::integer(static_cast<int64_t>(ch.size())));
                shorter.push(one.set("changes", std::move(half)));
            }
        }
        d.set(longest, std::move(shorter));
        d.set("cut_to_size", Json::boolean(true));
    }
    return d;
}

Json compactUnitConfig(const Json& d) {
    constexpr size_t kClip = 80;
    Json c = Json::object();
    if (const Json* s = d.find("snapshot")) c.set("snapshot", *s);
    Json cut = Json::object();
    auto note = [&](const char* what, size_t shown, size_t total) {
        if (total > shown) cut.set(what, str(std::to_string(shown) + " of " + std::to_string(total) + " shown; the full list is in the report"));
    };
    Json f = Json::array();
    for (const Json& x : list(d, "findings"))
        if (f.items().size() < 8) f.push(str(clean(x.asString(), 140)));
    note("findings", f.items().size(), list(d, "findings").size());
    c.set("findings", std::move(f));
    auto changes = [&](const char* listKey, const char* nameKey, const char* outKey, size_t max) {
        Json out = Json::array();
        size_t total = 0;
        for (const Json& e : list(d, listKey)) {
            total += static_cast<size_t>(ival(e, "changes_total", static_cast<int64_t>(list(e, "changes").size())));
            for (const Json& ch : list(e, "changes")) {
                if (out.items().size() >= max) break;
                Json x = Json::object();
                x.set("in", str(baseName(sval(e, nameKey)))).set("key", *ch.find("key"));
                if (ch.find("masked")) {
                    x.set("masked", Json::boolean(true)).set("changed", *ch.find("changed"));
                } else {
                    for (const char* k : {"was", "now"}) {
                        const Json* v = ch.find(k);
                        x.set(k, v && v->isString() ? str(clean(v->asString(), kClip)) : Json());
                    }
                    noteSameText(x);
                }
                out.push(std::move(x));
            }
        }
        note(outKey, out.items().size(), total);
        if (!out.items().empty()) c.set(outKey, std::move(out));
    };
    changes("app_config", "file", "untrusted_config_changes", 6);
    changes("unit_files", "unit", "unit_changes", 6);
    Json nu = Json::array();
    for (const Json& u : list(d, "new_units")) {
        if (nu.items().size() >= 3) break;
        Json x = Json::object().set("unit", *u.find("unit"));
        if (!list(u, "exec").empty()) x.set("exec", str(clean(list(u, "exec").front().asString(), 120)));
        nu.push(std::move(x));
    }
    note("new_units", nu.items().size(), static_cast<size_t>(ival(d, "new_units_total", static_cast<int64_t>(list(d, "new_units").size()))));
    if (!nu.items().empty()) c.set("untrusted_new_units", std::move(nu));
    Json ms = Json::array();
    for (const Json& m : list(d, "systemd_messages")) {
        if (ms.items().size() >= 5) break;
        ms.push(Json::object().set("kind", *m.find("kind")).set("count", *m.find("count")).set("text", str(clean(sval(m, "text"), 120))));
    }
    note("systemd_messages", ms.items().size(), list(d, "systemd_messages").size());
    if (!ms.items().empty()) c.set("systemd_messages", std::move(ms));
    if (!cut.members().empty()) c.set("cut", std::move(cut));
    return c;
}

}  // namespace edgeagent::investigate
