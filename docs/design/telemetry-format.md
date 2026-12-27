# Telemetry format for the encoder (S0)

Date: 2026-12-26. **Status: draft for S1. Version 0; it freezes with the first S1 data set.** agentd records it with
`--telemetry-dir` (off by default); nothing uses the recordings yet. Background: `TODO/idea-telemetry-tokens.md`, `docs/experiments/2026-12-26-s0-literature.md`.

## What it has to do

Give an encoder a fixed-shape view of the whole system, without anyone choosing beforehand which evidence
matters. It must be cheap enough to record all the time, say "not known" and "zero" differently, and carry no
secret and no free text.

## Two layers

1. **Raw record**, one JSON line per step: counters as the kernel gives them, by name. This is what S1 stores.
2. **Tensor**, built from a window of raw records: rates, a fixed number of entities, a fixed order. This is what the
   encoder sees. Its shape can change without recording again.

Recorder: `core/telemetry` in agentd. Tensors: `tools/telemetry/windows.py`. (`tools/spike/telemetry_probe.py` was the
prototype of the numeric part.)

## The files

`telemetry-<clock ms>-<nn>.jsonl`, at most 8 MiB each and 500 MiB together (`--telemetry-max-mib`), the oldest removed first.
`k` is the kind of record:

| k | When | Content |
|---|---|---|
| h | first line | format, boot, clock, step, the names of the array positions |
| u | second line | every loaded service: state, start, `Requires`/`Wants`, `After` |
| s | every step | system counters; per service CPU, memory, faults, tasks, stall times |
| l | per step with log lines | per unit: lines, lines at warning or above, template ids with counts; starts, stops, failures |
| j | with the l records | the steps for which the journal was read |

- **The journal is read once a minute,** and each entry is counted in the step it was written in. One `journalctl` a
  minute costs next to nothing; one per step would cost 0.2 % of a core.
- **Service state changes come from systemd's own journal entries** (by message id), not from polling 98 units.
- **A template id is a hash** of the line with numbers, addresses and ids removed (the log baseline's rule). The text
  is not stored. "New" is decided offline, against any set of normal recordings.
- **Instance names are cut:** `sshd@<addresses>.service` becomes `sshd@.service`.

## Window

- **Step: 5 s. Window: 120 steps (10 min), ending at the event.** A leak or a slow drift needs minutes, and the
  agent already keeps 5 s polls.
- Counters become rates over the step, so a short burst is averaged but not lost.
- Longer history is a later choice: a second window at a coarser step from the same raw records.

## Parts

| Part | Shape | Content |
|---|---|---|
| system | 120 × 15 | CPU busy and iowait; available memory; time stalled on CPU, memory, IO (PSI); disk read, write, busy; network in, out, errors; TCP resets sent; highest temperature; processes |
| entity | 120 × 16 × 10 | per entity: CPU and its kernel share (cores); anonymous and file memory; major faults; tasks; time stalled on CPU, memory, IO; present or not |
| log | 120 × 16 × 4 | per entity: lines; lines at warning or above; lines whose template was not seen in normal operation; distinct templates |
| state | 120 × 16 × 4 | per entity: starts, stops, failures in the step; 1 while it is starting (a slow start has no other trace) |
| relation | 16 × 16 × 2 | `Requires`/`Wants` and `After` between the entities, once per window |

Every value has a mask bit: 1 = measured, 0 = not measured (no such file, the service did not exist, first step after a
restart). A hole is never written as 0.

**An entity is a systemd service**, not a process:

- A cgroup keeps its counters when processes come and go, and its name means the same thing tomorrow. Pids do not.
- The candidates agentd offers the model are services too.
- A process outside a service (a shell, a container) is only in the system part. That is a known loss.

**Which 16.** Slot 0 is the application of the event, slot 1 is agentd itself (the observer effect of plan item G must be visible
to the encoder). Then the units related to the application, then the largest by CPU and memory in the window. The slot number is
not an identity: the encoder gets a hash of the unit name as an extra embedding, and training shuffles slots 2–15,
so that it cannot learn "slot 5 is guilty".

**Log templates** are counted, not transported. Template texts stay in the text evidence, where a conclusion can cite
them. Whether counts are enough is a question for S2. If not, the next step is a small embedding per template.

## Scaling

Fixed, in the format, not learned per device: `log1p` for rates and sizes, fractions as they are, temperature / 100.
What is usual for this device goes in as a second channel: the difference to the unit's usual value
(`learn-memory` has it for memory today; S1 has to extend it to CPU). The reason is the finding in the literature survey that
a reference helps the model more than the raw number.

## What the board does not give

Read on the board on 2026-12-26 (L4T R36.4.4 image):

- **No IO per process** (`/proc/<pid>/io` does not exist, the kernel has no task accounting) **and none per service**
  (the io controller is not enabled for `system.slice`). What exists: IO per disk, and per service the time stalled on
  IO and the major faults. Enabling the controller is possible at run time but changes the product's
  configuration, so it is not done here.
- **No network traffic per service.** Per interface only.
- **GPU load** is not in this version. Its cost and meaning with the camera running have to be checked first.

## Tokens

The encoder turns a window into 32–64 vectors. The S0 spike measured 84 ms for 64 of them
(`docs/experiments/2026-12-24-s0-embd-spike.md`). How the vectors are divided over time and entities belongs to S2.

## Privacy and grounding

Numbers, unit names, no log text, no configuration, no addresses. Vectors cannot be cited: a conclusion still needs a
piece of text evidence.

## Tried on the board (2026-12-26)

`telemetry_probe.py` for 75 s at 5 s while the application ran normally (`docs/experiments/raw/2026-12-26-telemetry-format/`).
Numeric parts only (system, entity); the log and state parts are not in the probe.

| | |
|---|---|
| Services with a cgroup | 21, of which 16 are used |
| Holes | 0 of 225 (system), 6 of 2,400 (entity) |
| NaN, infinite or negative values | 0 |
| One sample | 24 ms, of which 22.5 ms CPU: 0.45 % of one core at 5 s (Python; at 1 s it was 1.9 %) |
| Size | 3.2 KB a sample as JSON: 53 MiB a day, about a twelfth of that with gzip |
| Memory of the probe | 11 MiB |

**The recorder in agentd** (agentd `dc0ef29a…`, 60 s each, one run, the application running normally):

| | Off | On |
|---|---|---|
| agentd's CPU with its child processes, share of one core | 1.12 % | 1.31 % |
| agentd's RSS | 6.0 MiB | 6.3 MiB |
| Size | – | about 40 MiB a day |

Product regression with this build: 32/32. 17 of 17 steps, no NaN, infinite or negative value. The holes are the first step, services that do not run, and the log
counts of the last steps, which are read with the next minute.

## Open for S1

- Whether 5 s is fine enough: compare with 1 s on the same faults before the data set is frozen.
- Labels come from the injection's own settings, never from agentd's verdict.
