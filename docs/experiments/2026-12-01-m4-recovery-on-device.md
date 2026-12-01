# M4-2: recovery on the device (agentd.service + edgeagent-helper.service)

Date: 2026-12-01. Board: Jetson Orin Nano 4GB, `edgeagentrt-image`.

**Code:** `fbd7fc7` (M4-1), built by the Yocto recipe. Installed by hand:
- `/usr/bin/agentd`, `/usr/sbin/edgeagent-helper`;
- `/etc/edgeagentrt/{recovery-policy.json, helper.json}`, from `configs/` with the permissions the recipe
  sets;
- both units in `/etc/systemd/system`.

**Run mode**
- agentd ran as the real `agentd.service`: user `edgeagent`, sandbox and flags from
  `deploy/systemd/agentd.service`.
- Rule-only, with no worker (P0 faults are rule-authoritative).
- Both units are left disabled after the run.

**Raw data:** `raw/2026-12-01-m4-e2e/`
- per-scenario reports;
- `results` lines;
- the helper journal;
- agentd's audit log.

**Harness:** `benchmarks/runner/m4_e2e.py`.

## Question

Does the whole chain work on the device, inside the production sandboxes, with no manual step?
The chain is: detect → diagnose → policy → audit → helper (its own checks) → `systemctl restart` →
verify.

## Helper boundary (manual checks before the run)

| Caller | Result |
|---|---|
| root (uid 0) | `denied`, `peer_not_allowed`: the socket is reachable, but the uid is not agentd's |
| nobody | `connect` fails with `EACCES`: `/run/edgeagent-helper` is root:edgeagent 0750 |
| edgeagent, valid request, unit failed | `done`: before `failed/failed`, after `active/running` |
| edgeagent, the same request again | `denied`, `replay` |

The sandboxed helper (empty capability set, `ProtectSystem=strict`, `AF_UNIX` only,
`SystemCallFilter=@system-service`) restarts units over systemd's private socket with no
further privilege. Its restart history was persisted to `/var/lib/edgeagent-helper/state.json`.

## Scenarios

Each scenario starts clean: agentd restarted, which clears its in-memory cooldowns, and the
helper's history removed. The demo units are runtime units running `/root/m3/demo-*`. `once`
means the fault happens on the first run only, so a restart fixes it.

| | Fault | Detection | Result |
|---|---|---|---|
| S1 | F03: worker crashes once (`exit 3`) | service monitor | **recovered**: restarted, active and stable for 5 s |
| S2 | F03: worker crashes on every start | service monitor | **one restart → `not_recovered`** (it left active after 2 s). The next failure was **`denied`, `cooldown`**: no restart loop, a single helper call |
| S3 | F01: worker burns all 6 cores once | CPU monitor | **recovered**. agentd's fresh check: `'demo-worker' … uses 596.0% of one CPU`. The helper's own cgroup check: `unit CPU 598.5% of one core`. Afterwards the top process is agentd at 1 % |
| S4 | F02: worker holds 700 MiB once | `memory_pressure` through the FIFO intake | **recovered**. agentd: `holds 706.8 MiB`. Helper cgroup: `unit memory 705 MiB`. Afterwards the largest non-agent RSS is 12 MiB |
| S5 | F08: backend dies once (`exit 7`) | service monitor | **recovered**: the backend was restarted before the worker reached its failure threshold, so no cascade |
| S6 | F08 cascade: the worker fails at its first refused connection | service monitor | **both recovered, root cause first**. The worker's event led to the backend (declared dependency), then a dependent restart of the worker. The backend's own event then found nothing to do (`not_needed`) |

**6/6 scenarios pass.** S5 and S6 ran separately after a harness fix (see below).

**Every restart**
- had an `action_requested` audit record before the helper call and an `action_finished` record
  after verification;
- matched one `helper_decision` in the journal;
- happened once per unit per incident.

**Verification time** (from the helper's reply to the verdict):
- 5.0 s for services: the stability window is 5 s;
- 6.0 s for process culprits: the window plus a 1 s process sample;
- 2.0 s to detect the relapse in S2.

**Helper cost:** 0.5 MiB resident and 97 ms CPU over the whole run.

## Findings

- **The production sandboxes hold.**
  - agentd under `ProtectSystem=strict` reaches the helper socket and writes its audit log in
    its `StateDirectory`.
  - The helper, with no capabilities, restarts units.
  - Nothing had to be widened.
- **The second line of defence does real work.** In S3 and S4 the helper measured the unit's CPU
  and memory itself from cgroup v2, and the values matched agentd's process sample.
- **Loop protection is observable.** In S2 the fault is not fixed by a restart:
  - agentd reported `not_recovered` and refused the next attempt (`cooldown`);
  - the helper saw one request.
- **Harness issue, not a product issue.** Restarting the helper for every scenario hit its
  `StartLimitBurst=5` per 300 s, which is the crash-loop guard working. The harness now clears
  the start-rate counter between scenarios (`systemctl reset-failed`).

## Not covered yet

- Recovery after a model diagnosis on the device: the units ran rule-only. Host tests cover the
  gate (`allow_model_diagnosis`).
- Operator approval: reported only.
- The image itself: the binaries were installed by hand. The recipe builds and packages them, but
  no new image was flashed.
- An end-to-end time-to-recovery figure, from fault to verified. Detection adds up to 2 s (the
  service monitor) or about 3 s (the CPU monitor's 3 samples) to the verification times above.
