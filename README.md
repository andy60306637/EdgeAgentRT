# EdgeAgentRT

**An event-driven AI agent runtime for resource-constrained embedded Linux.**
Target: NVIDIA Jetson Orin Nano 4GB, fully offline, on a headless Yocto image (L4T R36.4.4).

> **Status: engineering prototype (v0.x).**
> - **Runs on the target board:** the daemon, the investigation of application anomalies, policy-gated
>   recovery with operator approval, the on-demand model lifecycle and the task history.
> - **Measured:** every number below comes from a write-up in [docs/experiments](docs/experiments),
>   collected in the [benchmark report](docs/benchmark-report.md). Held-out sets and decision rules
>   were frozen before those runs.
> - **Faults outside the script (C2): done, negative.** No arm named the cause of any of the 12
>   sealed faults. This is not a release.

## What it does

The device runs an application, for example a camera pipeline with a network service. When something
goes wrong, EdgeAgentRT does the following:

1. **Notices it.** It watches system resources, systemd units, the application's log against a learned
   baseline, and the application's connections against captured packet headers.
2. **Gathers evidence.** It runs read-only, typed tools: unit state and logs, busiest processes,
   kernel log, clock, network, storage and camera probes.
3. **Writes a report for R&D.** The report gives a category and side, the most likely cause tied to
   evidence ids, what was ruled out, how to reproduce it, and what to check next.
4. **Fixes mild faults, if the policy allows it.** It restarts a unit, verifies the result, and keeps
   an audit record. The policy can require an operator's approval first.

The local LLM works inside that frame:

- **It never acts.** A deterministic policy decides what may happen to the device.
- **Its claims are grounded.** Every claim must cite evidence the runtime collected, and
  an answer that is ungrounded or contradicted falls back to the rule.
- **It is optional.** With no model (missing, out of memory, crashed), the runtime still monitors,
  diagnoses by rule and reports.

```
 kernel / systemd / app log / pcap headers
        │ events
        ▼
 agentd (C++17, unprivileged) ──UDS──► ai-worker (Python, stdlib) ──HTTP──► llama-server (GGUF, CUDA)
   bounded priority queue · single scheduler · task state machine          started on demand,
   typed read-only tools · grounding · policy · history (SQLite)           stopped on keep-alive
   thread health → systemd watchdog                                         or memory pressure
        │ typed, policy-checked, audited requests
        ▼
 edgeagent-helper (sandboxed) ──► restart / start / stop of allow-listed units only
        ▲
 edgeagent-ctl (root) ── approvals, operator-started investigations, history
```

## Measured so far (Jetson Orin Nano 4GB)

| What | Result | Write-up |
|---|---|---|
| agentd idle cost | 0.67 % of one core, 1.6 MiB RSS (5.7 MiB after 9 tasks); KPI ≤ 3 % and ≤ 64 MiB | [m2-daemon-on-device](docs/experiments/2026-12-01-m2-daemon-on-device.md) |
| Event storms | queue never above capacity; drops and coalescing counted; critical events first | same |
| Known faults (CPU, memory, crash), held-out | rule 30/30, model with rule fallback 22/30 (11 by the model itself; v2). The rule stays authoritative for these | [e2-p0-heldout](docs/experiments/2026-12-01-e2-p0-heldout.md) |
| Harder faults (dependency, multi-fault, misleading logs, no rule), held-out | rule 44 %, model choosing tools 53 %, fixed workflow + model **69 %** | [m3-e2-f08-f11](docs/experiments/2026-12-01-m3-e2-f08-f11.md) |
| Application anomaly reports (C1, 33 faults + 19 controls, held-out) | detected 33/33, 0/19 false events; category + side: rule 60/66, 1.5B model 54/66 → the rule writes category and side | [c1-anomaly-reports](docs/experiments/2026-12-03-c1-anomaly-reports.md) |
| Model lifecycle | cold start 2–3 s; adaptive keep-alive did not beat a fixed 60 s on held-out traces, so the default is the fixed 60 s | [e3-lifecycle](docs/experiments/2026-12-01-e3-lifecycle-baselines.md), [e3b](docs/experiments/2026-12-02-e3b-adaptive-lifecycle.md) |
| Coexistence with the camera workload (E4, 1080p30, 24 runs) | frame rate 100 % of alone whether the agent is managed, idle or unmanaged, with frames only captured or also analysed on the CPU. The model runs on the GPU and these workloads do not, so there was nothing to protect. Management cut GPU load from 96 % to 15 % and extra board power from +7.0 W to +1.1 W. A GPU-heavy primary workload is not tested | [e4-coexistence](docs/experiments/2026-12-09-e4-coexistence.md) |
| Recovery and approval | the sandboxes hold. Only root approves, every grant is single use and audited first, and the restart loop is capped | [m4-recovery](docs/experiments/2026-12-01-m4-recovery-on-device.md), [m4-approval](docs/experiments/2026-12-01-m4-approval.md) |
| 72 h soak with 96 injected faults (E5) | 0 unexpected restarts, 48/48 forged control requests refused, 96/96 faults recovered, 0 OOM kills. agentd's RSS grew with the app log (max 28.5 MiB); fixed and confirmed flat at 13.7 MiB in a 24 h rerun | [e5-soak](docs/experiments/2026-12-11-e5-soak.md), [e5b](docs/experiments/2026-12-14-e5b-agentd-rss-confirm.md) |
| Runtime cost against OpenCode (E1, same model, tools and events, 32 tasks) | per task 15× less memory (26 vs 382 MiB), 36× less CPU (0.17 vs 6.1 s), 1.9 s sooner to the model; 10× less memory idle. agentd's idle CPU is higher (2.4 % vs 0.2 % of a core: its monitors). OpenCode's own prompt and tools do not fit the 4,096-token context, so it ran reduced | [e1](docs/experiments/2026-12-17-e1-runtime-efficiency.md) |
| Faults outside the script (C2, 12 sealed faults × 2, blind rating) | 20/24 detected, 0/6 false events; mean rating 0–3: rule 1.00, model 1.08 (fixed and open); cause right 0/24 in every arm; the model's prompt overflowed the 4,096-token context in 8/24 tasks (fixed since). The model is not adopted for unexplained events | [c2](docs/experiments/2026-12-05-c2-out-of-script-anomalies.md) |

**A negative result.** The small model (Qwen2.5-1.5B) is worse than the rules on fault families the rules
were written for. Its value had to come from faults outside those families. C2 tested that with
12 sealed faults and blind rating of the reports, and it did not show it:
- the mean rating was 1.08 of 3 for the model against 1.00 for the rule;
- no arm named the cause of any fault;
- the model's prompt overflowed its 4,096-token context in 8 of 24 tasks (fixed since)
([c2](docs/experiments/2026-12-05-c2-out-of-script-anomalies.md)).
The product keeps the rule for category and side.

## Safety model (summary)

| Layer | Mechanism |
|---|---|
| Who may decide | agentd only; the model proposes tool calls and assessments, never actions |
| What may be called | a static typed tool registry, read-only. The arguments are validated against the catalog, and the model cannot name processes, paths or units outside it |
| What may be claimed | grounding checks: cited evidence ids must exist and support the claim. Otherwise the rule's answer stands |
| What may change the device | the recovery policy, deny by default (allow / approval / deny per unit), cooldowns, attempt caps, fresh re-checks |
| Who executes | `edgeagent-helper`. Its socket is reachable by agentd only, it checks the peer's credentials and a nonce, and it runs in a systemd sandbox |
| Record | an append-only audit log. With no audit record there is no action |
| Approvals | the control socket is root only, and grants are single use |

Threat model: [docs/security/threat-model.md](docs/security/threat-model.md). Decisions: [docs/adr](docs/adr/README.md).

## Known limitations

- **Kernel memory leak on L4T R36.4.4 (fixed here by a backport).** The stock Argus camera path leaks
  kernel memory, about 630 MB a day at 30 fps. NVIDIA's fix (linux-nv-oot `03dd3ecc`, in R36.5) is
  backported in `meta-edgeagentrt`
  ([write-up](docs/experiments/2026-12-10-host1x-fence-leak-fix.md)). An image without it needs a reboot
  before long runs.
- **The dev image is not hardened.** It includes tcpdump, tc and debug tools. In both images, root's
  first login sets its password ([yocto/README.md](yocto/README.md)); do it right after flashing.
- **Scope of the evaluation.** One board, one reference application, and small held-out sets (10–50
  cases per experiment). The numbers describe this setup, not agents in general.

## Repository layout

| Path | Content |
| --- | --- |
| `core/` | agentd: event queue, scheduler, task runners (`scheduler/`), investigation (`investigate/`), policy and grounding, recovery, model lifecycle, health, history (SQLite), log baseline, connection capture parsing, IPC |
| `actions/` | `edgeagent-helper`, the restricted action executor |
| `ai_worker/` | Python reasoning worker (stdlib only): planners, prompts, JSON-schema-constrained output |
| `tools/` | snapshot tool, packet-header capture (`edgeagent-capture`), `edgeagent-conntrace`, `edgeagent-logbase`, evaluation harnesses (`eval/`), E4 workload |
| `applications/simapp/` | the reference application: camera pipeline, TLS service, log4cplus logs |
| `configs/` | recovery policy, helper allow-list, application descriptions (`apps.d`) |
| `deploy/systemd/` | service units with their sandboxes |
| `yocto/` | `meta-edgeagentrt` layer and kas configuration for the headless image |
| `tests/` | unit, integration (real agentd + worker), Python worker tests |
| `benchmarks/` | experiment runners and collectors ([benchmarks/README.md](benchmarks/README.md)); raw results are not committed |
| `docs/` | ADRs, architecture, design notes, security, platform inventory, experiment write-ups |

## Host build (development)

Needs CMake ≥ 3.16, a C++17 compiler, SQLite 3 and Python 3. GStreamer, log4cplus, OpenSSL and libpcap are
optional: without them the reference application and the capture daemon are skipped.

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

The model file is not part of the image. Install a GGUF as `/var/lib/edgeagent-llm/models/model.gguf`
([model-lifecycle](docs/architecture/model-lifecycle.md)).

## License

Apache License 2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE). Model weights, llama.cpp
and NVIDIA components are not part of this repository and keep their own licenses. Built images
contain NVIDIA proprietary components and are not distributed.
