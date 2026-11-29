# EdgeAgentRT

**Event-driven AI agent runtime for resource-constrained embedded Linux.**
Target: NVIDIA Jetson Orin Nano 4GB, fully offline, on a headless Yocto image.

> Status: **pre-alpha skeleton.** Nothing below is implemented or measured yet.
> All performance targets are hypotheses until backed by data in `benchmarks/`.

EdgeAgentRT treats an LLM as a *managed, schedulable, bounded and recoverable* system
service. A C++ control plane owns all decisions and state. A Python worker only proposes
actions. A local llama.cpp server runs inference. Deterministic policy decides what may
actually happen to the device. If the model is unavailable, the runtime degrades to
rule-based monitoring.

```
 Linux events ──► agentd (C++17 control plane) ──UDS──► ai-worker (Python) ──HTTP──► llama-server
                  queue · scheduler · task FSM                                      (GGUF, CUDA)
                  policy · resource · lifecycle
                  health · evidence/audit
                        │ authorized, typed actions only
                        ▼
                  action-helper (least privilege) ──► whitelisted test services
```

The first reference application is an **Embedded System Diagnostic Agent** (CPU runaway,
memory pressure, service crash → evidence → diagnosis → policy-authorized recovery → verify).

## Repository layout

| Path | Content |
| --- | --- |
| `core/` | agentd and core modules: event, scheduler, state_machine, resource, lifecycle, policy, health, memory, ipc |
| `platform/jetson/` | Jetson-specific collectors (tegrastats/sysfs/thermal/power) |
| `tools/` | static typed tool registry and read-only system tools |
| `actions/` | restricted action helper |
| `ai_worker/` | Python reasoning worker (stdlib only) |
| `applications/diagnostic_agent/` | reference application |
| `schemas/` | event and IPC JSON schemas shared by C++ and Python |
| `configs/` | example policy and runtime configuration |
| `deploy/systemd/` | service units |
| `yocto/` | `meta-edgeagentrt` layer and kas configuration for the headless image |
| `tests/` | unit, integration, fixtures, fault injection |
| `benchmarks/` | scenarios, runner, collectors (raw results are not committed) |
| `docs/` | ADRs, architecture, security, platform inventory, experiment logs |

## Host build (development)

```bash
cmake -S . -B build -DEDGEAGENT_SANITIZER=address   # or thread / undefined / empty
cmake --build build -j
ctest --test-dir build --output-on-failure
python3 -m unittest discover -s tests/unit/python
```

On Linux >= 6.6 hosts, TSan binaries abort with `unexpected memory mapping` unless ASLR
entropy is lowered: `sudo sysctl vm.mmap_rnd_bits=28`, or run a single binary under
`setarch "$(uname -m)" -R`.

## Target image

See [yocto/README.md](yocto/README.md):

```bash
yocto/scripts/kas-build.sh dev
```

## Design records

Architecture decisions are tracked in [docs/adr](docs/adr/README.md).

## License

Apache License 2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE). Model weights, llama.cpp
and NVIDIA components are not part of this repository and keep their own licenses.
