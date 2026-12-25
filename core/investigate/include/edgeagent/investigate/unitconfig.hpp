#pragma once

// Configuration evidence (P1, docs/design/unit-config.md): what an application's unit is configured
// to do, what changed since the operator's snapshot, and what systemd said about it.
//
// Only files that apps.d names are read (`config`), plus unit files, whose paths come from systemd.
// `private_files` (certificates, keys) are never opened: only their metadata is reported. Values that look
// like secrets are masked while parsing, before they reach any JSON, so the report, the trace, the
// history, the prompt and the snapshot never hold them. Whether such a value changed is known from an
// HMAC with a key made for each snapshot.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "edgeagent/investigate/appconf.hpp"
#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/json.hpp"

namespace edgeagent::investigate {

// ---- Masking and parsing (pure) ----

// The key's name (any case, separators ignored) contains a word for a secret, or one of `extra`.
bool isSecretName(const std::string& name, const std::vector<std::string>& extra);

struct MaskedValue {
    std::string text;     // what may be shown; empty when `whole`
    bool whole = false;   // the entire value is hidden
    bool partly = false;  // a part of it is hidden ("***")
};
// `key` decides first; then the value itself: a PEM block, "Bearer ...", the password of
// scheme://user:password@host, and everything after an embedded secret name ("--password x",
// "API_TOKEN=x", "user=a password=b"), since where such a value ends is not known for certain.
MaskedValue maskValue(const std::string& key, const std::string& value, const std::vector<std::string>& extra);

struct Setting {
    std::string key;    // with its section or path: "net.port", "Service.ExecStart"
    std::string value;  // raw; never leaves this module unmasked
};
struct ParsedConfig {
    bool opaque = false;             // not a format we parse: no value is ever shown
    std::string format;              // keyvalue | json | opaque
    std::vector<Setting> settings;   // in file order
    std::vector<std::string> notes;  // what a reader using `cat` would miss; never any content
};
ParsedConfig parseConfig(const std::string& path, const std::string& text);
// A systemd unit file or drop-in: Section.Key assignments, continuation lines joined.
std::vector<Setting> parseUnitFile(const std::string& text);
// Whether systemd adds up the assignments of this directive (After=, ExecStartPre=); others: the last wins.
bool isListDirective(const std::string& key);

std::string hmacSha256Hex(const std::string& key, const std::string& data);

// ---- State, snapshot, evidence ----

struct UnitConfigEnv {
    std::string systemctl = "systemctl";
    std::string journalctl = "journalctl";
    // Where units an operator or a program adds live (not the image's /usr/lib/systemd/system).
    std::vector<std::string> unitDirs = {"/etc/systemd/system", "/run/systemd/system", "/run/systemd/transient"};
    const ipc::CancelToken* cancel = nullptr;
};

// The current configuration, masked: {config: [...], private_files: [...], units: [...],
// unit_files: [...]}. `hmacKey` is the snapshot's, or any random one without a snapshot.
Json captureConfigState(const AppConfig& app, const UnitConfigEnv& env, const std::string& hmacKey, int64_t deadlineMs,
                        std::string& error);

struct ConfigSnapshot {
    std::string status = "absent";  // ok | absent | unreadable
    std::string learnedAt;
    std::string hmacKey;
    Json state;
};
ConfigSnapshot loadConfigSnapshot(const std::string& path, const std::string& unit);
Json configSnapshotJson(const std::string& unit, const std::string& learnedAt, const std::string& hmacKey, Json state);
std::string randomHex(size_t bytes);

// systemd's own messages about `unit` since `sinceBootMs` (journal: _PID=1, which journald sets, so an
// application cannot forge them), merged by kind: [{kind, count, first_boot_ms, last_boot_ms, text}].
Json systemdMessages(const std::string& unit, const UnitConfigEnv& env, int64_t sinceBootMs, int64_t deadlineMs,
                     std::string& error);
// The same from `journalctl -o json` text (tests).
Json systemdMessagesFromJournal(const std::string& jsonLines, int64_t sinceBootMs);

// The data of get_unit_config, summary part: the state against the snapshot, and the findings.
// `runStartWallMs`: when the investigated run started (0: not known).
// `differences`: also gets the findings that say something differs from the snapshot now, without the
// units added elsewhere (they may have nothing to do with this one).
Json unitConfigEvidence(const std::string& unit, const ConfigSnapshot& snapshot, const Json& state, Json messages,
                        int64_t runStartWallMs, std::vector<std::string>* differences = nullptr);

// What differs from the snapshot, for the monitor: the findings, and a key that is the same as long as
// the difference is. Both empty: no difference.
struct ConfigDifference {
    std::vector<std::string> findings;
    std::string key;
};
ConfigDifference configDifference(const std::string& unit, const ConfigSnapshot& snapshot, const Json& state);

// Notices that a unit was started with a configuration that differs from the snapshot. A fault like that
// can leave the log normal, and then nothing else looks (2026-12-25: C2's H02 was not detected). One
// comparison per start of the unit, not a poll of the files; the same difference is raised once. Pure, no I/O.
class ConfigWatch {
public:
    // This start of the unit (ms since boot; <= 0: never started) was not compared yet.
    bool due(int64_t startMs) const { return startMs > 0 && startMs != checkedStart_; }
    // One comparison. Returns the event body when the same difference is seen twice in a row (files may
    // be being written during the first look) and was not reported before; null otherwise. `covered`:
    // this start already raised an event, whose report has the configuration too. No difference
    // re-arms it.
    Json feed(const std::string& unit, int64_t startMs, const std::string& learnedAt, const ConfigDifference& d, bool covered);
    // Nothing to compare with.
    void skip(int64_t startMs) { checkedStart_ = startMs; }
    // {"start_ms": N, "reported": KEY}. What was reported stays valid over a reboot, the start does not.
    Json state() const;
    void load(const Json& state, bool sameBoot);

private:
    int64_t checkedStart_ = 0;
    std::string seen_;
    std::string reported_;
};

// Everything together, as the tool runs it. `part`: summary | app_config | unit_files | systemd_messages.
Json getUnitConfig(const AppConfig& app, const UnitConfigEnv& env, const std::string& part, int64_t sinceBootMs,
                   int64_t deadlineMs, std::string& error);

// The model's view (compactEvidence): a few entries of each list, clipped, and how much was cut.
Json compactUnitConfig(const Json& data);

}  // namespace edgeagent::investigate
