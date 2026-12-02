#pragma once

// The init sequence: nine ordered stages, each logged with a start code (Ix0), warnings (Wx1..),
// errors (Ex5..) and a done code (Ix9) with its duration. A critical stage that fails ends the
// process with its exit code; a non-critical one marks the app degraded and continues.
//
//  step  stage    critical  exit
//   1    config   yes       2   (handled in main: the config is read before logging exists)
//   2    storage  no
//   3    device   no            (falls back to a test pattern with video_source=auto)
//   4    network  yes       3
//   5    time     no
//   6    tls      yes       4
//   7    listen   yes       5
//   8    peer     no
//   9    ready    -

#include "simapp/config.hpp"
#include "simapp/faults.hpp"
#include "simapp/net.hpp"
#include "simapp/status.hpp"
#include "simapp/video.hpp"

#include <functional>
#include <string>

namespace simapp {

struct InitResult {
    int exitCode = 0;  // 0 = ready (perhaps degraded)
    bool videoStarted = false;
};

class InitRunner {
public:
    InitRunner(const Config& config, Status& status, Faults& faults, Video& video, NetServer& net,
               std::function<void()> startNetThreads);
    InitResult run(Beat& beat);

    // Stage helpers, public for tests.
    static bool interfaceAddress(const std::string& iface, std::string& address, std::string& problem);
    static bool clockSynchronised();

private:
    bool storage();
    bool device(InitResult& result);
    bool network();
    bool time();
    int tls();
    bool listen();
    void peer();

    void begin(int step, const char* stage, const char* code, const std::string& message);
    void done(const char* code, const std::string& message);

    const Config& config_;
    Status& status_;
    Faults& faults_;
    Video& video_;
    NetServer& net_;
    std::function<void()> startNetThreads_;
    Beat* beat_ = nullptr;
    int64_t stageStartMs_ = 0;
    int step_ = 0;
    std::string address_;
};

}  // namespace simapp
