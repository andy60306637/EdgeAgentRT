# E5b: 24 h confirmation of the agentd RSS fix on the board

Date: 2026-12-14. Board, image, kernel module and configuration as in E5
(`2026-12-11-e5-soak.md`), except for agentd.

**Status: pre-registered.** This file and the runner changes were committed before the run. The
results section will be added after the run, and nothing above it will change.

## Question

E5's P9 failed: agentd's RSS grew by 755 KiB/h in the smoke phase. The cause (the app monitor's
copies of the app log) and the fix (aba68b2) are in `2026-12-11-e5-agentd-rss-growth.md`; the fix
was only measured on the host. Does agentd's RSS level off on the board with the fix?

Second, E5's P10 failed on its MemAvailable part (−2.10 MiB/h in the smoke phase), and only about
0.74 MiB/h of it was agentd. Where does the rest go?

## Setup

- **agentd under test:** sha256 `1ba5b0902209bdf3…`, built by the Yocto recipe from 44e1463 (E5's
  binary `9aa44b53…` plus aba68b2). Installed by hand as `/usr/bin/agentd`; the old binary is kept
  as `/root/agentd.35fc478`.
- **Configuration:** unchanged from E5: the product unit with the task history (drop-in
  `e5-history.conf`), `--model-managed`; C2's drop-in stays parked.
- **Boot:** the board is rebooted after the binary is installed; the run starts on a fresh boot.
- **Schedule:** 24 h, no faults. The same probes as E5: an operator investigation of
  `edgeagent-simapp` every 2 h from 1 h 15 min, 12 in all.

```
e5_soak.py start    --out DIR --interval-s 60
e5_soak.py schedule --out DIR --smoke-h 24 --fault-h 0 --probe-every-min 120 --seed 1
... 24 h (the schedule stops the sampler at 24 h) ...
e5_soak.py stop     --out DIR
e5_soak.py analyse  DIR --late-from-h 13
```

**Runner changes since E5** (`e5_soak.py` sha256 `b5fcd8003b12169c…`, `soak_sampler.sh`
`c277ec1788190c8d…`):
- the sampler also records `nvargus-daemon` and `systemd-journald` (the two candidates from E5), the
  anonymous part of each unit's RSS (`RssAnon`), and the system's `AnonPages`, `Cached` and nvmap
  total (GPU allocations);
- the schedule waits for the planned end and stops the sampler (E5's `stop` ran 17 h late);
- `analyse --late-from-h H` also reports trends from hour H to the end.
- `analyse` on E5's data gives the same output as before.

**Why 13 h:** the app monitor trims a run when it passes 4,500 lines and keeps 3,000. simapp
writes a line every 10 s, so the first trim comes at about 12.5 h after simapp starts. Before
that, RSS is expected to grow with the log, as on the host (6.3 → 10.1 MB over the first 5,000
lines, then flat).

## Predictions (written before the run)

| | Prediction |
|---|---|
| R1 | agentd RSS slope from 13 h to 24 h ≤ 50 KiB/h (E5's P9 bound) |
| R2 | agentd RSS ≤ 20 MiB over the whole run (E5: 26.2 MiB at 24 h) |
| R3 | 12 of 12 probes finished `assessed` by the model |
| R4 | 0 restarts of agentd, helper and simapp; 0 OOM kills |
| R5 | kmalloc-256 ≤ 500 objects/h, SUnreclaim ≤ 1 MiB/h |
| R6 | MemAvailable slope from 1 h to 24 h ≥ −2 MiB/h (E5 without agentd's part: about −1.4) |

**Exploratory, no prediction:** the slopes of `nvargus-daemon` and `systemd-journald` RSS (and
`RssAnon`), `AnonPages`, `Cached` and nvmap, set against MemAvailable's, to say how much of the
decline each one explains.

**What follows:**
- **R1 and R2 hold:** E5's P9 is closed by aba68b2 on the board. The fix goes into the next image.
- **R1 fails:** look for another growing structure in agentd before the image rebuild.
- **R6 fails:** the exploratory slopes say where to look; agentd is no longer the cause if R1
  holds.

## Results

(after the run)
