// edgeagent-e1-tool: run one read-only tool call with agentd's own code (E1, evaluation only).
//
// E1 compares agentd with a general agent runtime (OpenCode) on the same tools. OpenCode reaches the
// tools through an MCP bridge (benchmarks/e1/mcp_bridge.py), which runs this program once per call,
// so both runtimes get results from the same registry, argument checks and executor as agentd's
// constrained ReAct (tools/registry): same allow-list, same timeouts, same output.
//
//   edgeagent-e1-tool TOOL 'ARGUMENTS_JSON' [--proc-root DIR] [--timeout-ms N]
//
// Prints one JSON object: {"tool", "status", "data"?, "error"?}; status as in ToolResult
// (ok | error | unsupported | timeout | cancelled), or "rejected" with "errors" when the call fails
// validateCall() (agentd's policy would refuse it). Exit status 0 when a result was printed, 2 on
// usage errors. no_tool is not a tool here (OpenCode ends a turn by answering).

#include <cstdio>
#include <cstdlib>
#include <string>

#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/tools/registry.hpp"

using edgeagent::Json;
namespace tools = edgeagent::tools;

namespace {

int usage(const char* argv0) {
    std::fprintf(stderr, "Usage: %s TOOL 'ARGUMENTS_JSON' [--proc-root DIR] [--timeout-ms N]\n", argv0);
    return 2;
}

int print(const Json& j) {
    std::printf("%s\n", j.dump().c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return usage(argv[0]);
    const std::string tool = argv[1];
    const std::string argsText = argv[2];
    std::string procRoot = "/proc";
    int64_t timeoutMs = 10000;  // TaskConfig::tool_timeout_ms
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) return usage(argv[0]);
        const std::string v = argv[++i];
        if (a == "--proc-root") {
            procRoot = v;
        } else if (a == "--timeout-ms") {
            timeoutMs = std::strtoll(v.c_str(), nullptr, 10);
            if (timeoutMs < 100 || timeoutMs > 60000) return usage(argv[0]);
        } else {
            return usage(argv[0]);
        }
    }

    Json out = Json::object();
    out.set("tool", Json::string(tool));
    const tools::ToolSpec* spec = tools::findTool(tool);
    edgeagent::JsonParseResult parsed = edgeagent::parseJson(argsText);
    std::vector<std::string> errors;
    if (!parsed.ok) {
        errors.push_back("arguments are not JSON: " + parsed.error);
    } else if (!spec || spec->terminal) {
        errors.push_back("unknown tool '" + tool + "'");
    } else {
        errors = tools::validateCall(tool, parsed.value);
    }
    if (!errors.empty()) {
        Json list = Json::array();
        for (const auto& e : errors) list.push(Json::string(e));
        out.set("status", Json::string("rejected"));
        out.set("errors", std::move(list));
        return print(out);
    }

    tools::SystemctlQuery services;
    tools::ToolExecutor executor(procRoot, &services);
    const tools::ToolResult r = executor.run(tool, parsed.value, edgeagent::ipc::monotonicMs() + timeoutMs);
    out.set("status", Json::string(r.status));
    if (r.status == "ok") out.set("data", r.data);
    if (!r.error.empty()) out.set("error", Json::string(r.error));
    return print(out);
}
