# E5b: 24 h confirmation of the agentd RSS fix on the board

Date: 2026-12-14. Board, image, kernel module and configuration as in E5
(`2026-12-11-e5-soak.md`), except for agentd.

**Status: done** (2026-12-15). This file and the runner changes were committed before the run
(07adcb6); only the results section below was added after it.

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

Run: 2026-12-14 19:28 to 2026-12-15 19:28 CST, one fresh boot (`838d603c…`), 23.99 h, 1434
samples. The schedule stopped the sampler at 24 h as planned. Raw data:
`raw/2026-12-14-e5b-agentd-rss-confirm/` (`analysis.json` from `analyse --late-from-h 13`; the build
host's name in `kernel.txt` is replaced by `<build-host>`).

| | Prediction | Measured | |
|---|---|---|---|
| R1 | agentd RSS slope 13–24 h ≤ 50 KiB/h | **−0.7 KiB/h** (14,052 → 14,076 KiB) | holds |
| R2 | agentd RSS ≤ 20 MiB | max 13.8 MiB (E5: 26.2 MiB at 24 h) | holds |
| R3 | 12/12 probes `assessed` by the model | 12/12. The exported journal has 11; the 12th task finished after the last export and is in the history and in the board's journal (`assessed`, model) | holds |
| R4 | 0 restarts, 0 OOM | 0 restarts of any unit; 0 OOM kills | holds |
| R5 | kmalloc-256 ≤ 500/h, SUnreclaim ≤ 1 MiB/h | +17.6/h, +72 KiB/h | holds |
| R6 | MemAvailable 1–24 h ≥ −2 MiB/h | **−2.38 MiB/h** | **fails** |

### agentd: the fix holds on the board

| Hour | 1 | 6 | 12 | 13 | 18 | 24 |
|---|---|---|---|---|---|---|
| E5 (old binary), MiB | 8.7 | 12.2 | 17.1 | — | 20.8 | 26.2 |
| E5b (aba68b2), MiB | 8.7 | 10.7 | 13.7 | 13.7 | 13.8 | 13.7 |

RSS grew until about 12 h (the first trim at 4,500 app lines) and was flat after it, as on the
host. FDs and threads flat. E5's P9 is closed on the board.

### R6: why it failed, and what the new data shows

**The window was wrong, in E5's P10 as well.** The first probe, at 1 h 15 min, loads the model for
the first time. The GGUF then stays in the page cache, and MemAvailable drops once by about 450 MB
(2858 → 2411 MiB; `Cached` +1,090 MiB), as ADR-04 records. That step falls inside the 1–24 h window,
and a least-squares slope over the window turns it into a steady decline. The same step is in E5's
smoke window. The bound itself is kept as failed; the numbers below are exploratory.

After the step, with the model not loaded (idle samples only):

| | 3–24 h | 13–24 h |
|---|---|---|
| MemAvailable | −1.06 MiB/h | −1.37 MiB/h |
| AnonPages | +0.42 | +0.17 |
| agentd RSS | +0.20 | 0.00 |
| systemd-journald RSS | +0.79 | +0.78 |
| nvargus-daemon RSS | −0.30 | −0.13 |
| nvmap total | 0.00 | 0.01 |
| SUnreclaim | +0.07 | +0.02 |

- **By the end points** MemAvailable moved from 2411 MiB (1.5 h) to 2395 MiB (24 h), −0.7 MiB/h,
  and was 2396 MiB at 13 h and 2397 MiB at 18 h: after 13 h it is flat within noise. The
  least-squares slopes are pulled by the swings around each model load.
- **systemd-journald** grew by 0.78 MiB/h, all of it file-backed (its `RssAnon` stayed at about
  1.6 MiB): the mapped journal file. It should fall back when journald rotates the file; not
  verified here. agentd and simapp each wrote about 9,800 journal lines in the 24 h.
- **nvargus-daemon did not grow** in this run (171 → 164 MiB). In E5 it grew from about 200 to
  239 MiB over the fault phase, with 12 simapp restarts. So its growth in E5 goes with new camera
  sessions, not with time. It is NVIDIA's daemon; this is noted for the app's owner, not fixed here.
- **E5, the same way:** idle MemAvailable −0.88 MiB/h from 3 h to 24 h (agentd +0.74 of it), −0.41
  from 13 h.

## Conclusion

- **E5's P9 is closed on the board:** with aba68b2, agentd levels off at about 13.7 MiB.
- **E5's P10 MemAvailable failure was mostly the first model load's page cache step,** inside the
  window. With it left out, the remaining decline is about 1 MiB/h in the first half and flat
  within noise after 13 h; agentd's old growth and journald's mapped file account for most of it.
- **For future soak predictions:** measure MemAvailable trends from after the first model load
  (or over idle samples after it), and keep the window choice in the pre-registration.
