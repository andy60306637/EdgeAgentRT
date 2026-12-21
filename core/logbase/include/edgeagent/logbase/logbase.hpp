#pragma once

// Log baseline (F13): learn what an application's normal runs look like in its log, then report
// how one run deviates. Deterministic; the deviations are evidence for agentd and the report.
//
// Lines become templates: timestamps are stripped, IPv4 addresses become <ip>, hex ids <x>,
// numbers <n>; tokens shaped like log codes (I049) are kept. Numbers in key=value pairs are also
// kept as values, so their ranges can be learned (rss_kib, fps).
//
// A baseline, learned from known-good runs, holds:
//   spine       templates seen exactly once in every run, in the same order (the init sequence),
//               with the time between consecutive steps (min, median, max);
//   vocabulary  every template seen, with how many runs had it, its count range per run and its
//               highest count per minute of run;
//   values      per template and key, the numeric range; keys that only ever rise within a run
//               (uptime, frame or request counters, a growing resident size) get a rate range
//               per second instead, since their level depends on how long a run was;
//   periodic    lines repeated in every run, with their median interval; lines sharing a log code
//               (code=H100) form one family, so a heartbeat that names a state is still periodic.
//
// A check reports for one run: spine steps missing or stopped (not if the run is still young), out
// of order, or slow (only steps before the app settles into its periodic routine are timed);
// templates never seen; counts above the learned range (not for routine lines; the range grows with
// the run's length at the learned count per minute); values or rates out
// of range (only above it for the keys in CheckOptions::highOnly); periodic lines that stopped. It works on a finished run and on one still in progress (`nowMs`).

#include "edgeagent/json.hpp"

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace edgeagent::logbase {

struct Entry {
    int64_t tMs = 0;          // monotonic time of the line
    int pid = 0;              // process that wrote it (0 = unknown)
    bool supervisor = false;  // written by the service manager about the unit (PID 1)
    std::string message;
};

struct Run {
    int pid = 0;
    int64_t startMs = 0;
    std::vector<Entry> entries;
};

struct Normalized {
    std::string tmpl;
    std::vector<std::pair<std::string, double>> values;  // key=number pairs
};

Normalized normalize(const std::string& message);

// Journal export (`journalctl -o json`, one object per line) into runs, split at each new
// application PID. Lines from PID 1 (the service manager) join the current run; a trailing
// "Starting" line whose application has not written anything yet makes a run with pid 0 (not
// started: callers skip it). Lines that do
// not parse are skipped and counted in `skipped`.
std::vector<Run> runsFromJournal(const std::string& jsonLines, size_t* skipped = nullptr);

// The pieces of runsFromJournal, for a reader that keeps entries across reads (agentd's monitor):
// one journal JSON line to an entry (false without MESSAGE or __MONOTONIC_TIMESTAMP; `cursor` gets
// __CURSOR when present), and entries in journal order to runs.
bool entryFromJournalLine(const std::string& line, Entry& e, std::string* cursor = nullptr);
std::vector<Run> runsFromEntries(const std::vector<Entry>& entries);

// Plain text: each line starts with "YYYY-MM-DD HH:MM:SS[.mmm]"; a line containing `runStart`
// begins a new run.
std::vector<Run> runsFromText(const std::string& text, const std::string& runStart);

struct LearnOptions {
    size_t minRuns = 3;
};

struct LearnResult {
    bool ok = false;
    std::string error;
    Json baseline;
};

LearnResult learn(const std::vector<Run>& runs, const LearnOptions& options = {});

struct CheckOptions {
    double slowFactor = 1.5;   // a step is slow if it takes > max * factor + slack
    int64_t slackMs = 500;
    int64_t nowMs = 0;         // 0 = the run is finished; else the current monotonic time
    double valueMargin = 0.2;  // values may exceed the learned range by this fraction of it
    size_t maxNovel = 20;
    // Keys whose values (or, for rising keys, rates) are deviations only above the learned range
    // (apps.d high_only, 2026-12-21): an app's resident size drops when another process, such as
    // agentd's own model, takes the memory, which is not a fault of the app.
    std::set<std::string> highOnly;
};

Json check(const Json& baseline, const Run& run, const CheckOptions& options = {});

}  // namespace edgeagent::logbase
