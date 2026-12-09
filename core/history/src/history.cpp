#include "edgeagent/history/history.hpp"

#include "edgeagent/version.hpp"

#include <dirent.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

namespace edgeagent::history {

namespace {

std::string sval(const Json& j, const char* k) {
    const std::string* s = j.findString(k);
    return s ? *s : std::string();
}

// A prepared statement, finalised on scope exit.
class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) { sqlite3_prepare_v2(db, sql, -1, &st_, nullptr); }
    ~Stmt() { sqlite3_finalize(st_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
    bool ok() const { return st_ != nullptr; }
    Stmt& text(int i, const std::string& v) {
        sqlite3_bind_text(st_, i, v.c_str(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
        return *this;
    }
    Stmt& integer(int i, int64_t v) {
        sqlite3_bind_int64(st_, i, v);
        return *this;
    }
    int step() { return sqlite3_step(st_); }
    void reset() {
        sqlite3_reset(st_);
        sqlite3_clear_bindings(st_);
    }
    std::string col(int i) const {
        const unsigned char* t = sqlite3_column_text(st_, i);
        return t ? reinterpret_cast<const char*>(t) : "";
    }
    int64_t colInt(int i) const { return sqlite3_column_int64(st_, i); }

private:
    sqlite3_stmt* st_ = nullptr;
};

const char* kSchema = R"sql(
CREATE TABLE IF NOT EXISTS tasks (
    task_id TEXT PRIMARY KEY,
    at_s INTEGER NOT NULL,
    event_type TEXT, source TEXT, resource_id TEXT, event_id TEXT,
    outcome TEXT, diagnosis_source TEXT, fallback_reason TEXT,
    category TEXT, side TEXT, confidence TEXT, cause TEXT,
    duration_ms INTEGER, version TEXT);
CREATE INDEX IF NOT EXISTS tasks_at ON tasks(at_s);
CREATE INDEX IF NOT EXISTS tasks_kind ON tasks(event_type, resource_id, at_s);
CREATE TABLE IF NOT EXISTS evidence (
    task_id TEXT NOT NULL REFERENCES tasks(task_id) ON DELETE CASCADE,
    evidence_id TEXT NOT NULL, tool TEXT, origin TEXT, status TEXT,
    PRIMARY KEY (task_id, evidence_id));
CREATE TABLE IF NOT EXISTS actions (
    task_id TEXT NOT NULL REFERENCES tasks(task_id) ON DELETE CASCADE,
    action_id TEXT, tool TEXT, unit TEXT, status TEXT, code TEXT);
CREATE INDEX IF NOT EXISTS actions_task ON actions(task_id);
PRAGMA user_version = 1;
)sql";

Json rowJson(const Stmt& s) {
    // columns: task_id, at_s, event_type, resource_id, outcome, diagnosis_source, category, side, cause, source
    return Json::object()
        .set("task_id", Json::string(s.col(0)))
        .set("at_s", Json::integer(s.colInt(1)))
        .set("event_type", Json::string(s.col(2)))
        .set("resource_id", Json::string(s.col(3)))
        .set("outcome", Json::string(s.col(4)))
        .set("diagnosis_source", Json::string(s.col(5)))
        .set("category", Json::string(s.col(6)))
        .set("side", Json::string(s.col(7)))
        .set("cause", Json::string(s.col(8)))
        .set("source", Json::string(s.col(9)));
}

constexpr const char* kRowCols =
    "task_id, at_s, event_type, resource_id, outcome, diagnosis_source, category, side, cause, source";

}  // namespace

TaskRow summarise(const Json& event, const Json& report, int64_t atS) {
    TaskRow r;
    r.taskId = sval(report, "task_id");
    r.atS = atS;
    r.eventType = sval(event, "type").empty() ? sval(report, "event_type") : sval(event, "type");
    r.source = sval(event, "source");
    r.resourceId = sval(event, "resource_id").empty() ? sval(report, "resource_id") : sval(event, "resource_id");
    r.eventId = sval(event, "event_id");
    r.outcome = sval(report, "outcome");
    r.diagnosisSource = sval(report, "diagnosis_source");
    r.fallbackReason = sval(report, "fallback_reason");
    if (const Json* d = report.find("duration_ms"); d && d->isInt()) r.durationMs = d->asInt();
    r.version = edgeagent::kVersion;
    const Json* rd = report.find("rd_report");
    const Json* a = rd ? rd->find("assessment") : nullptr;
    if (a && a->isObject()) {
        r.category = sval(*a, "category");
        r.side = sval(*a, "side");
        r.confidence = sval(*a, "confidence");
        if (const Json* c = a->find("most_likely_cause")) r.cause = sval(*c, "text");
    } else if (const Json* h = report.find("hypotheses"); h && h->isArray() && !h->items().empty()) {
        const Json& first = h->items().front();
        r.confidence = sval(first, "confidence");
        r.cause = sval(first, "cause");
        if (const Json* c = first.find("culprit")) r.category = sval(*c, "kind") + ":" + sval(*c, "id");
    }
    if (r.cause.size() > 300) r.cause.resize(300);
    return r;
}

Store::~Store() {
    if (db_) sqlite3_close_v2(db_);
}

bool Store::exec(const char* sql, std::string& error) {
    char* msg = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &msg) != SQLITE_OK) {
        error = msg ? msg : "sqlite error";
        sqlite3_free(msg);
        return false;
    }
    return true;
}

bool Store::open(const std::string& path, bool readOnly, std::string& error) {
    const int flags = readOnly ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (sqlite3_open_v2(path.c_str(), &db_, flags | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK) {
        error = db_ ? sqlite3_errmsg(db_) : "cannot open " + path;
        if (db_) sqlite3_close_v2(db_);
        db_ = nullptr;
        return false;
    }
    sqlite3_busy_timeout(db_, 2000);
    if (readOnly) return true;
    // auto_vacuum must be set before the first table; it lets prune give pages back to the file system.
    if (!exec("PRAGMA auto_vacuum = INCREMENTAL; PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL; "
              "PRAGMA foreign_keys = ON;",
              error) ||
        !exec(kSchema, error)) {
        sqlite3_close_v2(db_);
        db_ = nullptr;
        return false;
    }
    return true;
}

bool Store::record(const TaskRow& row, const Json& report, std::string& error) {
    if (!db_) {
        error = "history not open";
        return false;
    }
    if (!exec("BEGIN", error)) return false;
    bool ok = true;
    {
        Stmt t(db_,
               "INSERT OR REPLACE INTO tasks (task_id, at_s, event_type, source, resource_id, event_id, outcome, "
               "diagnosis_source, fallback_reason, category, side, confidence, cause, duration_ms, version) "
               "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        ok = t.ok();
        if (ok) {
            t.text(1, row.taskId).integer(2, row.atS).text(3, row.eventType).text(4, row.source).text(5, row.resourceId);
            t.text(6, row.eventId).text(7, row.outcome).text(8, row.diagnosisSource).text(9, row.fallbackReason);
            t.text(10, row.category).text(11, row.side).text(12, row.confidence).text(13, row.cause);
            t.integer(14, row.durationMs).text(15, row.version);
            ok = t.step() == SQLITE_DONE;
        }
    }
    if (ok) {
        Stmt e(db_, "INSERT OR REPLACE INTO evidence (task_id, evidence_id, tool, origin, status) VALUES (?,?,?,?,?)");
        const Json* obs = report.find("observations");
        for (const Json& o : obs && obs->isArray() ? obs->items() : std::vector<Json>{}) {
            if (!ok || !e.ok()) break;
            e.text(1, row.taskId).text(2, sval(o, "evidence_id")).text(3, sval(o, "tool"));
            e.text(4, sval(o, "origin").empty() ? "rule" : sval(o, "origin"));
            e.text(5, sval(o, "status"));
            ok = e.step() == SQLITE_DONE;
            e.reset();
        }
    }
    if (ok) {
        if (const Json* rec = report.find("recovery"); rec && rec->isObject() && rec->findString("tool")) {
            Stmt a(db_, "INSERT INTO actions (task_id, action_id, tool, unit, status, code) VALUES (?,?,?,?,?,?)");
            ok = a.ok();
            if (ok) {
                a.text(1, row.taskId).text(2, sval(*rec, "action_id")).text(3, sval(*rec, "tool")).text(4, sval(*rec, "unit"));
                a.text(5, sval(*rec, "status")).text(6, sval(*rec, "code"));
                ok = a.step() == SQLITE_DONE;
            }
        }
    }
    if (!ok) {
        error = sqlite3_errmsg(db_);
        std::string ignored;
        exec("ROLLBACK", ignored);
        return false;
    }
    return exec("COMMIT", error);
}

Json Store::similar(const std::string& eventType, const std::string& resourceId, int64_t atS, int64_t windowS,
                    int limit) const {
    Json out = Json::object().set("window_s", Json::integer(windowS));
    if (!db_) return out.set("count", Json::integer(0)).set("recent", Json::array());
    int64_t count = 0;
    {
        Stmt c(db_, "SELECT COUNT(*) FROM tasks WHERE event_type = ? AND resource_id = ? AND at_s BETWEEN ? AND ?");
        if (c.ok()) {
            c.text(1, eventType).text(2, resourceId).integer(3, atS - windowS).integer(4, atS);
            if (c.step() == SQLITE_ROW) count = c.colInt(0);
        }
    }
    Json recent = Json::array();
    const std::string sql = std::string("SELECT ") + kRowCols +
                            " FROM tasks WHERE event_type = ? AND resource_id = ? AND at_s BETWEEN ? AND ? "
                            "ORDER BY at_s DESC, rowid DESC LIMIT ?";
    Stmt s(db_, sql.c_str());
    if (s.ok()) {
        s.text(1, eventType).text(2, resourceId).integer(3, atS - windowS).integer(4, atS).integer(5, limit);
        while (s.step() == SQLITE_ROW) recent.push(rowJson(s));
    }
    return out.set("count", Json::integer(count)).set("recent", std::move(recent));
}

Json Store::list(const std::string& resourceId, const std::string& eventType, int limit) const {
    Json out = Json::array();
    if (!db_) return out;
    const std::string sql = std::string("SELECT ") + kRowCols +
                            " FROM tasks WHERE (? = '' OR resource_id = ?) AND (? = '' OR event_type = ?) "
                            "ORDER BY at_s DESC, rowid DESC LIMIT ?";
    Stmt s(db_, sql.c_str());
    if (!s.ok()) return out;
    s.text(1, resourceId).text(2, resourceId).text(3, eventType).text(4, eventType).integer(5, limit);
    while (s.step() == SQLITE_ROW) out.push(rowJson(s));
    return out;
}

int64_t Store::sizeBytes() const {
    if (!db_) return 0;
    Stmt pc(db_, "PRAGMA page_count");
    Stmt ps(db_, "PRAGMA page_size");
    Stmt fl(db_, "PRAGMA freelist_count");
    if (!pc.ok() || !ps.ok() || !fl.ok() || pc.step() != SQLITE_ROW || ps.step() != SQLITE_ROW || fl.step() != SQLITE_ROW)
        return 0;
    return (pc.colInt(0) - fl.colInt(0)) * ps.colInt(0);
}

int Store::prune(int64_t nowS, bool clockOk, const Limits& limits, std::string& error) {
    if (!db_) return 0;
    int removed = 0;
    if (clockOk) {
        Stmt d(db_, "DELETE FROM tasks WHERE at_s < ?");
        if (d.ok()) {
            d.integer(1, nowS - limits.maxAgeS);
            if (d.step() == SQLITE_DONE) removed += sqlite3_changes(db_);
        }
    }
    // Over the size cap: the oldest tenth at a time.
    for (int guard = 0; guard < 20 && sizeBytes() > limits.maxDbBytes; ++guard) {
        Stmt d(db_,
               "DELETE FROM tasks WHERE task_id IN (SELECT task_id FROM tasks ORDER BY at_s, rowid "
               "LIMIT MAX(1, (SELECT COUNT(*) FROM tasks) / 10))");
        if (!d.ok() || d.step() != SQLITE_DONE || sqlite3_changes(db_) == 0) break;
        removed += sqlite3_changes(db_);
    }
    if (removed > 0 && !exec("PRAGMA incremental_vacuum; PRAGMA wal_checkpoint(TRUNCATE);", error)) return removed;
    return removed;
}

Rotation rotateReports(const std::string& dir, int64_t nowS, bool clockOk, const Limits& limits) {
    struct F {
        std::string path;
        int64_t mtime, size;
    };
    std::vector<F> files;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.rfind("task-", 0) != 0 || n.size() < 6 || n.substr(n.size() - 5) != ".json") continue;
            struct stat st {};
            const std::string p = dir + "/" + n;
            if (lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode)) files.push_back({p, st.st_mtime, st.st_size});
        }
        closedir(d);
    }
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return a.mtime < b.mtime || (a.mtime == b.mtime && a.path < b.path); });
    int64_t total = 0;
    for (const auto& f : files) total += f.size;
    Rotation r;
    for (const auto& f : files) {
        const bool old = clockOk && f.mtime < nowS - limits.maxAgeS;
        if ((old || total > limits.maxReportBytes) && unlink(f.path.c_str()) == 0) {
            total -= f.size;
            ++r.removed;
        } else {
            ++r.kept;
        }
    }
    r.bytes = total;
    return r;
}

bool clockTrusted(const std::string& runRoot) {
    struct stat st {};
    return stat((runRoot + "/systemd/timesync/synchronized").c_str(), &st) == 0;
}

}  // namespace edgeagent::history
