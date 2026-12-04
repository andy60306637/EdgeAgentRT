#include "edgeagent/scheduler/investigation_runner.hpp"

#include <algorithm>

#include "edgeagent/investigate/assess.hpp"
#include "edgeagent/investigate/sha256.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/netcap/capture_dir.hpp"
#include "edgeagent/version.hpp"

namespace edgeagent::scheduler {

namespace {

Json str(const std::string& s) { return Json::string(s); }

constexpr size_t kMaxTools = 8;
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
        std::vector<logbase::Run> runs;
        if (app->log && app->log->polled()) {
            runs = app->log->runs();
        } else {
            AppLog once(app->config.unit, config_.probe.journalctl, cancel_);
            std::string err;
            if (!once.poll(deadlineMs, err)) return errResult(err);
            runs = once.runs();
        }
        const Json* pid = args.find("run_pid");
        Json d = appLogDeviation(runs, b.baseline, pid && pid->isInt() ? static_cast<int>(pid->asInt()) : 0,
                                 ipc::monotonicMs(), config_.probe.procRoot);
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
        return okResult(probeNetwork(config_.probe, args.find("interface")->asString(), ports));
    }
    if (tool == "probe_storage") {
        std::vector<std::string> paths;
        for (const Json& x : args.find("paths")->items()) paths.push_back(x.asString());
        return okResult(probeStorage(config_.probe, paths));
    }
    if (tool == "probe_video") return okResult(probeVideo(config_.probe, args.find("camera_i2c")->asString()));
    if (tool == "probe_time") return okResult(probeTime(config_.probe, config_.minWallS));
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
        context.set("evidence", investigate::compactEvidence(observations));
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
    auto execute = [&](const std::string& tool, Json args) {
        const std::string key = tool + args.dump();
        if (obs.size() >= kMaxTools || isCancelled() || ipc::monotonicMs() >= deadline ||
            std::find(done.begin(), done.end(), key) != done.end())
            return;
        done.push_back(key);
        const int64_t start = ipc::monotonicMs();
        tools::ToolResult r = runTool(tool, args, app, std::min(deadline, start + config_.toolTimeoutMs));
        Json o = Json::object();
        o.set("evidence_id", str(taskId + "-ev" + std::to_string(obs.size() + 1)));
        o.set("tool", str(tool)).set("arguments", args).set("origin", str("rule")).set("status", str(r.status));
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

    Json observations = Json::array();
    for (const auto& o : obs) observations.push(o);
    Json facts = investigate::rdFacts(event, observations);
    const Json candidates = investigate::categoryCandidates(event, observations);
    trace("candidates", Json::object().set("categories", candidates));
    const Json rule = investigate::ruleAssessment(event, candidates, observations);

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
    const uint32_t exchanges = outcome.exchanges;

    Json rd = Json::object();
    rd.set("version", Json::integer(1));
    for (const char* k : {"summary", "timeline", "deviations", "probes"})
        if (const Json* v = facts.find(k)) rd.set(k, *v);
    rd.set("category_candidates", candidates);
    rd.set("assessment", assessment);
    if (source == "model") rd.set("rule_assessment", rule);

    Json report = Json::object();
    report.set("version", Json::integer(1));
    report.set("type", str("task_report"));
    report.set("task_id", str(taskId));
    report.set("correlation_id", str(correlation));
    if (const std::string* id = event.findString("event_id")) report.set("event_id", str(*id));
    report.set("event_type", str(type));
    if (!unit.empty()) report.set("resource_id", str(unit));
    report.set("outcome", str(isCancelled() ? "cancelled" : "assessed"));
    report.set("diagnosis_source", str(source));
    if (source != "model" && !fallback.empty()) report.set("fallback_reason", str(fallback));
    report.set("hypotheses", Json::array());
    report.set("rd_report", std::move(rd));
    report.set("observations", observations);
    Json counters = Json::object();
    counters.set("tool_calls", Json::integer(static_cast<int64_t>(observations.items().size())));
    counters.set("worker_exchanges", Json::integer(exchanges));
    report.set("counters", std::move(counters));
    report.set("duration_ms", Json::integer(ipc::monotonicMs() - t0));
    trace("task_finished", Json::object().set("outcome", *report.find("outcome")).set("diagnosis_source", str(source))
                               .set("category", *assessment.find("category")).set("side", *assessment.find("side")));
    return report;
}

}  // namespace edgeagent::scheduler
