#pragma once

// Applications agentd investigates (C1): one file per application in /etc/edgeagentrt/apps.d/*.conf.
//
//   unit = edgeagent-simapp.service      (required)
//   baseline = /var/lib/edgeagent/baselines/edgeagent-simapp.service.json   (default: this path)
//   interface = sim0                     probe_network checks it
//   ports = 8443                         service ports (comma list): listening check, capture analysis
//   storage = /var/lib/edgeagent-simapp  paths probe_storage checks (comma list; "/" is always added)
//   camera_i2c = 7-0010                  optional sensor for probe_video
//   video = yes                          whether the application uses video (default: yes if camera_i2c)
//   poll_s = 5
//   high_only = rss_kib                  logged values (key=number) that are deviations only above
//                                        the learned range (comma list): an app's resident size
//                                        drops when another process takes the memory (2026-12-21)
//
// '#' starts a comment. Unknown keys are errors, so a typo is not silently ignored.

#include <string>
#include <vector>

namespace edgeagent::investigate {

struct AppConfig {
    std::string file;
    std::string unit;
    std::string baseline;
    std::string interface;
    std::vector<int> ports;
    std::vector<std::string> storage;
    std::string cameraI2c;
    bool video = false;
    int pollS = 5;
    std::vector<std::string> highOnly;
};

bool parseAppConfig(const std::string& text, AppConfig& out, std::string& error);
// Every *.conf in `dir`, sorted; files that fail to parse are skipped and reported in `errors`.
std::vector<AppConfig> loadAppConfigs(const std::string& dir, std::vector<std::string>& errors);

std::string defaultBaselinePath(const std::string& unit);

// Registers the app's own words with the area matcher (probes.hpp): a log line naming its
// interface (sim0 is down) is about the network, one naming a storage path is about storage.
// agentd calls it for each loaded app; so does the C1 replay, to assess as agentd does.
void markAppAreas(const AppConfig& c);

}  // namespace edgeagent::investigate
