#include "edgeagent/logbase/logbase.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>

namespace edgeagent::logbase {

namespace {

bool isWordChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == ':' || c == '/' || c == '-' || c == '_';
}
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isHex(char c) { return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

bool isIpv4(const std::string& w) {
    // d.d.d.d with optional :port and /len
    size_t i = 0;
    for (int part = 0; part < 4; ++part) {
        const size_t b = i;
        while (i < w.size() && isDigit(w[i])) ++i;
        if (i == b || i - b > 3) return false;
        if (part < 3) {
            if (i >= w.size() || w[i] != '.') return false;
            ++i;
        }
    }
    while (i < w.size() && (w[i] == ':' || w[i] == '/')) {
        ++i;
        const size_t b = i;
        while (i < w.size() && isDigit(w[i])) ++i;
        if (i == b) return false;
    }
    return i == w.size();
}

bool isCode(const std::string& w) {
    return w.size() == 4 && std::isupper(static_cast<unsigned char>(w[0])) && isDigit(w[1]) && isDigit(w[2]) && isDigit(w[3]);
}

// The family of a template: its first log-code-shaped token, so lines of one code whose text varies
// (a heartbeat that names the app's state) count together as one routine. A template without a code
// is its own family.
std::string familyOf(const std::string& tmpl) {
    auto alnum = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
    for (size_t i = 0; i + 4 <= tmpl.size(); ++i)
        if ((i == 0 || !alnum(tmpl[i - 1])) && (i + 4 == tmpl.size() || !alnum(tmpl[i + 4])) && isCode(tmpl.substr(i, 4)))
            return "code " + tmpl.substr(i, 4);
    return tmpl;
}

bool isHexId(const std::string& w) {
    if (w.size() < 6) return false;
    bool digit = false, letter = false;
    for (char c : w) {
        if (!isHex(c)) return false;
        if (isDigit(c)) digit = true;
        else letter = true;
    }
    return digit && letter;
}

// A number: optional sign, digits, optional fraction.
bool parseNumber(const std::string& w, double& out) {
    if (w.empty()) return false;
    size_t i = (w[0] == '-' || w[0] == '+') ? 1 : 0;
    const size_t b = i;
    while (i < w.size() && isDigit(w[i])) ++i;
    if (i == b) return false;
    if (i < w.size() && w[i] == '.') {
        ++i;
        const size_t f = i;
        while (i < w.size() && isDigit(w[i])) ++i;
        if (i == f) return false;
    }
    if (i != w.size()) return false;
    out = std::strtod(w.c_str(), nullptr);
    return true;
}

// Each digit run becomes <n>; a single ".digits" right after it is part of the same number.
std::string digitsToN(const std::string& w) {
    std::string out;
    for (size_t i = 0; i < w.size();) {
        if (!isDigit(w[i])) {
            out += w[i++];
            continue;
        }
        while (i < w.size() && isDigit(w[i])) ++i;
        if (i + 1 < w.size() && w[i] == '.' && isDigit(w[i + 1])) {
            ++i;
            while (i < w.size() && isDigit(w[i])) ++i;
        }
        out += "<n>";
    }
    return out;
}

size_t stripTimestamp(const std::string& m) {
    // YYYY-MM-DD[ T]HH:MM:SS[.frac][ ]
    auto d = [&](size_t i) { return i < m.size() && isDigit(m[i]); };
    if (m.size() < 19) return 0;
    for (size_t i : {0u, 1u, 2u, 3u, 5u, 6u, 8u, 9u, 11u, 12u, 14u, 15u, 17u, 18u})
        if (!d(i)) return 0;
    if (m[4] != '-' || m[7] != '-' || (m[10] != ' ' && m[10] != 'T') || m[13] != ':' || m[16] != ':') return 0;
    size_t i = 19;
    if (i < m.size() && (m[i] == '.' || m[i] == ',')) {
        ++i;
        while (d(i)) ++i;
    }
    while (i < m.size() && m[i] == ' ') ++i;
    return i;
}

bool parseTimestampMs(const std::string& m, int64_t& ms) {
    if (!stripTimestamp(m)) return false;
    auto n = [&](size_t i, size_t len) { return std::atoi(m.substr(i, len).c_str()); };
    // days from civil (Howard Hinnant), good enough for ordering and differences
    int y = n(0, 4);
    const unsigned mo = static_cast<unsigned>(n(5, 2)), da = static_cast<unsigned>(n(8, 2));
    y -= mo <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (mo + (mo > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + da - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
    int64_t frac = 0;
    if (m.size() > 20 && (m[19] == '.' || m[19] == ',')) {
        std::string f = m.substr(20, 3);
        while (f.size() < 3) f += '0';
        frac = std::atoi(f.c_str());
    }
    ms = ((days * 24 + n(11, 2)) * 60 + n(14, 2)) * 60000 + n(17, 2) * 1000 + frac;
    return true;
}

std::string levelOf(const std::string& tmpl, bool supervisor) {
    std::istringstream in(tmpl);
    std::string w;
    while (in >> w) {
        if (w == "ERROR" || w == "FATAL" || w == "CRITICAL" || w == "ERR") return "error";
        if (w == "WARN" || w == "WARNING") return "warn";
        if (w == "INFO" || w == "DEBUG" || w == "TRACE") return w == "INFO" ? "info" : "debug";
    }
    if (supervisor) {
        for (const char* bad : {"Failed", "failed", "dumped", "Killing", "Watchdog timeout", "core-dump"})
            if (tmpl.find(bad) != std::string::npos) return "error";
        return "supervisor";
    }
    return "info";
}

struct Stat {
    double lo = 0, hi = 0, med = 0;
};
Stat stats(std::vector<double> v) {
    Stat s;
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    s.lo = v.front();
    s.hi = v.back();
    s.med = v[v.size() / 2];
    return s;
}

struct Seen {
    std::string tmpl;
    int64_t tMs;  // since run start
    const std::string* raw;  // the entry's message (the run outlives the sequence); not copied (E5)
    bool supervisor;
    std::vector<std::pair<std::string, double>> values;
};

// systemd writes the CPU time of a stopped unit as a span: "812ms", "21.5s", "23min 33.9s", "1h 2min 3s". The
// number of parts depends only on how long the unit ran; one form for all (2026-12-26: a run that used more than
// a minute of CPU raised app_anomaly when it was stopped normally).
void oneTimeSpan(std::string& tmpl) {
    static const std::string kBefore = ": Consumed ", kAfter = " CPU time";
    const size_t b = tmpl.find(kBefore);
    if (b == std::string::npos) return;
    const size_t s = b + kBefore.size(), e = tmpl.find(kAfter, s);
    if (e != std::string::npos) tmpl.replace(s, e - s, "<n>s");
}

std::vector<Seen> templatesOf(const Run& run) {
    std::vector<Seen> out;
    out.reserve(run.entries.size());
    for (const Entry& e : run.entries) {
        Normalized n = normalize(e.message);
        if (e.supervisor) {
            oneTimeSpan(n.tmpl);
            n.tmpl = "[supervisor] " + n.tmpl;
        }
        out.push_back({std::move(n.tmpl), e.tMs - run.startMs, &e.message, e.supervisor, std::move(n.values)});
    }
    return out;
}

// Longest subsequence of `order` that is increasing in `pos` (O(n^2), n is small).
// The heaviest subsequence of `order` that is also in order in `pos`. A line with a log code (the
// app's own structured log) weighs far more than one without: a library writing to stdout through
// a buffer (libargus's "GST_ARGUS:" lines) lands at varying places among the app's lines, and must
// not push the app's own init steps out of the spine.
std::vector<std::string> consistent(const std::vector<std::string>& order, const std::map<std::string, size_t>& pos) {
    const size_t n = order.size();
    auto weight = [&](size_t i) -> size_t { return familyOf(order[i]).rfind("code ", 0) == 0 ? 1000 : 1; };
    std::vector<size_t> len(n), prev(n, n);
    for (size_t i = 0; i < n; ++i) {
        len[i] = weight(i);
        for (size_t j = 0; j < i; ++j)
            if (pos.at(order[j]) < pos.at(order[i]) && len[j] + weight(i) > len[i]) {
                len[i] = len[j] + weight(i);
                prev[i] = j;
            }
    }
    size_t best = 0;
    for (size_t i = 1; i < n; ++i)
        if (len[i] > len[best]) best = i;
    std::vector<std::string> out;
    if (!n) return out;
    for (size_t i = best; i != n; i = prev[i]) out.push_back(order[i]);
    std::reverse(out.begin(), out.end());
    return out;
}

Json num(double v) { return std::fabs(v - std::round(v)) < 1e-9 ? Json::integer(static_cast<int64_t>(std::llround(v))) : Json::number(v, 3); }

}  // namespace

Normalized normalize(const std::string& message) {
    Normalized n;
    const std::string m = message.substr(stripTimestamp(message));
    std::string out;
    std::string lastWord;
    bool afterEquals = false;
    size_t i = 0;
    while (i < m.size()) {
        if (isWordChar(m[i])) {
            size_t j = i;
            while (j < m.size() && isWordChar(m[j])) ++j;
            std::string w = m.substr(i, j - i);
            // trailing sentence punctuation is not part of the value
            std::string tail;
            while (!w.empty() && (w.back() == '.' || w.back() == ':' || w.back() == ',')) {
                tail.insert(tail.begin(), w.back());
                w.pop_back();
            }
            double v = 0;
            if (afterEquals && !lastWord.empty() && parseNumber(w, v)) n.values.emplace_back(lastWord, v);
            if (isIpv4(w)) out += "<ip>";
            else if (isCode(w)) out += w;
            else if (isHexId(w)) out += "<x>";
            else out += digitsToN(w);
            out += tail;
            lastWord = w;
            afterEquals = false;
            i = j;
        } else {
            const char c = m[i++];
            if (c == ' ' || c == '\t') {
                if (!out.empty() && out.back() != ' ') out += ' ';
                afterEquals = false;
            } else {
                out += c;
                afterEquals = c == '=';
                if (!afterEquals) lastWord.clear();
            }
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    n.tmpl = out;
    return n;
}

bool entryFromJournalLine(const std::string& line, Entry& e, std::string* cursor) {
    if (line.empty()) return false;
    const auto p = parseJson(line);
    const std::string* msg = p.ok ? p.value.findString("MESSAGE") : nullptr;
    const std::string* mono = p.ok ? p.value.findString("__MONOTONIC_TIMESTAMP") : nullptr;
    if (cursor && p.ok)
        if (const std::string* c = p.value.findString("__CURSOR")) *cursor = *c;
    if (!msg || !mono) return false;
    e.tMs = std::strtoll(mono->c_str(), nullptr, 10) / 1000;
    const std::string* pid = p.value.findString("_PID");
    e.pid = pid ? std::atoi(pid->c_str()) : 0;
    e.supervisor = e.pid == 1;
    e.message = *msg;
    return true;
}

std::vector<Run> runsFromEntries(const std::vector<Entry>& entries) {
    // Runs are split at each new application PID. The service manager's own lines (PID 1) are held
    // until the next application line shows which run they belong to: "Starting"/"Started" lines
    // go with the new run, the rest (stopping, exit status, failure) with the run that ended. With
    // Type=notify, "Started" comes after the app's init lines, so it cannot simply open a run.
    std::vector<Run> runs;
    std::vector<Entry> held;
    auto opens = [](const std::string& m) { return m.rfind("Starting ", 0) == 0 || m.rfind("Started ", 0) == 0; };
    for (const Entry& e : entries) {
        if (e.supervisor) {
            held.push_back(e);
            continue;
        }
        const bool sameRun = !runs.empty() && runs.back().pid == e.pid;
        if (sameRun) {
            for (auto& h : held) runs.back().entries.push_back(h);
        } else {
            std::vector<Entry> next;
            for (auto& h : held) {
                if (opens(h.message) || runs.empty()) next.push_back(h);
                else runs.back().entries.push_back(h);
            }
            Run r{e.pid, next.empty() ? e.tMs : next.front().tMs, std::move(next)};
            runs.push_back(std::move(r));
        }
        held.clear();
        runs.back().entries.push_back(e);
    }
    // Trailing service-manager lines: a "Starting" line whose application has not written yet opens a
    // run of its own (pid 0, not started), the rest still belong to the run that ended.
    for (auto& h : held) {
        // only "Starting": "Started" comes after the app's own init lines (Type=notify) and is still its run
        const bool starting = h.message.rfind("Starting ", 0) == 0;
        if (runs.empty() || (starting && runs.back().pid != 0)) runs.push_back(Run{0, h.tMs, {}});
        runs.back().entries.push_back(h);
    }
    // keep each run in time order (held lines may interleave)
    for (auto& r : runs)
        std::stable_sort(r.entries.begin(), r.entries.end(), [](const Entry& a, const Entry& b) { return a.tMs < b.tMs; });
    return runs;
}

std::vector<Run> runsFromJournal(const std::string& jsonLines, size_t* skipped) {
    std::vector<Entry> entries;
    size_t bad = 0;
    std::istringstream in(jsonLines);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        Entry e;
        if (entryFromJournalLine(line, e)) entries.push_back(std::move(e));
        else ++bad;
    }
    if (skipped) *skipped = bad;
    return runsFromEntries(entries);
}

std::vector<Run> runsFromText(const std::string& text, const std::string& runStart) {
    std::vector<Run> runs;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        int64_t ms = 0;
        if (!parseTimestampMs(line, ms)) continue;
        if (runs.empty() || (!runStart.empty() && line.find(runStart) != std::string::npos)) runs.push_back(Run{0, ms, {}});
        runs.back().entries.push_back(Entry{ms, 0, false, line});
    }
    return runs;
}

LearnResult learn(const std::vector<Run>& runs, const LearnOptions& o) {
    LearnResult r;
    if (runs.size() < o.minRuns) {
        r.error = "need at least " + std::to_string(o.minRuns) + " runs, got " + std::to_string(runs.size());
        return r;
    }
    std::vector<std::vector<Seen>> seqs;
    for (const Run& run : runs) seqs.push_back(templatesOf(run));

    // counts per run
    std::map<std::string, std::vector<size_t>> counts;
    std::map<std::string, bool> supervisorOf;
    for (size_t k = 0; k < seqs.size(); ++k)
        for (const Seen& s : seqs[k]) {
            auto& c = counts[s.tmpl];
            c.resize(seqs.size(), 0);
            ++c[k];
            supervisorOf[s.tmpl] = s.supervisor;
        }
    for (auto& [t, c] : counts) c.resize(seqs.size(), 0);

    // families (see familyOf) repeated (3+ times) in every run: the steady-state routine
    std::map<std::string, std::vector<size_t>> famCounts;
    for (size_t k = 0; k < seqs.size(); ++k)
        for (const Seen& sn : seqs[k]) {
            auto& c = famCounts[familyOf(sn.tmpl)];
            c.resize(seqs.size(), 0);
            ++c[k];
        }
    // A routine also repeats over time: lines written in one burst (a library listing the camera's
    // five sensor modes at start) are 3+ per run too, but their median interval is ~0.
    std::map<std::string, std::vector<double>> famIntervals;
    for (const auto& seq : seqs) {
        std::map<std::string, int64_t> last;
        for (const Seen& sn : seq) {
            const std::string f = familyOf(sn.tmpl);
            if (auto it = last.find(f); it != last.end()) famIntervals[f].push_back(static_cast<double>(sn.tMs - it->second));
            last[f] = sn.tMs;
        }
    }
    std::set<std::string> routineFamilies;
    for (const auto& [f, c] : famCounts)
        if (std::all_of(c.begin(), c.end(), [](size_t x) { return x >= 3; }) && stats(famIntervals[f]).med >= 500)
            routineFamilies.insert(f);
    std::set<std::string> repeated;
    for (const auto& [t, c] : counts)
        if (routineFamilies.count(familyOf(t))) repeated.insert(t);

    // spine: exactly once in every run, consistent order
    std::vector<std::string> spine;
    for (const Seen& s : seqs[0]) {
        const auto& c = counts[s.tmpl];
        if (std::all_of(c.begin(), c.end(), [](size_t x) { return x == 1; })) spine.push_back(s.tmpl);
    }
    for (size_t k = 1; k < seqs.size(); ++k) {
        std::map<std::string, size_t> pos;
        for (size_t i = 0; i < seqs[k].size(); ++i) pos.emplace(seqs[k][i].tmpl, i);
        spine = consistent(spine, pos);
    }
    // When the app writes coded lines, only those and the service manager's lines make the spine: a
    // library writing to stdout through a buffer (libargus) lands at varying places, so its lines
    // would give false order and timing deviations. They stay in the vocabulary.
    {
        const bool coded = std::any_of(spine.begin(), spine.end(),
                                       [](const std::string& t) { return familyOf(t).rfind("code ", 0) == 0; });
        if (coded) {
            std::vector<std::string> kept;
            for (const auto& t : spine)
                if (familyOf(t).rfind("code ", 0) == 0 || t.rfind("[supervisor]", 0) == 0) kept.push_back(t);
            spine = std::move(kept);
        }
    }
    // A line once per run in the steady state (with routine lines before and after it in every run),
    // such as a benign warning that a fixed seed makes appear once, is neither init nor shutdown:
    // it stays in the vocabulary, not in the spine.
    {
        std::vector<std::string> kept;
        for (const auto& t : spine) {
            bool inSteadyState = true;
            for (const auto& seq : seqs) {
                size_t before = 0, after = 0;
                bool seen = false;
                for (const Seen& sn : seq) {
                    if (sn.tmpl == t) seen = true;
                    else if (repeated.count(sn.tmpl)) ++(seen ? after : before);
                }
                if (before < 2 || after < 1) {
                    inSteadyState = false;
                    break;
                }
            }
            if (!inSteadyState) kept.push_back(t);
        }
        spine = std::move(kept);
    }
    Json spineJson = Json::array();
    for (size_t i = 0; i < spine.size(); ++i) {
        std::vector<double> at, delta;
        for (const auto& seq : seqs) {
            int64_t t = 0, tp = 0;
            for (const Seen& s : seq) {
                if (s.tmpl == spine[i]) t = s.tMs;
                if (i && s.tmpl == spine[i - 1]) tp = s.tMs;
            }
            at.push_back(static_cast<double>(t));
            delta.push_back(static_cast<double>(t - tp));
        }
        const Stat a = stats(at), d = stats(delta);
        // Timed only while the app has not settled into its routine: in some run, fewer than two
        // routine lines came before this step. Later steps (shutdown after a long steady state)
        // depend on how long the run was, so only their presence and order are checked.
        size_t minRoutineBefore = SIZE_MAX;
        for (const auto& seq : seqs) {
            size_t n = 0;
            for (const Seen& s : seq) {
                if (s.tmpl == spine[i]) break;
                if (repeated.count(s.tmpl)) ++n;
            }
            minRoutineBefore = std::min(minRoutineBefore, n);
        }
        Json j = Json::object();
        j.set("template", Json::string(spine[i]));
        j.set("timed", Json::boolean(minRoutineBefore < 2));
        Json tr = Json::array();
        tr.push(num(a.lo));
        tr.push(num(a.med));
        tr.push(num(a.hi));
        j.set("t_ms", std::move(tr));
        Json dr = Json::array();
        dr.push(num(d.lo));
        dr.push(num(d.med));
        dr.push(num(d.hi));
        j.set("delta_ms", std::move(dr));
        spineJson.push(std::move(j));
    }

    // Rising keys: the value never falls within a run and rises somewhere (uptime, frames,
    // requests, and a resident size that only grows). Their level depends on how long a run was,
    // so they are checked by rate (per second, between consecutive lines of a template) instead.
    std::map<std::string, std::pair<bool, bool>> keyTrend;  // key -> (never falls, rises somewhere)
    for (const auto& seq : seqs) {
        std::map<std::pair<std::string, std::string>, double> lastV;
        for (const Seen& sn : seq)
            for (const auto& [k, v] : sn.values) {
                auto& tr = keyTrend.try_emplace(k, std::make_pair(true, false)).first->second;
                const auto key = std::make_pair(sn.tmpl, k);
                if (auto it = lastV.find(key); it != lastV.end()) {
                    if (v < it->second) tr.first = false;
                    if (v > it->second) tr.second = true;
                }
                lastV[key] = v;
            }
    }
    std::set<std::string> counters;
    for (const auto& [k, tr] : keyTrend)
        if (tr.first && tr.second) counters.insert(k);

    // vocabulary, values, periodic
    std::map<std::string, std::map<std::string, std::vector<double>>> values;
    std::map<std::string, std::map<std::string, std::vector<double>>> rates;
    for (const auto& seq : seqs) {
        std::map<std::pair<std::string, std::string>, std::pair<double, int64_t>> lastV;
        for (const Seen& s : seq) {
            // Values and rates per family (see familyOf): a heartbeat whose text names the state
            // has one range for all its states, learned from every run.
            const std::string fam = familyOf(s.tmpl);
            for (const auto& [k, v] : s.values) {
                if (!counters.count(k)) {
                    values[fam][k].push_back(v);
                    continue;
                }
                const auto key = std::make_pair(fam, k);
                if (auto it = lastV.find(key); it != lastV.end() && s.tMs > it->second.second)
                    rates[fam][k].push_back((v - it->second.first) * 1000.0 / static_cast<double>(s.tMs - it->second.second));
                lastV[key] = {v, s.tMs};
            }
        }
    }
    // Per template, the highest count per minute of run: a line that is not in every run (so not
    // "periodic"), such as a heartbeat whose text names a state, still grows with run length.
    // Runs shorter than kMinRateMs count as that long, so one line in a short run is no high rate.
    constexpr int64_t kMinRateMs = 10000;
    std::map<std::string, double> perMin;
    for (size_t k = 0; k < seqs.size(); ++k) {
        const int64_t dur = std::max<int64_t>(seqs[k].empty() ? 0 : seqs[k].back().tMs, kMinRateMs);
        std::map<std::string, size_t> n;
        for (const Seen& sn : seqs[k]) ++n[sn.tmpl];
        for (const auto& [t, x] : n) {
            perMin[t] = std::max(perMin[t], static_cast<double>(x) * 60000.0 / static_cast<double>(dur));
        }
    }
    Json vocab = Json::array();
    Json periodic = Json::array();
    for (const auto& [t, c] : counts) {
        Json j = Json::object();
        j.set("template", Json::string(t));
        j.set("level", Json::string(levelOf(t, supervisorOf[t])));
        j.set("runs", Json::integer(static_cast<int64_t>(std::count_if(c.begin(), c.end(), [](size_t x) { return x > 0; }))));
        Json cr = Json::array();
        cr.push(Json::integer(static_cast<int64_t>(*std::min_element(c.begin(), c.end()))));
        cr.push(Json::integer(static_cast<int64_t>(*std::max_element(c.begin(), c.end()))));
        j.set("count", std::move(cr));
        j.set("count_per_min", Json::number(perMin[t], 3));
        if (auto it = values.find(familyOf(t)); it != values.end()) {
            Json vj = Json::object();
            for (const auto& [k, v] : it->second) {
                const Stat s = stats(v);
                Json range = Json::array();
                range.push(num(s.lo));
                range.push(num(s.hi));
                vj.set(k, std::move(range));
            }
            j.set("values", std::move(vj));
        }
        if (auto it = rates.find(familyOf(t)); it != rates.end()) {
            Json rj = Json::object();
            for (const auto& [k, v] : it->second) {
                const Stat s = stats(v);
                Json range = Json::array();
                range.push(Json::number(s.lo, 3));
                range.push(Json::number(s.hi, 3));
                rj.set(k, std::move(range));
            }
            j.set("rates_per_s", std::move(rj));
        }
        vocab.push(std::move(j));
    }
    // periodic: per routine family, the interval between its consecutive lines; `template` is the
    // family's most frequent template, `family` is set when the family has a code
    for (const auto& f : routineFamilies) {
        std::vector<double> iv;
        std::map<std::string, size_t> members;
        for (const auto& seq : seqs) {
            int64_t last = -1;
            for (const Seen& sn : seq) {
                if (familyOf(sn.tmpl) != f) continue;
                ++members[sn.tmpl];
                if (last >= 0) iv.push_back(static_cast<double>(sn.tMs - last));
                last = sn.tMs;
            }
        }
        std::string rep;
        size_t most = 0;
        for (const auto& [t, n] : members)
            if (n > most) {
                most = n;
                rep = t;
            }
        const Stat st = stats(iv);
        Json p = Json::object();
        p.set("template", Json::string(rep));
        if (f != rep) p.set("family", Json::string(f));
        p.set("interval_ms", num(st.med));
        p.set("max_interval_ms", num(st.hi));
        periodic.push(std::move(p));
    }

    Json b = Json::object();
    b.set("format", Json::string("edgeagent-logbase/1"));
    b.set("runs", Json::integer(static_cast<int64_t>(runs.size())));
    b.set("spine", std::move(spineJson));
    b.set("vocabulary", std::move(vocab));
    b.set("periodic", std::move(periodic));
    Json ck = Json::array();
    for (const auto& k : counters) ck.push(Json::string(k));
    b.set("counter_keys", std::move(ck));
    r.baseline = std::move(b);
    r.ok = true;
    return r;
}

Json check(const Json& baseline, const Run& run, const CheckOptions& o) {
    const std::vector<Seen> seq = templatesOf(run);
    const int64_t endMs = o.nowMs ? o.nowMs - run.startMs : (seq.empty() ? 0 : seq.back().tMs);

    std::map<std::string, const Json*> vocab;
    if (const Json* v = baseline.find("vocabulary"))
        for (const Json& j : v->items()) vocab[*j.findString("template")] = &j;

    std::map<std::string, size_t> count;
    std::map<std::string, int64_t> firstT;
    std::map<std::string, size_t> firstIdx;
    for (size_t i = 0; i < seq.size(); ++i) {
        if (!count[seq[i].tmpl]++) {
            firstT[seq[i].tmpl] = seq[i].tMs;
            firstIdx[seq[i].tmpl] = i;
        }
    }

    Json devs = Json::array();
    int64_t firstDev = -1;
    auto note = [&](int64_t t) {
        if (t >= 0 && (firstDev < 0 || t < firstDev)) firstDev = t;
    };

    // spine
    Json spineOut = Json::object();
    std::string lastReached;
    int64_t lastReachedT = 0;
    size_t lastReachedIdx = 0;
    size_t reached = 0, total = 0;
    std::string prevTmpl;
    int64_t prevT = -1;
    size_t prevIdx = 0;
    bool prevFound = true;
    struct Missing {
        std::string tmpl;
        int64_t byMs;
        size_t order;
    };
    std::vector<Missing> missing;
    size_t stepNo = 0;
    if (const Json* sp = baseline.find("spine")) {
        total = sp->items().size();
        for (const Json& step : sp->items()) {
            const std::string& t = *step.findString("template");
            const auto& tr = step.find("t_ms")->items();
            const auto& dr = step.find("delta_ms")->items();
            const double tMax = tr[2].asDouble();
            const auto it = firstT.find(t);
            ++stepNo;
            if (it == firstT.end()) {
                // A run in progress is "young" for a step until the step's learned latest time; for
                // an untimed step (after the routine began: the shutdown) for as long as it runs.
                const Json* timedStep = step.find("timed");
                const bool untimed = timedStep && !timedStep->asBool();
                const bool young =
                    o.nowMs && (untimed || endMs <= static_cast<int64_t>(tMax * o.slowFactor) + o.slackMs);
                if (!young) missing.push_back({t, static_cast<int64_t>(tMax), stepNo});
                prevFound = false;
                prevTmpl = t;
                continue;
            }
            ++reached;
            const int64_t at = it->second;
            const size_t idx = firstIdx[t];
            // Out of order only if it came clearly earlier: steps written at about the same moment by
            // different writers (systemd's "Started" on READY, the app's video thread) swap places.
            if (prevT >= 0 && idx < prevIdx && prevT - at > o.slackMs) {
                Json d = Json::object();
                d.set("kind", Json::string("spine_order"));
                d.set("template", Json::string(t));
                d.set("came_before", Json::string(lastReached));
                devs.push(std::move(d));
                note(at);
            }
            const Json* timed = step.find("timed");
            if (prevFound && !prevTmpl.empty() && prevT >= 0 && (!timed || timed->asBool())) {
                const double dMax = dr[2].asDouble();
                const int64_t delta = at - prevT;
                if (static_cast<double>(delta) > dMax * o.slowFactor + static_cast<double>(o.slackMs)) {
                    Json d = Json::object();
                    d.set("kind", Json::string("spine_slow"));
                    d.set("from", Json::string(prevTmpl));
                    d.set("to", Json::string(t));
                    d.set("took_ms", Json::integer(delta));
                    d.set("baseline_max_ms", Json::integer(static_cast<int64_t>(dMax)));
                    devs.push(std::move(d));
                    note(prevT + static_cast<int64_t>(dMax * o.slowFactor) + o.slackMs);
                }
            }
            if (idx >= lastReachedIdx || lastReached.empty()) {
                lastReached = t;
                lastReachedT = at;
                lastReachedIdx = idx;
            }
            prevTmpl = t;
            prevT = at;
            prevIdx = idx;
            prevFound = true;
        }
    }
    // Consecutive missing steps form a block. A block of one step is "spine_missing"; a longer
    // block, or one at the end, is one "spine_stopped": the run stopped (and, if later steps such
    // as the shutdown still came, resumed at `resumed_at`).
    std::vector<std::string> spineOrder;
    if (const Json* sp = baseline.find("spine"))
        for (const Json& step : sp->items()) spineOrder.push_back(*step.findString("template"));
    for (size_t i = 0; i < missing.size();) {
        size_t j = i + 1;
        while (j < missing.size() && missing[j].order == missing[j - 1].order + 1) ++j;
        const size_t len = j - i;
        const bool atEnd = missing[j - 1].order == spineOrder.size();
        const size_t before = missing[i].order - 1;  // 1-based order of the step before the block
        if (len == 1 && !atEnd) {
            Json d = Json::object();
            d.set("kind", Json::string("spine_missing"));
            d.set("template", Json::string(missing[i].tmpl));
            d.set("expected_by_ms", Json::integer(missing[i].byMs));
            devs.push(std::move(d));
            note(static_cast<int64_t>(static_cast<double>(missing[i].byMs) * o.slowFactor) + o.slackMs);
        } else {
            Json d = Json::object();
            d.set("kind", Json::string("spine_stopped"));
            d.set("after", before ? Json::string(spineOrder[before - 1]) : Json());
            d.set("template", Json::string(missing[i].tmpl));  // the first step that never came
            d.set("missing_steps", Json::integer(static_cast<int64_t>(len)));
            Json next = Json::array();
            for (size_t k = i; k < j && k < i + 3; ++k) next.push(Json::string(missing[k].tmpl));
            d.set("next_expected", std::move(next));
            d.set("resumed_at", atEnd ? Json() : Json::string(spineOrder[missing[j - 1].order]));
            devs.push(std::move(d));
            int64_t at = 0;
            if (before)
                if (auto f = firstT.find(spineOrder[before - 1]); f != firstT.end()) at = f->second;
            note(at);
        }
        i = j;
    }
    spineOut.set("steps", Json::integer(static_cast<int64_t>(total)));
    spineOut.set("reached", Json::integer(static_cast<int64_t>(reached)));
    if (!lastReached.empty()) {
        spineOut.set("last_reached", Json::string(lastReached));
        spineOut.set("last_reached_ms", Json::integer(lastReachedT));
        // what the run wrote after the last spine step it reached (up to 5 lines)
        Json after = Json::array();
        for (size_t i = lastReachedIdx + 1; i < seq.size() && after.items().size() < 5; ++i) {
            if (vocab.count(seq[i].tmpl) && levelOf(seq[i].tmpl, seq[i].supervisor) == "info") continue;
            after.push(Json::string(seq[i].raw->substr(0, 200)));
        }
        if (reached < total) spineOut.set("then", std::move(after));
    }

    // novel templates, errors and warnings first
    struct Novel {
        int rank;
        int64_t t;
        std::string tmpl, raw, level;
        size_t n;
    };
    std::vector<Novel> novel;
    for (const auto& [t, n] : count) {
        if (vocab.count(t)) continue;
        bool sup = false;
        std::string raw;
        for (const Seen& s : seq)
            if (s.tmpl == t) {
                sup = s.supervisor;
                raw = *s.raw;
                break;
            }
        const std::string lvl = levelOf(t, sup);
        const int rank = lvl == "error" ? 0 : lvl == "warn" ? 1 : lvl == "supervisor" ? 2 : 3;
        novel.push_back({rank, firstT[t], t, raw, lvl, n});
    }
    std::sort(novel.begin(), novel.end(), [](const Novel& a, const Novel& b) {
        return a.rank != b.rank ? a.rank < b.rank : a.t < b.t;
    });
    for (size_t i = 0; i < novel.size() && i < o.maxNovel; ++i) {
        const Novel& x = novel[i];
        Json d = Json::object();
        d.set("kind", Json::string("novel"));
        d.set("level", Json::string(x.level));
        d.set("template", Json::string(x.tmpl));
        d.set("first_ms", Json::integer(x.t));
        d.set("count", Json::integer(static_cast<int64_t>(x.n)));
        d.set("example", Json::string(x.raw.substr(0, 240)));
        devs.push(std::move(d));
        note(x.t);
    }

    // counts above the learned range (not for routine lines: their count grows with run length).
    // The range is the larger of the learned maximum and the learned count per minute over this
    // run's length (at least 10 s), so a long run is not "high" just for being long; a burst is.
    std::set<std::string> routine, routineFamilies;
    if (const Json* per = baseline.find("periodic"))
        for (const Json& p : per->items()) {
            if (const std::string* f = p.findString("family")) routineFamilies.insert(*f);
            else routine.insert(*p.findString("template"));
        }
    std::set<std::string> counterKeys;
    if (const Json* ck = baseline.find("counter_keys"))
        for (const Json& k : ck->items()) counterKeys.insert(k.asString());
    for (const auto& [t, n] : count) {
        const auto it = vocab.find(t);
        if (it == vocab.end() || routine.count(t) || routineFamilies.count(familyOf(t))) continue;
        int64_t hi = it->second->find("count")->items()[1].asInt();
        if (const Json* pm = it->second->find("count_per_min")) {
            const double expected = pm->asDouble() * static_cast<double>(std::max<int64_t>(endMs, 10000)) / 60000.0;
            hi = std::max(hi, static_cast<int64_t>(std::ceil(expected)));
        }
        if (static_cast<int64_t>(n) > hi * 2 && static_cast<int64_t>(n) - hi >= 2) {
            Json d = Json::object();
            d.set("kind", Json::string("count_high"));
            d.set("template", Json::string(t));
            d.set("count", Json::integer(static_cast<int64_t>(n)));
            d.set("baseline_max", Json::integer(hi));
            devs.push(std::move(d));
            note(firstT[t]);
        }
    }

    // values out of the learned range
    std::map<std::pair<std::string, std::string>, std::pair<std::pair<double, int64_t>, size_t>> outOfRange;
    for (const Seen& s : seq) {
        const auto it = vocab.find(s.tmpl);
        if (it == vocab.end() || s.values.empty()) continue;
        const Json* vals = it->second->find("values");
        if (!vals) continue;
        for (const auto& [k, v] : s.values) {
            if (counterKeys.count(k)) continue;
            const Json* range = vals->find(k);
            if (!range) continue;
            const double lo = range->items()[0].asDouble(), hi = range->items()[1].asDouble();
            const double tol = std::max(o.valueMargin * (hi - lo), 0.1 * std::max(std::fabs(lo), std::fabs(hi)));
            if ((v < lo - tol && !o.highOnly.count(k)) || v > hi + tol) {
                auto& e = outOfRange[{s.tmpl, k}];
                const double worst = e.second ? e.first.first : v;
                const bool worse = v > hi ? v > worst : v < worst;
                if (!e.second) e.first = {v, s.tMs};
                else if (worse) e.first.first = v;
                ++e.second;
            }
        }
    }
    for (const auto& [key, e] : outOfRange) {
        const Json* range = vocab[key.first]->find("values")->find(key.second);
        Json d = Json::object();
        d.set("kind", Json::string("value_out_of_range"));
        d.set("template", Json::string(key.first));
        d.set("key", Json::string(key.second));
        d.set("worst", num(e.first.first));
        d.set("first_ms", Json::integer(e.first.second));
        d.set("lines", Json::integer(static_cast<int64_t>(e.second)));
        Json r = Json::array();
        r.push(num(range->items()[0].asDouble()));
        r.push(num(range->items()[1].asDouble()));
        d.set("baseline", std::move(r));
        devs.push(std::move(d));
        note(e.first.second);
    }

    // rising keys: rate per second between consecutive lines of the same template, once init is over
    // (after the run's last timed spine step): init allocates in bursts, and a slow init puts more
    // heartbeats into it than any learning run had.
    int64_t initEndMs = -1;
    if (const Json* sp = baseline.find("spine"))
        for (const Json& step : sp->items()) {
            const Json* timedStep = step.find("timed");
            if (timedStep && !timedStep->asBool()) continue;
            if (auto f = firstT.find(*step.findString("template")); f != firstT.end()) initEndMs = std::max(initEndMs, f->second);
        }
    {
        std::map<std::pair<std::string, std::string>, std::pair<double, int64_t>> lastV;
        std::map<std::pair<std::string, std::string>, std::pair<std::pair<double, int64_t>, size_t>> fast;
        for (const Seen& sn : seq) {
            if (sn.tMs <= initEndMs) continue;
            const auto it = vocab.find(sn.tmpl);
            const Json* rj = it == vocab.end() ? nullptr : it->second->find("rates_per_s");
            for (const auto& [k, v] : sn.values) {
                if (!counterKeys.count(k)) continue;
                const auto key = std::make_pair(sn.tmpl, k);
                const auto prev = lastV.find(key);
                const Json* range = rj ? rj->find(k) : nullptr;
                if (prev != lastV.end() && range && sn.tMs > prev->second.second) {
                    const double rate = (v - prev->second.first) * 1000.0 / static_cast<double>(sn.tMs - prev->second.second);
                    const double lo = range->items()[0].asDouble(), hi = range->items()[1].asDouble();
                    const double tol = std::max({o.valueMargin * (hi - lo), std::max(std::fabs(lo), std::fabs(hi)), 1.0});
                    if (rate > hi + tol || (rate < lo - tol && !o.highOnly.count(k))) {
                        auto& f = fast[key];
                        if (!f.second || std::fabs(rate) > std::fabs(f.first.first)) f.first.first = rate;
                        if (!f.second) f.first.second = sn.tMs;
                        ++f.second;
                    }
                }
                lastV[key] = {v, sn.tMs};
            }
        }
        for (const auto& [key, f] : fast) {
            const Json* range = vocab[key.first]->find("rates_per_s")->find(key.second);
            Json d = Json::object();
            d.set("kind", Json::string("rate_out_of_range"));
            d.set("template", Json::string(key.first));
            d.set("key", Json::string(key.second));
            d.set("worst_per_s", Json::number(f.first.first, 3));
            d.set("first_ms", Json::integer(f.first.second));
            d.set("lines", Json::integer(static_cast<int64_t>(f.second)));
            Json r = Json::array();
            r.push(Json::number(range->items()[0].asDouble(), 3));
            r.push(Json::number(range->items()[1].asDouble(), 3));
            d.set("baseline_per_s", std::move(r));
            devs.push(std::move(d));
            note(f.first.second);
        }
    }

    // periodic lines that stopped
    if (const Json* per = baseline.find("periodic")) {
        for (const Json& p : per->items()) {
            const std::string& t = *p.findString("template");
            const std::string* fam = p.findString("family");
            const double interval = p.find("interval_ms")->asDouble();
            if (interval <= 0 || static_cast<double>(endMs) < 3 * interval) continue;
            int64_t last = -1;
            for (const Seen& s : seq)
                if (fam ? familyOf(s.tmpl) == *fam : s.tmpl == t) last = s.tMs;
            if (last < 0) continue;  // never started: covered by the spine or vocabulary
            if (static_cast<double>(endMs - last) > 3 * interval) {
                Json d = Json::object();
                d.set("kind", Json::string("periodic_stopped"));
                d.set("template", Json::string(t));
                if (fam) d.set("family", Json::string(*fam));
                d.set("last_ms", Json::integer(last));
                d.set("interval_ms", Json::integer(static_cast<int64_t>(interval)));
                devs.push(std::move(d));
                note(last + static_cast<int64_t>(interval * 3));
            }
        }
    }

    Json out = Json::object();
    out.set("verdict", Json::string(devs.items().empty() ? "normal" : "deviates"));
    out.set("run_pid", Json::integer(run.pid));
    out.set("run_lines", Json::integer(static_cast<int64_t>(seq.size())));
    out.set("run_duration_ms", Json::integer(endMs));
    out.set("in_progress", Json::boolean(o.nowMs != 0));
    out.set("spine", std::move(spineOut));
    if (firstDev >= 0) out.set("first_deviation_ms", Json::integer(firstDev));
    out.set("deviations", std::move(devs));
    return out;
}

}  // namespace edgeagent::logbase
