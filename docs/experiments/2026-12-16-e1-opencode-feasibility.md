# E1 feasibility: can OpenCode run the diagnosis task on the board?

Date: 2026-12-16. **Status: feasibility check only, not E1.** Nothing here is a comparison with
EdgeAgentRT; it decides how E1 can be set up. E1 is pre-registered separately.

## Question

E1 compares EdgeAgentRT's runtime with a general agent runtime (OpenCode) on the same local model,
equivalent read-only tools and the same event input (plan §8.1). The plan says that if OpenCode's
prompt or context does not suit the small model, that is reported as a non-comparable condition,
not hidden. Two things could make E1 impossible:

1. OpenCode's own prompt and tool definitions may not fit the product's model context
   (`llama-server -c 4096`).
2. Qwen2.5-1.5B may not produce tool calls OpenCode accepts.

## Setup

- **OpenCode:** v2.5.1 (released 2026-12-09), `opencode-linux-arm64.tar.gz`
  (sha256 `6afc1b95…f23372`; binary `4b96d3cd…`, 268 MB). Copied to `/root/e1/bin/` on the board;
  not in the image or the repository. It runs on the board's glibc 2.39.
- **Isolation:** `HOME=/root/e1/home` (config and state there), `opencode run --standalone`
  (a private server per run, no background service), `"update": "disable"`, `"share": "disabled"`,
  `"snapshots": false`. The board had internet access during this check.
- **Model:** the product's `edgeagent-llm` unit unchanged (Qwen2.5-1.5B-Instruct Q4_K_M, `-c 4096
  -np 1 --jinja --cache-ram 0`), started by hand with agentd stopped, so only one model was loaded.
  agentd (`1ba5b090`) was started again afterwards.
- **Prompt size:** OpenCode was first pointed at a recording endpoint
  (`benchmarks/e1_poc/capture_server.py`) instead of the model, and its requests were rendered with
  the Qwen2.5 chat template (`render_qwen.py`) and counted with `llama-tokenize` on the board (the
  product GGUF's vocabulary). The template rendering is a re-implementation, so counts may differ
  from llama-server's by a few tokens; the counts from the live run below come from llama-server.
- **Task:** one prompt, "The service edgeagent-simapp restarted 3 times in the last 10 minutes.
  Find the cause." No fault was injected (the claim in the prompt is false), so this checks the
  mechanics, not diagnosis.

## Results

### 1. OpenCode's default configuration does not fit 4096 tokens

The first model request of a session with the default agent (`build`) and default tools:

| Part | Tokens |
|---|---|
| system prompt | 1,511 |
| 12 built-in tool definitions (`edit`, `glob`, `grep`, `question`, `read`, `shell`, `skill`, `subagent`, `webfetch`, `websearch`, `write`, `execute`) | 3,291 |
| **whole first request** (template, system, tools, user message) | **4,802** |

With the model declared at 4096 tokens, OpenCode did not send this request at all: it went straight
to compaction (summarising a conversation that had not started) and stopped with
`compaction.failed`. With the model's context declared larger (32,768) it sent the request to the
recording endpoint; at 4,802 tokens it is larger than the server's 4,096 (it was not sent to the
real server).

So OpenCode as shipped cannot run on the product's model configuration. Fitting it would need a
larger context; the KV cache alone for 8192 tokens is about 224 MiB in f16 (28 KiB/token), twice
the product's.

### 2. A reduced configuration fits and works

`opencode-e1.jsonc`:

- every built-in tool denied (`permissions`: `*` deny, then `edge_*` allow);
- a custom primary agent whose `system` is one sentence (it replaces OpenCode's system prompt;
  OpenCode still appends its model name, date and working directory, 574 characters in all);
- one local MCP server, `mcp_bridge_poc.py`, offering the five read-only tools of agentd's registry
  with the same names and argument schemas (`get_service_status`, `get_service_dependencies`,
  `get_service_logs`, `get_process_stats`, `get_system_snapshot`), with `codemode: false` so the
  tools are offered directly. The five tool definitions are 2,140 characters of JSON.

Live run on the board (llama-server's counts):

| Request | Prompt tokens | Output tokens | What |
|---|---|---|---|
| 1 | 471 | 9 | session title (OpenCode's hidden `title` agent; one extra model call per session) |
| 2 | 801 | 28 | first turn: called `edge_get_service_status` for `edgeagent-simapp.service` |
| 3 | 1,059 total in the slot | 100 | final answer after the tool result |

- **Tool calls work:** the 1.5B model's tool call went through llama-server's `--jinja` tool
  parsing, OpenCode and the MCP bridge (19 ms in the bridge) and back.
- **The answer** said, correctly, that the unit had not restarted (`NRestarts` 0, active). It also
  said the memory limit was infinite, which the tool result contradicts (`MemoryMax` 256 MiB).
- **Wall time** about 11 s for the run (model already loaded).
- **Memory:** peak RSS of OpenCode's process tree in a second run, sampled every 0.5 s
  (`treemem.py`): **352 MiB** (largest OpenCode process 263 MiB, the Python MCP bridge 10.5 MiB;
  3 processes). The llama-server process is not included.

## What this means for E1

- **Report the default configuration as not runnable** on the product's model configuration
  (4,802 tokens before the event, against 4,096). That is a finding, not a failed run.
- **Run E1 with the reduced configuration.** It removes OpenCode's prompt and tools and keeps its
  runtime: session handling, the agent loop, MCP, the server. That is what H1 asks about (runtime
  overhead), and both sides then see similar prompts from the same model.
- **The tools must be the same code.** The bridge here re-implements the tools with
  `systemctl`/`journalctl`/`top`, so its outputs differ from agentd's. For E1 the bridge should call
  agentd's own `ToolExecutor` (a small command-line wrapper built from `tools/registry`), so both
  sides get byte-identical tool results.
- **Count the title call** as OpenCode's cost, and report it separately.
- **Measure the process tree,** not one PID: OpenCode starts more than one process.
- **Isolate the network** for the measured runs, or record that it was on (the product's KPI is
  offline operation).

## Files

- `benchmarks/e1_poc/`: `capture_server.py`, `render_qwen.py`, `mcp_bridge_poc.py`, `treemem.py`,
  `opencode-e1.jsonc` (the reduced configuration; `PORT` and `CTX` are filled in per run).
