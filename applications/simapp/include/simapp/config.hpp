#pragma once

// edgeagent-simapp: a stand-in for an embedded product (docs/design/sim-product-app.md).
// Product configuration: a key=value file, as small products commonly use.

#include <cstdint>
#include <map>
#include <string>

namespace simapp {

enum class VideoSource { Auto, Camera, Test, None };

struct Config {
    std::string version = "1.4.2";          // product version, logged at start (baselines key on it)
    std::string stateDir = "/var/lib/edgeagent-simapp";
    std::string logFile = "/var/log/edgeagent-simapp/app.log";
    std::string logProperties = "/etc/edgeagent-simapp/log4cplus.properties";
    std::string faultLog = "/run/edgeagent-simapp/faults.log";  // ground truth, never in the product log
    std::string scenario = "/run/edgeagent-simapp/scenario.conf";

    // storage stage
    std::string dataDir = "/var/lib/edgeagent-simapp/data";
    int64_t minFreeMib = 64;

    // device stage
    VideoSource videoSource = VideoSource::Auto;
    int sensorId = 0;
    int width = 1920;
    int height = 1080;
    int fps = 30;
    int testWidth = 640;
    int testHeight = 360;
    int firstFrameTimeoutMs = 5000;

    // network stage
    std::string interface = "sim0";
    int networkWaitMs = 10000;

    // time stage
    int timeWaitMs = 5000;

    // tls and listen stages
    std::string certFile = "/etc/edgeagent-simapp/tls/server.crt";
    std::string keyFile = "/etc/edgeagent-simapp/tls/server.key";
    // "interface" = the address found on `interface`; "any" = all addresses; or an IPv4 address
    std::string listenAddress = "interface";
    int listenPort = 8443;
    int workers = 2;
    int connIdleS = 300;

    // peer stage
    int peerWaitMs = 15000;

    // steady state
    int heartbeatS = 10;
    int stallS = 15;  // a thread that has not ticked for this long is reported stalled
    uint32_t seed = 1;  // benign noise
    int slowFramePerMille = 2;  // chance per heartbeat of a benign "slow frame" warning (per mille)
};

struct ConfigResult {
    bool ok = false;
    std::string error;  // first problem found
    Config config;
};

// Parses key=value lines; '#' starts a comment; unknown keys are an error (a typo would
// otherwise silently change a baseline).
ConfigResult parseConfig(const std::string& text);
ConfigResult loadConfig(const std::string& path);

const char* videoSourceName(VideoSource v);

}  // namespace simapp
