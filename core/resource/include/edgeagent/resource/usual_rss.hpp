#pragma once

// Usual resident sizes (§12.1 H, owner's choice 2026-12-21): what each process normally holds, so
// that a memory suspect is a process holding more than usual rather than the largest one. A fixed
// "largest above 200 MiB" rule blamed the camera daemon after it grew from 152 to 212 MiB, and would
// always blame a product's main workload (VisionRT holds about 2.6 GB).
//
// Learned once, while the system is known to be normal, by `edgeagent-ctl baseline learn-memory`:
// the highest RSS of one process of each name (comm) over the learning window. get_process_stats
// then adds each listed process's usual size to its evidence. A name that is not in the file was not
// running when the sizes were learned and counts from zero. Learn again after the software changes.

#include "edgeagent/json.hpp"
#include "edgeagent/resource/snapshot.hpp"

#include <cstdint>
#include <map>
#include <string>

namespace edgeagent::resource {

inline constexpr const char* kUsualRssPath = "/var/lib/edgeagent/baselines/usual-rss.json";

struct UsualRss {
    bool ok = false;
    std::string error;
    std::string learnedAt;
    std::map<std::string, int64_t> kb;  // comm -> usual RSS (KiB)
};

// A missing file is not ok, with error "absent"; a malformed one is not ok with the reason.
UsualRss loadUsualRss(const std::string& path);

// Folds one sample's processes into `usual` (comm -> highest RSS of one process, KiB).
void addUsualRssSample(std::map<std::string, int64_t>& usual, const Sample& sample);

// The file's content: {format, learned_at, samples, usual_rss_kb: {comm: KiB}}.
Json usualRssJson(const std::map<std::string, int64_t>& usual, const std::string& learnedAt, int samples);

}  // namespace edgeagent::resource
