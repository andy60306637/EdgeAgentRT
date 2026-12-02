#pragma once

// Fault scenario: which in-app faults to inject (design doc, "Fault injection").
//
// Faults that change real system state (interface down, volume full, expired certificate,
// camera absent, Argus stopped, clock unsynchronised, CPU contention) are made by the harness
// outside the app; the app only reacts to them. The faults below are the ones only the app
// itself can produce.
//
// One fault per line, a kind followed by key=value pairs:
//   crash stage=tls signal=abrt          (signal: abrt | segv | kill, or exit=CODE)
//   slow stage=network delay_ms=4000
//   leak after_s=30 rate_mib_s=2 max_mib=300
//   mislead after_s=20 area=network      (area: network | video | storage)
//   hang thread=video after_s=40         (thread: video | net | health)
//
// Release safety: with no scenario file the app injects nothing. A scenario file must be a
// regular file owned by root and not writable by group or others; anything else is refused
// (and logged), so a release image cannot be made to misbehave by an unprivileged user.

#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>

namespace simapp {

enum class FaultKind { Crash, Slow, Leak, Mislead, Hang };

struct Fault {
    FaultKind kind = FaultKind::Crash;
    std::string stage;   // crash, slow
    std::string signal;  // crash: abrt | segv | kill | exit
    int exitCode = 0;    // crash with signal=exit
    int delayMs = 0;     // slow
    int afterS = 0;      // leak, mislead, hang
    int rateMibS = 0;    // leak
    int maxMib = 0;      // leak
    std::string area;    // mislead
    std::string thread;  // hang
    std::string text;    // the line as written, for the ground-truth log
};

struct ScenarioResult {
    bool ok = false;
    std::string error;
    std::vector<Fault> faults;
};

ScenarioResult parseScenario(const std::string& text);

// Ownership rule above. trustedUid is 0 in production; tests pass their own uid.
bool scenarioFileTrusted(uid_t owner, mode_t mode, uid_t trustedUid, std::string& why);

// Reads and parses `path`. A missing file is ok with no faults.
ScenarioResult loadScenario(const std::string& path, uid_t trustedUid);

const char* faultKindName(FaultKind k);

}  // namespace simapp
