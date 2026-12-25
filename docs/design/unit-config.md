# Configuration evidence: `get_unit_config` (P1)

Date: 2026-12-25. **Status: approved by the owner and implemented (2026-12-25).**

**Owner decisions (2026-12-25):**

1. **Which files are read.** Only the application configuration files that `apps.d` names. If agentd
   has no permission to read one, the evidence says so. Permissions are never raised to get at it.
2. **Masking.** Values whose names look like a password, token or secret are masked, but the evidence
   still says whether they changed. For certificates and keys, only the path, the mode and the owner
   are shown. Their content is never read.
3. **What "last normal" means.** A snapshot taken by the operator's explicit `edgeagent-ctl baseline
   learn`. agentd never takes one on its own, so a broken configuration is never learned as normal.

4. **New unrelated units are listed too.** `.service`, `.timer`, `.socket` and `.path` units added
   since the snapshot are listed even if the application has no relation to them, with name, file,
   state and the masked `ExecStart`. This goes beyond decision 1: it reads unit files nobody
   declared. The cost is that a report may mention an unrelated new service.
5. **The 12 C2 faults may be injected again** on the board, once each, for the coverage number.

## Why

In C2, 10 of the 12 faults were in configuration files, systemd units or another service's setup
(`docs/experiments/2026-12-05-c2-out-of-script-anomalies.md`). The fixed workflow does not read the
application's configuration, and it does not relate systemd's own messages to the unit. An engineer
asks three questions first, and today's report answers none of them:

- What is this unit configured to do now?
- What changed since it last worked?
- What did systemd itself say about it?

**A correction to the TODO.** The TODO says evidence coverage starts at 2/12. That number was never
measured. It was derived as 12 − 10 from "10 of 12 faults were in configuration", which is a
statement about where the faults were, not about what the reports held. C2's own table (a string
search) says the decisive evidence was in the report for 3 faults (H01, H04, H06), partly for 5 (H03,
H05, H07, H08, H12) and absent for 4 (H02, H09, H10, H11). "Measuring it" below defines the metric
properly.

## One tool, not a file reader

`get_unit_config` answers the three questions in one call. There is no `read_file` tool: a 1.5B model
with a 4,096-token context should not browse files, and a path chosen by a model is a risk that a
fixed list avoids. The comparison is done by agentd, deterministically. The model only reads the
result.

```
get_unit_config {service_id, part}
  part: summary (default) | app_config | unit_files | systemd_messages
```

- `service_id` must be the unit of a configured application. Paths are never arguments. agentd adds the
  start of the investigated run (`since_boot_ms`); the model does not choose it.
- The fixed workflow always calls `summary`. The other parts exist for the open mode, to see a list
  that `summary` cut short.
- Like the other investigation tools, it is used only for `app_anomaly` and
  `peer_connection_anomaly`. The tool surface of F08–F11 does not change.

## Declaring the files (`apps.d`)

Three new optional keys. For simapp:

```ini
# Read and compared. A file that does not exist is fine: if it appears later, that is a change.
config = /etc/edgeagent-simapp/app.conf, /etc/edgeagent-simapp/log4cplus.properties
# Only path, type, mode, owner, symlink target and change time. The content is never opened.
private_files = /etc/edgeagent-simapp/tls, /etc/edgeagent-simapp/tls/server.crt, /etc/edgeagent-simapp/tls/server.key
# Extra key names to mask, on top of the built-in list.
config_mask = site_code
```

- Paths must be absolute. No wildcards and no directories in `config`. At most 8 files for each key.
- A path that appears in both `config` and `private_files` is an error, and the file is not loaded.
- `log4cplus.properties` does not exist on a normal device, but simapp uses it when it does. It is
  declared so that its appearance is seen.
- An undeclared file is not seen. That is the price of decision 1.

## What it collects

### 1. Application configuration

For each file in `config`: its state (`ok`, `absent`, `unreadable`, `too_large`, `not_regular`), the
symlink target if it is a link, its change time, and the settings that differ from the snapshot.

| Format | Treatment |
|---|---|
| `key = value`, `.properties`, INI with sections | parsed into settings |
| JSON | flattened into paths (`net.port`) with the existing parser |
| anything else (YAML, XML, TOML, binary) | **no values shown:** only "changed" and the changed line numbers |

The last row fails closed. Masking works on key names, and in a format we do not parse we cannot tell
which text belongs to a secret.

Notes that a person looking with `cat` would miss are findings of their own: a UTF-8 byte order mark,
CRLF line ends, a NUL byte, invalid UTF-8, a last line without a newline, a duplicate key, a line that
is not a setting.

If the file changed after the investigated run started, the evidence says so. The run then read
something other than what is on disk now. Without this, a file that was half written at the restart
and is whole again looks innocent.

### 2. Unit files

- **Which units:** the application's unit and the units it declares a relation to, including `After=`
  (the list `get_service_dependencies` already builds). A fault can sit in a drop-in of a daemon the
  application uses, not in its own unit.
- **Declared settings:** the assignments in the unit file and its drop-ins, compared with the
  snapshot, each with the file it came from. This covers every directive without a list of known
  ones. An empty assignment resets the earlier ones, as in systemd.
- **Effective settings:** a fixed set from `systemctl show`, because defaults matter as well: `Type`,
  `NotifyAccess`, `Restart`, `WatchdogUSec`, `TimeoutStartUSec`, `StartLimitBurst`,
  `StartLimitIntervalUSec`, `User`, `ProtectSystem`, `ReadWritePaths`, `PrivateTmp`, and `ExecStart`
  (the arguments only, not its pid and times).
  The report always holds this set for the application's unit, changed or not, because an unchanged
  sandbox can be half of the cause. The model's view leaves it out.
- **`NeedDaemonReload=yes`** is a finding: the files on disk are not what systemd is using.
- `EnvironmentFile=` is shown as a path. The file is read only if `config` names it.

- **New units** (decision 4): `.service`, `.timer`, `.socket` and `.path` files in `/etc/systemd/system`,
  `/run/systemd/system` and `/run/systemd/transient` that the snapshot does not have. Units shipped by
  the image (`/usr/lib/systemd/system`) are not scanned. At most 8, newest first.

### 3. systemd's messages about the unit

From the journal, with the fixed match `_PID=1 UNIT=<unit>`, since the start of the investigated run,
at most the newest 200. `_PID` is set by journald and an application cannot forge it, so these lines
are known to come from systemd. (`get_service_logs` covers one invocation only, so it can miss a refusal
to start again.)

Repeats are merged into one entry with a count and the first and last time:

| `kind` | systemd's text |
|---|---|
| `notify_refused` | "Got notification message from PID …, but reception only permitted for main PID …" |
| `start_limit` | "Start request repeated too quickly." |
| `watchdog_timeout`, `start_timeout` | "Watchdog timeout …", "start operation timed out …" |
| `control_process_failed` | "Control process exited, code=…" (`ExecStartPre` and similar) |
| `main_process_failed` | "Main process exited, code=…" |
| `dependency_failed` | "Dependency failed for …" |
| `restart_scheduled` | "Scheduled restart job, restart counter is at …" |
| `other` | any other message of priority warning or above, as it is |

`other` means that a message we did not foresee is shown, not dropped. C2's records have real samples
of `notify_refused`, `start_limit`, `control_process_failed`, `main_process_failed` and
`restart_scheduled`; those go into the unit tests. The rest are written from systemd 255's sources
and have to be confirmed on the board.

## Masking

- **Where:** in the parser, before a value is put into any JSON. So the report, the trace in the
  journal, the task history, the prompt and the snapshot all get the masked value.
- **What:** key names that contain, ignoring case and separators, `password`, `passwd`, `pwd`,
  `passphrase`, `secret`, `token`, `apikey`, `privatekey`, `credential` or `psk`, plus `config_mask`. The same
  applies to `Environment=` and to `--name=value` or `--name value` arguments in `ExecStart=`.
- **By value, whatever the key:** a PEM block, `scheme://user:password@host` (only the password part),
  and `Bearer …`.
- **How it looks:** `{"key": "mqtt_password", "masked": true, "changed": true}`. No length, no prefix.
- **When the visible parts are equal** (a changed password inside a URL, or a long value cut off), the
  change carries `"note": "changed in a part that is masked or cut off"`.
- **How "changed" is known:** the snapshot keeps an HMAC-SHA256 with a random key made at each learn,
  not the value and not a plain hash. The snapshot is `0640 root:edgeagent`. This does not protect a
  weak password from someone who can already read the snapshot as `edgeagent`; that user can read the
  configuration file too.
- **After an embedded name everything is hidden** (`--password x`, `API_TOKEN=x`, `user=a password=b`):
  where such a value ends is not known for certain. Something harmless after it may be hidden too.
- **Not covered: logs.** If the application prints a secret into its own log, the existing log tools
  quote that line, as they did before P1.
- **Limit:** a secret under an innocent name (`x = hunter2`) is not recognised. Declaring the file in
  `config` is the real decision to expose it, and `config_mask` is the fix. The apps.d documentation has to say so.

## The snapshot

`/var/lib/edgeagent/baselines/<unit>.config.json`, next to the log baseline. It holds the settings
after masking, the metadata of the private files, the unit files' assignments, the effective settings
and `learned_at`.

- `edgeagent-ctl baseline learn` writes it together with the log baseline.
- `edgeagent-ctl baseline learn-config --unit UNIT` writes only the snapshot, for an intended
  configuration change that does not need new log runs. `show-config` prints it.
- **It refuses** if the service is not active, if a declared file or one of the unit's files changed
  after the service last started, or if `NeedDaemonReload=yes`: that configuration has not been shown
  to work. `--force` overrides, as in `learn`. (The draft compared with the newest finished run. The
  running service is the simpler and stricter reference.) A refused snapshot does not undo the log
  baseline `learn` has just written.
- **Change times are ctime, not mtime.** A tool that restores a file with its old mtime (`cp -p`)
  still changes the ctime.
- **It reads as agentd's user, not as root.** The command runs as root, so it could read files agentd
  cannot, and their content would then reach reports through the snapshot. The files are read in a
  child process that has dropped to `edgeagent`. What agentd cannot read is `unreadable` in both.
- **No snapshot:** the tool still returns the current notes, drop-ins, private files' metadata and
  systemd's messages, with `"snapshot": "absent"`. It then never says that something changed or did
  not change.
- **After an intended change** the monitor raises one event, and every report shows the difference, until
  someone learns again. This is
  deliberate, and the evidence shows `learned_at` so a reader can judge it.

## What the evidence looks like

`summary`, from an invented fault:

```json
{
  "service_id": "edgeagent-simapp.service",
  "untrusted": true,
  "snapshot": {"status": "ok", "learned_at": "2026-12-21T15:59:00Z"},
  "checked": {"config": 2, "private_files": 3, "units": 3},
  "findings": [
    "app.conf: 2 settings differ from the snapshot (workers, stall_s)",
    "edgeagent-simapp.service: a drop-in added since the snapshot sets MemoryMax",
    "systemd refused to start the unit again: start limit reached"
  ],
  "app_config": [{
    "file": "/etc/edgeagent-simapp/app.conf", "status": "ok", "changed_after_run_start": false,
    "changes": [
      {"key": "workers", "was": "2", "now": "0"},
      {"key": "stall_s", "was": "15", "now": null}
    ]}],
  "private_files": [],
  "unit_files": [{
    "unit": "edgeagent-simapp.service", "relation": "self",
    "changes": [{"key": "Service.MemoryMax", "was": "256M", "now": "24M",
                 "file": "/etc/systemd/system/edgeagent-simapp.service.d/limits.conf"}]}],
  "systemd_messages": [
    {"kind": "start_limit", "count": 1, "last_boot_ms": 913220, "text": "Start request repeated too quickly."}]
}
```

- **"Nothing changed" is stated,** with what was checked: `"findings": ["no difference from the
  snapshot in 2 files and 3 units"]`. That is also evidence.
- **Two sizes.** The report keeps the full observation (at most 16 KiB). The model gets a compact view
  from `compactEvidence`: at most 6 application settings, 6 unit settings, 3 private files and 5
  messages, each value cut at 80 characters. Target: at most 450 tokens.
- **The budget holds.** The largest prompt in the C2 replay was 1,923 tokens of 4,096, and the answer
  takes up to 384. P2 also wants room for few-shot examples and the fact sheet, so the target is a
  limit, not a hope.
- **When something is cut**, the view says how much and how to narrow: `"cut": {"app_config": "6 of 21
  shown; part=app_config lists them"}`. In the fixed workflow, where the model cannot call tools, it
  says "the full list is in the report".

## Where it fits in agentd

- **Fixed workflow:** called right after `get_service_status`, for both investigation events.
  `kMaxTools` goes from 8 to 9. Otherwise the new call would push the last probe out of a full
  investigation.
- **Prompt:** one rule about `get_unit_config` is added to the assessment prompt, only when that
  evidence is present. Without it the prompt is what it was.
- **Report:** `rd_report` gets a `config` section (deterministic): the findings and the evidence id.
  systemd's messages also go into the timeline.
- **Grounding:** the observation can be cited like any other. It cannot be used to rule something out,
  because only a normal probe can.
- **The rule does not change in P1.** Categories, sides and the rule's assessment stay as they are.
  P1 adds evidence; how the report uses it is P2. This also keeps the replays of C1 and C2 identical,
  since they contain no such observation.
- **No polling of files.** The tool runs during an investigation, and since 2026-12-26 the application monitor
  makes the same comparison once per start of the unit and raises an event on a difference
  (`docs/design/anomaly-investigation.md`).
- **Reading safely:** open with `O_NONBLOCK`, accept only a regular file (`fstat`), at most 64 KiB, and
  honour the tool's deadline. A FIFO or a huge file cannot hang agentd.
- **Untrusted text.** Values and messages are data written by others. They are marked `untrusted`,
  control characters are removed, and grounding treats them like log lines.

## Measuring it

**Unit tests** (host): the parsers and notes, systemd's reset rule, the masking list, each message
kind, no snapshot, unreadable files, the size limits.

**Leak test:** put a known marker string into a masked key, an `Environment=` line and a private file.
Run learn and an investigation, then search the report, the journal, the history database, the
snapshot and the request to the worker. **It must appear in none of them.**

**Regression:** C1 and C2 replays give identical rule assessments; product 32/32 on the board.

**Cost on the board** (targets): the call takes at most 300 ms, and agentd stays under its 96 MiB limit.

**Checked on the board (2026-12-25, agentd `ca2b234c…`; raw data in
`docs/experiments/raw/2026-12-25-unit-config/`):**

| Check | Result |
|---|---|
| Leak test (`leak/p1-leak.sh`): 4 markers at learn, 4 others at the change | 0 markers in the report, the journal, the history database, the snapshot, `show-config` and the captured traffic to the model. All 4 changes were reported as changed |
| Learning a configuration that does not work | refused: the service was not active |
| Normal state | "no difference from the snapshot" |
| Cost | median 116 ms and at most 170 ms over 49 calls; agentd's highest RSS was 19.4 MiB |
| Product regression (F08–F11 of held-out v5) | 32/32 |

The leak test ran on the build before the one listed. The two differ only in the note for values that
look the same, a problem this test found.

**Evidence coverage on C2's 12 faults (a development number):**

- Before any code, list the key facts of each fault from its label's `key_evidence` in a checklist.
  The checklist stays outside the repository with the labels; its SHA-256 is committed.
- A fault is **covered** when all of its key facts are in the report's evidence, **partly** when some
  are, and **missing** when none is. The old C2 reports are scored with the same checklist first. That
  gives the real starting point, in place of 2/12.
- C2's recorded evidence has no configuration in it, so the new number needs the 12 faults to be
  injected again on the board, once each.

**Result:** 7/12 covered and 22/28 required facts, from 0/24 and 22/56
(`docs/experiments/2026-12-25-unit-config-coverage.md`, with a flaw in the setup and a blind spot in
detection that the run found).

What the design should reach, estimated from C2's public table and to be checked, not a result:

| Fault | Before (C2 table) | Expected | Through |
|---|---|---|---|
| H01 | yes | yes | the byte order mark is now named |
| H02, H03, H04 | no, partly, yes | yes | changed or missing settings |
| H05 | partly | yes | the private path is a link to a missing target; `control_process_failed` |
| H06 | yes | yes | `notify_refused` with the drop-in's `ExecStart` |
| H07 | partly | yes | the related unit's drop-in |
| H08, H09 | partly, no | yes | a unit added since the snapshot (decision 4) |
| H10 | no | no | the peer's behaviour is not configuration |
| H11 | no | yes | the logging file appeared |
| H12 | partly | yes | `start_limit`, the drop-in, and the file changed after the failed run began |

**This number flatters the design.** It was written after reading those 12 faults, and `config` names a
file that one of them uses. It shows that the plumbing works. Whether it helps on new faults is C3's
question, and C3's faults must come from someone who has not read this document.

## Not in P1

A general file reader, YAML/TOML/XML values, changing or restoring a configuration, agentd learning on
its own, new rule categories, and an image rebuild (agentd, the worker and the apps.d file are
installed by hand on the board, as for G and H).

## Order of work

1. The coverage checklist and its hash; score the old reports.
2. The parsers, masking and snapshot format, with unit tests.
3. `apps.d` keys, `learn` and `learn-config`, including the drop to `edgeagent`.
4. The tool, `compactEvidence`, the workflow and the report section; replays.
5. On the board: leak test, cost, product 32/32, then the 12 faults.
