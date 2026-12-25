#include "edgeagent/scheduler/investigation_runner.hpp"

#include <algorithm>
#include <set>

#include "edgeagent/investigate/assess.hpp"
#include "edgeagent/investigate/sha256.hpp"
#include "edgeagent/investigate/unitconfig.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/netcap/capture_dir.hpp"
#include "edgeagent/version.hpp"

namespace edgeagent::scheduler {

namespace {

Json str(const std::string& s) { return Json::string(s); }

constexpr size_t kMaxTools = 9;  // 8 until get_unit_config: an investigation of every area must still fit
constexpr size_t kRequestBudgetBytes = 60000;

tools::ToolResult okResult(Json data) {
    tools::ToolResult r;
    r.status = "ok";
    r.data = std::move(data);
    return r;
}

tools::ToolResult errResult(const std::string& e) {
    tools::ToolResult r;
    r.status = "error";
    r.error = e;
    return r;
}

}  // namespace

bool isInvestigationEvent(const Json& event) {
    const std::string* t = event.findString("type");
    return t && (*t == "app_anomaly" || *t == "peer_connection_anomaly");
}

namespace {

Json intArg(int64_t lo, int64_t hi) {
    return Json::object().set("type", str("integer")).set("minimum", Json::integer(lo)).set("maximum", Json::integer(hi));
}

Json enumArg(const std::vector<std::string>& values) {
    Json v = Json::array();
    for (const auto& x : values) v.push(str(x));
    return Json::object().set("enum", std::move(v));
}

Json catalogEntry(const char* tool, const char* what, Json args = Json::object()) {
    return Json::object().set("tool", str(tool)).set("what", str(what)).set("arguments", std::move(args));
}

constexpr size_t kMaxOpenUnits = 16;

}  // namespace

Json openToolCatalog(const InvestigatedApp* app, const Json& observations) {
    std::vector<std::string> units;
    auto addUnit = [&](const std::string& u) {
        if (!u.empty() && units.size() < kMaxOpenUnits && std::find(units.begin(), units.end(), u) == units.end())
            units.push_back(u);
    };
    // The application's unit and the units its dependency evidence names, not the registry's
    // allow-list: the 1.5B model spent its steps walking unrelated allow-listed units (C2 dev
    // rehearsal, 2026-12-09).
    if (app) addUnit(app->config.unit);
    for (const Json& o : observations.items()) {
        const std::string* tool = o.findString("tool");
        const std::string* status = o.findString("status");
        if (!tool || *tool != "get_service_dependencies" || !status || *status != "ok") continue;
        const Json* data = o.find("data");
        const Json* deps = data ? data->find("dependencies") : nullptr;
        for (const Json& d : deps && deps->isArray() ? deps->items() : std::vector<Json>{})
            if (const std::string* u = d.findString("unit")) addUnit(*u);
    }
    // What this task already holds is not offered again (the grammar then cannot repeat it; the 1.5B
    // model repeated a held call after being told, dev smoke test 2026-12-09).
    std::set<std::string> held;  // "tool" or "tool|argument value"
    for (const Json& o : observations.items()) {
        const std::string* tool = o.findString("tool");
        if (!tool) continue;
        held.insert(*tool);
        if (const Json* args = o.find("arguments"))
            for (const auto& [name, v] : args->members()) {
                (void)name;
                held.insert(*tool + "|" + (v.isString() ? v.asString() : v.dump()));
            }
    }
    auto notHeld = [&](const char* tool, const std::vector<std::string>& values) {
        std::vector<std::string> out;
        for (const auto& v : values)
            if (!held.count(std::string(tool) + "|" + v)) out.push_back(v);
        return out;
    };
    Json c = Json::array();
    auto offer = [&](const char* tool, const char* what, const char* argName, const std::vector<std::string>& values,
                     Json extra = Json()) {
        const auto left = notHeld(tool, values);
        if (left.empty()) return;
        Json args = Json::object().set(argName, enumArg(left));
        if (!extra.isNull())
            for (const auto& [k, v] : extra.members()) args.set(k, v);
        c.push(catalogEntry(tool, what, std::move(args)));
    };
    offer("get_service_status", "a unit's state, result, exit status and restarts", "service_id", units);
    offer("get_service_logs", "the last lines a unit logged in its current or last run", "service_id", units,
          Json::object().set("lines", intArg(1, 30)));
    offer("get_service_dependencies", "the units a unit needs or starts after, with their state", "service_id", units);
    offer("get_process_stats", "the busiest processes by CPU or memory", "sort_by", {"cpu", "rss"},
          Json::object().set("limit", intArg(1, 10)));
    if (!held.count("get_system_snapshot"))
        c.push(catalogEntry("get_system_snapshot", "CPU, memory, load and pressure over a short sample",
                            Json::object().set("sample_ms", intArg(100, 2000))));
    offer("probe_kernel_log", "kernel messages of this boot about one area", "area",
          {"network", "storage", "video", "memory", "time", "any"});
    auto offerProbe = [&](const char* tool, const char* what) {
        if (!held.count(tool)) c.push(catalogEntry(tool, what));
    };
    offerProbe("probe_time", "the system clock and its synchronisation");
    if (app && !app->config.interface.empty())
        offerProbe("probe_network", "the application's interface, address, route and listening ports");
    if (app) offerProbe("probe_storage", "space, inodes and read-only state of the application's paths");
    if (app && app->config.video) offerProbe("probe_video", "the camera's device nodes and sensor");
    if (app)
        offer("get_unit_config", "all of one part of the unit's configuration evidence, when its summary was cut", "part",
              {"app_config", "unit_files", "systemd_messages"});
    if (app && !app->config.ports.empty()) {
        Json pv = Json::array();
        for (int p : app->config.ports)
            if (!held.count("get_connection_timeline|" + std::to_string(p))) pv.push(Json::integer(p));
        if (!pv.items().empty())
            c.push(catalogEntry("get_connection_timeline", "the connections to a service port from the packet capture",
                                Json::object().set("port", Json::object().set("enum", std::move(pv)))));
    }
    return c;
}

bool resolveOpenCall(const Json& catalog, const std::string& tool, const Json& arguments, const InvestigatedApp* app,
                     int64_t sinceBootMs, Json& args, std::string& error) {
    const Json* entry = nullptr;
    for (const Json& e : catalog.items())
        if (e.findString("tool") && *e.findString("tool") == tool) entry = &e;
    if (!entry) {
        error = "'" + tool + "' is not one of open_tools";
        return false;
    }
    if (!arguments.isObject()) {
        error = "arguments must be an object";
        return false;
    }
    const Json& spec = *entry->find("arguments");
    for (const auto& [name, value] : arguments.members()) {
        (void)value;
        if (!spec.find(name)) {
            error = tool + " takes no argument '" + name + "'";
            return false;
        }
    }
    for (const auto& [name, rule] : spec.members()) {
        const Json* v = arguments.find(name);
        if (!v) {
            error = tool + " needs the argument '" + name + "'";
            return false;
        }
        if (const Json* values = rule.find("enum")) {
            const bool ok = std::any_of(values->items().begin(), values->items().end(), [&](const Json& x) {
                return x.dump() == v->dump();
            });
            if (!ok) {
                error = tool + ": '" + name + "' must be one of " + values->dump();
                return false;
            }
        } else if (!v->isInt() || v->asInt() < rule.find("minimum")->asInt() || v->asInt() > rule.find("maximum")->asInt()) {
            error = tool + ": '" + name + "' must be an integer from " + rule.find("minimum")->dump() + " to " +
                    rule.find("maximum")->dump();
            return false;
        }
    }
    // The probes' targets, in the form the fixed workflow uses.
    if (tool == "probe_network" && app) {
        Json ports = Json::array();
        for (int x : app->config.ports) ports.push(Json::integer(x));
        args = Json::object().set("interface", str(app->config.interface)).set("ports", std::move(ports));
    } else if (tool == "probe_storage" && app) {
        Json paths = Json::array();
        for (const auto& p : app->config.storage) paths.push(str(p));
        args = Json::object().set("paths", std::move(paths));
    } else if (tool == "probe_video") {
        args = Json::object().set("camera_i2c", str(app ? app->config.cameraI2c : ""));
    } else if (tool == "probe_kernel_log") {
        args = Json::object().set("area", *arguments.find("area")).set("since_boot_ms", Json::integer(sinceBootMs));
    } else if (tool == "get_unit_config" && app) {
        args = Json::object().set("service_id", str(app->config.unit)).set("part", *arguments.find("part")).set("since_boot_ms", Json::integer(sinceBootMs));
    } else if (tool == "probe_time") {
        args = Json::object();
    } else {
        args = Json::object();  // in the catalog's order, so a repeat of a fixed call is recognised
        for (const auto& [name, rule] : spec.members()) {
            (void)rule;
            args.set(name, *arguments.find(name));
        }
    }
    return true;
}

const InvestigatedApp* InvestigationRunner::appFor(const Json& event) const {
    const std::string* unit = event.findString("resource_id");
    int port = 0;
    if (const Json* d = event.find("data"))
        if (const Json* p = d->find("port"); p && p->isInt()) port = static_cast<int>(p->asInt());
    for (const auto& a : config_.apps)
        if (unit && a.config.unit == *unit) return &a;
    for (const auto& a : config_.apps)
        if (port && std::find(a.config.ports.begin(), a.config.ports.end(), port) != a.config.ports.end()) return &a;
    return nullptr;
}

tools::ToolResult InvestigationRunner::runTool(const std::string& tool, const Json& args, const InvestigatedApp* app,
                                               int64_t deadlineMs) {
    using namespace investigate;
    if (tool == "get_app_log_deviation") {
        if (!app) return errResult("no application configured for this event");
        const BaselineFile b = loadBaselineFile(app->config.baseline);
        if (!b.ok) return errResult(b.error);
        const Json* pid = args.find("run_pid");
        Json d;
        auto deviation = [&](const std::vector<logbase::Run>& runs) {
            d = appLogDeviation(runs, b.baseline, pid && pid->isInt() ? static_cast<int>(pid->asInt()) : 0,
                                ipc::monotonicMs(), config_.probe.procRoot, app->config.highOnly);
        };
        if (app->log && app->log->caughtUp()) {
            app->log->visitRuns(deviation);  // in place: no copy of the monitor's log
        } else {
            AppLog once(app->config.unit, config_.probe.journalctl, cancel_);
            std::string err;
            if (!once.pollAll(deadlineMs, err)) return errResult(err);
            once.visitRuns(deviation);
        }
        if (const Json* e = d.find("error")) return errResult(e->asString());
        d.set("unit", str(app->config.unit));
        const std::string exe = unitExecutable(config_.systemctl, app->config.unit, deadlineMs, cancel_);
        if (!exe.empty() && sha256File(exe) != b.binarySha256) d.set("baseline_stale", Json::boolean(true));
        return okResult(std::move(d));
    }
    if (tool == "get_connection_timeline") {
        netcap::TraceOptions o;
        o.servicePort = static_cast<uint16_t>(args.find("port")->asInt());
        o.maxConnections = 8;
        o.maxEventsPerConnection = 16;
        const auto r = netcap::traceCaptureDir(config_.captureDir, netcap::currentBootPrefix(config_.probe.procRoot), o);
        if (!r.ok) return errResult(r.error);
        return okResult(r.trace);
    }
    if (tool == "probe_network") {
        std::vector<int> ports;
        if (const Json* p = args.find("ports"))
            for (const Json& x : p->items()) ports.push_back(static_cast<int>(x.asInt()));
        // The application's user: a port held by another user is a finding (C2 dev rehearsal).
        const long owner = app ? unitUid(config_.systemctl, app->config.unit, deadlineMs, cancel_) : -1;
        return okResult(probeNetwork(config_.probe, args.find("interface")->asString(), ports, owner));
    }
    if (tool == "probe_storage") {
        std::vector<std::string> paths;
        for (const Json& x : args.find("paths")->items()) paths.push_back(x.asString());
        return okResult(probeStorage(config_.probe, paths));
    }
    if (tool == "probe_video") return okResult(probeVideo(config_.probe, args.find("camera_i2c")->asString()));
    if (tool == "probe_time") return okResult(probeTime(config_.probe, config_.minWallS));
    if (tool == "get_unit_config") {
        if (!app) return errResult("no application configured for this event");
        UnitConfigEnv env;
        env.systemctl = config_.systemctl;
        env.journalctl = config_.probe.journalctl;
        if (!config_.unitDirs.empty()) env.unitDirs = config_.unitDirs;
        env.cancel = cancel_;
        std::string err;
        Json d = getUnitConfig(app->config, env, args.find("part")->asString(), args.find("since_boot_ms")->asInt(), deadlineMs, err);
        if (!err.empty()) return errResult(err);
        return okResult(std::move(d));
    }
    if (tool == "probe_kernel_log") {
        Json d = probeKernelLog(config_.probe, args.find("area")->asString(), 30, args.find("since_boot_ms")->asInt(),
                                deadlineMs);
        if (const std::string* s = d.findString("status"); s && *s == "unknown") return errResult(*d.findString("error"));
        return okResult(std::move(d));
    }
    return tools_.run(tool, args, deadlineMs);
}

AssessmentOutcome assessInvestigation(const Json& event, const Json& facts, const Json& candidates,
                                      const Json& observations, const Json& rule, const std::string& taskId,
                                      const AssessmentStep& step, const AssessmentTrace& trace) {
    Json assessment;
    std::string source = "rule";
    std::string fallback;
    Json grounding = Json::object();
    Json lastRejection;
    Json attempts = Json::array();  // every model answer that was not used, with why
    uint32_t exchanges = 0;
    if (!step.modelAssesses) {
        fallback = "rule_configured";
    } else if (!step.channel) {
        fallback = "no_worker";
    }
    for (int attempt = 0; fallback.empty() && attempt < 2; ++attempt) {
        if (step.cancel && step.cancel->cancelled()) {
            fallback = "cancelled";
            break;
        }
        const int64_t now = ipc::monotonicMs();
        if (now >= step.deadlineMs) {
            fallback = "deadline";
            break;
        }
        Json context = Json::object();
        context.set("event", event);
        context.set("phase", str("assessment"));
        context.set("summary", facts.find("summary") ? *facts.find("summary") : Json());
        context.set("evidence", investigate::compactEvidence(event, observations));
        context.set("category_candidates", candidates);
        if (!lastRejection.isNull()) context.set("last_rejection", lastRejection);
        Json req = Json::object();
        req.set("version", Json::integer(kIpcProtocolVersion));
        req.set("type", str("reasoning_request"));
        req.set("task_id", str(taskId));
        req.set("step", Json::integer(attempt + 1));
        req.set("budget", Json::object().set("remaining_tool_calls", Json::integer(0)).set("deadline_ms", Json::integer(step.deadlineMs - now)));
        req.set("context", context);
        const size_t bytes = req.dump().size();
        if (bytes > kRequestBudgetBytes) {
            fallback = "request_too_large";
            break;
        }
        trace("request", Json::object().set("step", Json::integer(attempt + 1)).set("phase", str("assessment"))
                             .set("bytes", Json::integer(static_cast<int64_t>(bytes))));
        const int64_t exStart = ipc::monotonicMs();
        ipc::ExchangeResult ex = step.channel->exchange(req, std::min(step.deadlineMs, now + step.stepTimeoutMs));
        ++exchanges;
        Json t = Json::object();
        t.set("step", Json::integer(attempt + 1)).set("status", str(ipc::ioStatusName(ex.status)));
        t.set("duration_ms", Json::integer(ipc::monotonicMs() - exStart));
        if (ex.status == ipc::IoStatus::kOk) t.set("reply", ex.reply);
        else t.set("error", str(ex.error));
        trace("reply", std::move(t));
        if (ex.status != ipc::IoStatus::kOk) {
            fallback = ex.model_unavailable ? "model_unavailable" : ex.status == ipc::IoStatus::kTimeout ? "timeout" : "worker_failed";
            break;
        }
        const std::string* rtype = ex.reply.findString("type");
        if (rtype && *rtype == "worker_error") {
            const std::string* code = ex.reply.findString("code");
            const std::string* msg = ex.reply.findString("message");
            lastRejection = Json::object().set("reason", str("worker_error")).set("detail", str(msg ? *msg : ""));
            attempts.push(lastRejection);
            if (code && *code == "invalid_model_output" && attempt == 0) continue;
            fallback = "worker_error";
            break;
        }
        if (!rtype || *rtype != "assessment" || !ex.reply.find("assessment")) {
            lastRejection = Json::object().set("reason", str("unexpected_reply")).set("detail", str("expected an assessment"));
            attempts.push(lastRejection);
            continue;
        }
        investigate::AssessmentCheck chk = investigate::checkAssessment(*ex.reply.find("assessment"), candidates, observations);
        trace("policy", Json::object().set("rule", str("assessment_grounding")).set("ok", Json::boolean(chk.ok))
                            .set("checks", chk.checks));
        grounding = Json::object().set("status", str(chk.ok ? "accepted" : "rejected")).set("checks", chk.checks);
        if (chk.ok) {
            assessment = std::move(chk.assessment);
            source = "model";
            break;
        }
        lastRejection = Json::object().set("reason", str("grounding")).set("detail", str(chk.reason));
        Json a = lastRejection;
        a.set("checks", chk.checks);
        if (const Json* asg = ex.reply.find("assessment")) a.set("assessment", *asg);
        attempts.push(std::move(a));
    }
    if (assessment.isNull()) {
        if (fallback.empty()) fallback = "rejected";
        assessment = rule;
        grounding = Json::object().set("status", str("rule"));
    }
    if (!attempts.items().empty()) grounding.set("rejected_attempts", std::move(attempts));
    assessment.set("source", str(source));
    assessment.set("grounding", grounding);
    return AssessmentOutcome{std::move(assessment), source, fallback, exchanges};
}

Json InvestigationRunner::run(const Json& event, const std::string& taskId) {
    const int64_t t0 = ipc::monotonicMs();
    const int64_t deadline = t0 + config_.taskDeadlineMs;
    const std::string* corrPtr = event.findString("correlation_id");
    const std::string correlation = corrPtr ? *corrPtr : taskId;
    const std::string type = event.findString("type") ? *event.findString("type") : "";
    const Json* data = event.find("data");
    auto isCancelled = [&] { return cancel_ && cancel_->cancelled(); };
    auto trace = [&](const char* kind, Json body) {
        body.set("kind", str(kind)).set("task_id", str(taskId)).set("correlation_id", str(correlation));
        body.set("t_ms", Json::integer(ipc::monotonicMs() - t0));
        if (trace_) trace_(body);
    };
    trace("task_started", Json::object().set("event", event).set("workflow", str("investigation")));

    const InvestigatedApp* app = appFor(event);
    std::vector<Json> obs;
    std::vector<std::string> done;
    auto execute = [&](const std::string& tool, Json args, const char* origin = "rule") {
        const std::string key = tool + args.dump();
        const size_t cap = kMaxTools + static_cast<size_t>(std::max(0, config_.openSteps));
        if (obs.size() >= cap || (std::string(origin) == "rule" && obs.size() >= kMaxTools) || isCancelled() ||
            ipc::monotonicMs() >= deadline || std::find(done.begin(), done.end(), key) != done.end())
            return;
        done.push_back(key);
        const int64_t start = ipc::monotonicMs();
        tools::ToolResult r = runTool(tool, args, app, std::min(deadline, start + config_.toolTimeoutMs));
        Json o = Json::object();
        o.set("evidence_id", str(taskId + "-ev" + std::to_string(obs.size() + 1)));
        o.set("tool", str(tool)).set("arguments", args).set("origin", str(origin)).set("status", str(r.status));
        if (r.status == "ok") o.set("data", std::move(r.data));
        else o.set("error", str(r.error));
        Json t = o;
        t.set("duration_ms", Json::integer(ipc::monotonicMs() - start));
        trace("tool", std::move(t));
        obs.push_back(std::move(o));
    };
    auto lastData = [&]() -> const Json* {
        if (obs.empty()) return nullptr;
        const Json& o = obs.back();
        const std::string* s = o.findString("status");
        return s && *s == "ok" ? o.find("data") : nullptr;
    };

    // Evidence (fixed workflow).
    const std::string unit = app ? app->config.unit : (event.findString("resource_id") ? *event.findString("resource_id") : "");
    int64_t sinceMs = 0;
    std::vector<std::string> areas;
    auto portsJson = [&] {
        Json p = Json::array();
        if (app)
            for (int x : app->config.ports) p.push(Json::integer(x));
        return p;
    };
    auto unitConfig = [&](int64_t since) {
        execute("get_unit_config", Json::object().set("service_id", str(unit)).set("part", str("summary")).set("since_boot_ms", Json::integer(since)));
    };
    if (type == "peer_connection_anomaly") {
        int port = 0;
        if (data)
            if (const Json* p = data->find("port"); p && p->isInt()) port = static_cast<int>(p->asInt());
        if (!port && app && !app->config.ports.empty()) port = app->config.ports.front();
        execute("get_connection_timeline", Json::object().set("port", Json::integer(port)));
        // Mark the finding the monitor raised for refusals after readiness.
        if (data && data->find("after_ready") && !obs.empty()) {
            Json& o = obs.back();
            if (const Json* d = o.find("data")) {
                Json copy = *d;
                Json fs = Json::array();
                if (const Json* f = copy.find("findings"))
                    for (Json x : f->items()) {
                        const std::string* k = x.findString("kind");
                        if (k && *k == "connection_refused") x.set("after_ready", Json::boolean(true));
                        fs.push(std::move(x));
                    }
                copy.set("findings", std::move(fs));
                o.set("data", std::move(copy));
            }
        }
        if (app) {
            execute("probe_network", Json::object().set("interface", str(app->config.interface)).set("ports", portsJson()));
            execute("get_service_status", Json::object().set("service_id", str(unit)));
            execute("get_app_log_deviation", Json::object().set("service_id", str(unit)).set("run_pid", Json::integer(0)));
            if (const Json* d = lastData())
                if (const Json* s = d->find("run_start_boot_ms"); s && s->isInt()) sinceMs = s->asInt();
            unitConfig(sinceMs);
        }
        execute("probe_time", Json::object());
    } else {
        int64_t pid = 0;
        if (data) {
            if (const Json* p = data->find("run_pid"); p && p->isInt()) pid = p->asInt();
            if (const Json* s = data->find("run_start_boot_ms"); s && s->isInt()) sinceMs = s->asInt();
        }
        execute("get_app_log_deviation", Json::object().set("service_id", str(unit)).set("run_pid", Json::integer(pid)));
        if (const Json* d = lastData()) {
            if (const Json* s = d->find("run_start_boot_ms"); s && s->isInt()) sinceMs = s->asInt();
            areas = investigate::areasToProbe(d->find("check"));
        }
        execute("get_service_status", Json::object().set("service_id", str(unit)));
        if (app) unitConfig(sinceMs);
        auto wants = [&](const char* a) { return std::find(areas.begin(), areas.end(), a) != areas.end(); };
        if (app && wants("network")) {
            execute("probe_network", Json::object().set("interface", str(app->config.interface)).set("ports", portsJson()));
        }
        if (wants("network") || wants("time")) execute("probe_time", Json::object());
        if (app && wants("storage")) {
            Json paths = Json::array();
            for (const auto& p : app->config.storage) paths.push(str(p));
            execute("probe_storage", Json::object().set("paths", std::move(paths)));
        }
        if (wants("video")) {
            execute("probe_video", Json::object().set("camera_i2c", str(app ? app->config.cameraI2c : "")));
            execute("probe_kernel_log", Json::object().set("area", str("video")).set("since_boot_ms", Json::integer(sinceMs)));
        }
        if (wants("memory")) {
            execute("get_process_stats", Json::object().set("sort_by", str("rss")).set("limit", Json::integer(5)));
            execute("get_system_snapshot", Json::object().set("sample_ms", Json::integer(500)));
        }
        if (app && wants("network") && !app->config.ports.empty())
            execute("get_connection_timeline", Json::object().set("port", Json::integer(app->config.ports.front())));
        execute("probe_kernel_log", Json::object().set("area", str("any")).set("since_boot_ms", Json::integer(sinceMs)));
    }

    auto asArray = [&] {
        Json a = Json::array();
        for (const auto& o : obs) a.push(o);
        return a;
    };
    // The rule assesses the fixed workflow's evidence only, also in open mode (C2's rule arm).
    const Json fixedObservations = asArray();
    const Json fixedCandidates = investigate::categoryCandidates(event, fixedObservations);
    const Json rule = investigate::ruleAssessment(event, fixedCandidates, fixedObservations);

    // Open mode (C2): the model may ask for more evidence before it assesses.
    const bool open = config_.openSteps > 0 && config_.modelAssesses && channel_ != nullptr;
    int openSteps = 0;
    uint32_t openExchanges = 0;
    std::string openEnd;
    if (open) {
        // Keep one exchange's time for the assessment.
        const int64_t reserve = std::min<int64_t>(config_.stepTimeoutMs, 60000);
        Json lastRejection;
        while (openSteps < config_.openSteps) {
            if (isCancelled()) {
                openEnd = "cancelled";
                break;
            }
            const int64_t now = ipc::monotonicMs();
            if (now + reserve >= deadline) {
                openEnd = "deadline";
                break;
            }
            const Json current = asArray();
            const Json catalog = openToolCatalog(app, current);
            const Json facts = investigate::rdFacts(event, current);
            Json context = Json::object();
            context.set("event", event);
            context.set("phase", str("investigate"));
            context.set("summary", facts.find("summary") ? *facts.find("summary") : Json());
            context.set("evidence", investigate::compactEvidence(event, current));
            context.set("category_candidates", investigate::categoryCandidates(event, current));
            context.set("open_tools", catalog);
            if (!lastRejection.isNull()) context.set("last_rejection", lastRejection);
            ++openSteps;
            Json req = Json::object();
            req.set("version", Json::integer(kIpcProtocolVersion));
            req.set("type", str("reasoning_request"));
            req.set("task_id", str(taskId));
            req.set("step", Json::integer(openSteps));
            req.set("budget", Json::object()
                                  .set("remaining_tool_calls", Json::integer(config_.openSteps - openSteps + 1))
                                  .set("deadline_ms", Json::integer(deadline - reserve - now)));
            req.set("context", context);
            const size_t bytes = req.dump().size();
            if (bytes > kRequestBudgetBytes) {
                openEnd = "request_too_large";
                break;
            }
            trace("request", Json::object().set("step", Json::integer(openSteps)).set("phase", str("investigate"))
                                 .set("bytes", Json::integer(static_cast<int64_t>(bytes))));
            const int64_t exStart = ipc::monotonicMs();
            ipc::ExchangeResult ex = channel_->exchange(req, std::min(deadline - reserve, now + config_.stepTimeoutMs));
            ++openExchanges;
            Json t = Json::object();
            t.set("step", Json::integer(openSteps)).set("phase", str("investigate"))
                .set("status", str(ipc::ioStatusName(ex.status)))
                .set("duration_ms", Json::integer(ipc::monotonicMs() - exStart));
            if (ex.status == ipc::IoStatus::kOk) t.set("reply", ex.reply);
            else t.set("error", str(ex.error));
            trace("reply", std::move(t));
            if (ex.status != ipc::IoStatus::kOk) {
                openEnd = ex.model_unavailable ? "model_unavailable" : ex.status == ipc::IoStatus::kTimeout ? "timeout" : "worker_failed";
                break;
            }
            const std::string* rtype = ex.reply.findString("type");
            if (rtype && *rtype == "worker_error") {
                const std::string* code = ex.reply.findString("code");
                const std::string* msg = ex.reply.findString("message");
                // A malformed reply is the model's mistake: say so and let it try again within the steps.
                if (code && *code == "invalid_model_output") {
                    lastRejection = Json::object().set("reason", str("invalid_model_output")).set("detail", str(msg ? *msg : ""));
                    continue;
                }
                openEnd = "worker_error";
                break;
            }
            const std::string* tool = ex.reply.findString("tool");
            const Json* arguments = ex.reply.find("arguments");
            if (!rtype || *rtype != "action_proposal" || !tool) {
                lastRejection = Json::object().set("reason", str("unexpected_reply")).set("detail", str("expected a tool call"));
                continue;
            }
            if (*tool == "no_tool") {
                openEnd = "model_done";
                break;
            }
            Json args;
            std::string error;
            if (!resolveOpenCall(catalog, *tool, arguments ? *arguments : Json(), app, sinceMs, args, error)) {
                trace("policy", Json::object().set("rule", str("open_tool")).set("ok", Json::boolean(false)).set("detail", str(error)));
                lastRejection = Json::object().set("reason", str("invalid_call")).set("detail", str(error));
                continue;
            }
            const std::string key = *tool + args.dump();
            if (std::find(done.begin(), done.end(), key) != done.end()) {
                std::string held;
                for (const auto& o : obs)
                    if (*o.findString("tool") + o.find("arguments")->dump() == key) held = *o.findString("evidence_id");
                lastRejection = Json::object().set("reason", str("duplicate"))
                                    .set("detail", str("already in the evidence as " + held + "; ask for something else or no_tool"));
                continue;
            }
            lastRejection = Json();
            execute(*tool, args, "model");
        }
        if (openEnd.empty()) openEnd = "steps_used";
        trace("open_done", Json::object().set("steps", Json::integer(openSteps)).set("end", str(openEnd))
                               .set("model_tools", Json::integer(static_cast<int64_t>(obs.size() - fixedObservations.items().size()))));
    }

    const Json observations = asArray();
    Json facts = investigate::rdFacts(event, observations);
    const Json candidates = open ? investigate::withOtherCategory(investigate::categoryCandidates(event, observations))
                                 : fixedCandidates;
    Json tc = Json::object().set("categories", candidates);
    if (open) tc.set("fixed_categories", fixedCandidates);
    trace("candidates", std::move(tc));

    AssessmentStep step;
    step.channel = channel_;
    step.modelAssesses = config_.modelAssesses;
    step.deadlineMs = deadline;
    step.stepTimeoutMs = config_.stepTimeoutMs;
    step.cancel = cancel_;
    AssessmentOutcome outcome = assessInvestigation(event, facts, candidates, observations, rule, taskId, step, trace);
    Json& assessment = outcome.assessment;
    const std::string& source = outcome.source;
    const std::string& fallback = outcome.fallback;
    const uint32_t exchanges = outcome.exchanges + openExchanges;

    Json rd = Json::object();
    rd.set("version", Json::integer(1));
    for (const char* k : {"summary", "timeline", "deviations", "probes", "config"})
        if (const Json* v = facts.find(k)) rd.set(k, *v);
    rd.set("category_candidates", candidates);
    rd.set("assessment", assessment);
    if (source == "model" || open) rd.set("rule_assessment", rule);

    Json report = Json::object();
    report.set("version", Json::integer(1));
    report.set("type", str("task_report"));
    report.set("task_id", str(taskId));
    report.set("correlation_id", str(correlation));
    if (const std::string* id = event.findString("event_id")) report.set("event_id", str(*id));
    report.set("event_type", str(type));
    if (!unit.empty()) report.set("resource_id", str(unit));
    report.set("outcome", str(isCancelled() ? "cancelled" : "assessed"));
    report.set("investigation_mode", str(open ? "open" : "fixed"));
    report.set("diagnosis_source", str(source));
    if (source != "model" && !fallback.empty()) report.set("fallback_reason", str(fallback));
    report.set("hypotheses", Json::array());
    report.set("rd_report", std::move(rd));
    report.set("observations", observations);
    Json counters = Json::object();
    counters.set("tool_calls", Json::integer(static_cast<int64_t>(observations.items().size())));
    counters.set("worker_exchanges", Json::integer(exchanges));
    if (open) {
        counters.set("open_steps", Json::integer(openSteps));
        counters.set("open_end", str(openEnd));
        counters.set("fixed_tool_calls", Json::integer(static_cast<int64_t>(fixedObservations.items().size())));
    }
    report.set("counters", std::move(counters));
    report.set("duration_ms", Json::integer(ipc::monotonicMs() - t0));
    trace("task_finished", Json::object().set("outcome", *report.find("outcome")).set("diagnosis_source", str(source))
                               .set("category", *assessment.find("category")).set("side", *assessment.find("side")));
    return report;
}

}  // namespace edgeagent::scheduler
