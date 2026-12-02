// edgeagent-simapp: a stand-in for an embedded product, for evaluating the agent on init-sequence
// faults (F13) and stale peer connections (F14). Design: docs/design/sim-product-app.md.
//
//   edgeagent-simapp [--config PATH] [--trust-own-scenario] [--version]
//
// --trust-own-scenario (tests only) accepts a scenario file owned by the effective uid instead
// of root. The service unit never passes it.
//
// Threads: main (signals, sd_notify READY/WATCHDOG/STATUS/STOPPING, shutdown), init, video,
// net-accept, net-worker-N, health, fault.

#include "simapp/config.hpp"
#include "simapp/faults.hpp"
#include "simapp/health.hpp"
#include "simapp/init.hpp"
#include "simapp/log.hpp"
#include "simapp/net.hpp"
#include "simapp/scenario.hpp"
#include "simapp/status.hpp"
#include "simapp/video.hpp"

#include <gst/gst.h>
#include <log4cplus/initializer.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <future>
#include <sstream>
#include <thread>
#include <vector>

namespace {

using namespace simapp;

// sd_notify(3) without libsystemd: a datagram to $NOTIFY_SOCKET. No-op outside systemd.
class Notifier {
public:
    Notifier() {
        const char* s = std::getenv("NOTIFY_SOCKET");
        if (s && (s[0] == '/' || s[0] == '@') && std::strlen(s) < sizeof(sockaddr_un::sun_path)) {
            path_ = s;
            if (path_[0] == '@') path_[0] = '\0';
            fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        }
        const char* usec = std::getenv("WATCHDOG_USEC");
        const char* wpid = std::getenv("WATCHDOG_PID");
        if (usec && (!wpid || std::atol(wpid) == static_cast<long>(getpid()))) watchdogMs_ = std::atoll(usec) / 1000;
        unsetenv("NOTIFY_SOCKET");
        unsetenv("WATCHDOG_USEC");
        unsetenv("WATCHDOG_PID");
    }
    ~Notifier() {
        if (fd_ >= 0) close(fd_);
    }
    void send(const std::string& m) const {
        if (fd_ < 0) return;
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::memcpy(a.sun_path, path_.data(), path_.size());
        sendto(fd_, m.data(), m.size(), MSG_NOSIGNAL, reinterpret_cast<sockaddr*>(&a),
               static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path_.size()));
    }
    int64_t watchdogMs() const { return watchdogMs_; }

private:
    int fd_ = -1;
    std::string path_;
    int64_t watchdogMs_ = 0;
};

std::string readFirstLine(const char* path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    return s;
}

// A marker in the state directory while the app runs. Present at start = the last run ended
// without a shutdown (crash, kill, power loss), which a product would report.
void checkPreviousRun(const Config& config, const std::string& bootId) {
    const auto log = logs::get("simapp.main");
    const std::string marker = config.stateDir + "/running";
    std::ifstream in(marker);
    if (in) {
        std::string prevBoot;
        std::string prevStart;
        std::getline(in, prevBoot);
        std::getline(in, prevStart);
        const bool sameBoot = prevBoot == bootId;
        logs::warn(log, "W002",
                   std::string("previous run did not shut down cleanly (") +
                       (sameBoot ? "same boot, the process ended" : "previous boot " + prevBoot.substr(0, 8) + ", the system restarted") +
                       ")");
    }
    in.close();
    std::string cur;
    for (size_t i = 1; i <= config.stateDir.size(); ++i) {
        if (i == config.stateDir.size() || config.stateDir[i] == '/') {
            cur = config.stateDir.substr(0, i);
            mkdir(cur.c_str(), 0750);
        }
    }
    std::ofstream out(marker, std::ios::trunc);
    out << bootId << "\n" << time(nullptr) << "\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string configPath = "/etc/edgeagent-simapp/app.conf";
    bool trustOwn = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--config" && i + 1 < argc) {
            configPath = argv[++i];
        } else if (a == "--trust-own-scenario") {
            trustOwn = true;
        } else if (a == "--version") {
            std::puts("edgeagent-simapp 0.1.0");
            return 0;
        } else {
            std::fprintf(stderr, "usage: %s [--config PATH] [--trust-own-scenario] [--version]\n", argv[0]);
            return 2;
        }
    }

    // Signals are taken by main only (sigtimedwait); every other thread inherits the mask.
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGINT);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    Notifier notifier;  // before any thread: it edits the environment
    log4cplus::Initializer logInit;
    gst_init(nullptr, nullptr);
    logs::setupBootstrap();
    logs::nameThread("main");
    const auto mainLog = logs::get("simapp.main");
    const auto initLog = logs::get("simapp.init");
    const std::string bootId = readFirstLine("/proc/sys/kernel/random/boot_id");

    Status status;
    logs::info(initLog, "I010", "loading configuration " + configPath + " (step 1/9)");
    const ConfigResult cr = loadConfig(configPath);
    if (!cr.ok) {
        logs::error(initLog, "E015", "configuration error: " + cr.error);
        return 2;
    }
    const Config& config = cr.config;
    const std::string logWarning = logs::setup(config);
    logs::info(mainLog, "I000", "edgeagent-simapp " + config.version + " starting, pid " + std::to_string(getpid()) +
                                    ", boot " + bootId.substr(0, 8));
    if (!logWarning.empty()) logs::warn(mainLog, "W003", logWarning);
    checkPreviousRun(config, bootId);

    ScenarioResult sr = loadScenario(config.scenario, trustOwn ? geteuid() : 0);
    if (!sr.ok) {
        logs::warn(mainLog, "W004", "fault scenario " + config.scenario + " ignored: " + sr.error);
        sr.faults.clear();
    }
    Faults faults(sr.faults, status);
    if (!sr.faults.empty()) logs::groundTruth("scenario " + config.scenario + ": " + std::to_string(sr.faults.size()) + " fault(s)");
    faults.atStage("config");
    logs::info(initLog, "I019", "configuration loaded, version " + config.version + ", interface " + config.interface +
                                    ", video " + videoSourceName(config.videoSource) + " (step 1/9)");

    Video video(config, status, faults);
    NetServer net(config, status, faults);
    Health health(config, status, faults);

    Beat& initBeat = status.registerBeat("init");
    Beat& videoBeat = status.registerBeat("video");
    Beat& acceptBeat = status.registerBeat("net-accept");
    std::vector<Beat*> workerBeats;
    for (int i = 0; i < config.workers; ++i) workerBeats.push_back(&status.registerBeat("net-worker-" + std::to_string(i)));
    Beat& healthBeat = status.registerBeat("health");
    Beat& faultBeat = status.registerBeat("fault");

    std::vector<std::thread> threads;
    threads.emplace_back([&] { health.run(healthBeat); });
    if (faults.count()) threads.emplace_back([&] { faults.run(faultBeat); });
    auto startNet = [&] {
        threads.emplace_back([&] { net.runAccept(acceptBeat); });
        for (int i = 0; i < config.workers; ++i) {
            Beat* b = workerBeats[static_cast<size_t>(i)];
            threads.emplace_back([&net, b, i] { net.runWorker(*b, i); });
        }
    };

    InitRunner runner(config, status, faults, video, net, startNet);
    std::promise<InitResult> initPromise;
    auto initFuture = initPromise.get_future();
    std::thread initThread([&] { initPromise.set_value(runner.run(initBeat)); });

    notifier.send("STATUS=starting");
    int exitCode = 0;
    bool initDone = false;
    bool stopping = false;
    const int64_t watchdogEvery = notifier.watchdogMs() > 0 ? notifier.watchdogMs() / 3 : 0;
    int64_t nextWatchdog = monoMs();
    bool watchdogStarved = false;

    while (!stopping) {
        timespec ts{0, 250 * 1000 * 1000};
        const int sig = sigtimedwait(&sigs, nullptr, &ts);
        if (sig == SIGTERM || sig == SIGINT) {
            logs::info(mainLog, "S901", std::string("stopping on ") + (sig == SIGTERM ? "SIGTERM" : "SIGINT"));
            stopping = true;
            break;
        }
        if (!initDone && initFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            initDone = true;
            const InitResult r = initFuture.get();
            if (r.exitCode != 0) {
                logs::error(mainLog, "E900", "init failed, exiting with code " + std::to_string(r.exitCode));
                exitCode = r.exitCode;
                stopping = true;
                break;
            }
            if (r.videoStarted) threads.emplace_back([&] { video.run(videoBeat); });
            notifier.send("READY=1");
            notifier.send("STATUS=running");
        }
        if (watchdogEvery && monoMs() >= nextWatchdog) {
            // The health thread watches the others; main watches the health thread.
            const bool healthStalled = healthBeat.active.load() &&
                                       monoMs() - healthBeat.lastMs.load() > static_cast<int64_t>(config.stallS) * 1000;
            if (!status.stalled.load() && !healthStalled) {
                notifier.send("WATCHDOG=1");
                if (watchdogStarved) logs::info(mainLog, "H192", "watchdog fed again");
                watchdogStarved = false;
            } else if (!watchdogStarved) {
                logs::error(mainLog, "H193", std::string(healthStalled ? "the health thread" : "a thread") +
                                                 " is stalled; no longer feeding the systemd watchdog");
                watchdogStarved = true;
            }
            nextWatchdog = monoMs() + watchdogEvery;
        }
    }

    notifier.send("STOPPING=1");
    status.stop.store(true);
    net.wake();
    initThread.join();
    for (auto& t : threads) t.join();
    logs::info(mainLog, "S900",
               "shutdown complete: uptime_s=" + std::to_string((monoMs() - status.startMs) / 1000) +
                   " frames=" + std::to_string(status.frames.load()) + " requests=" + std::to_string(status.requests.load()) +
                   " exit=" + std::to_string(exitCode));
    unlink((config.stateDir + "/running").c_str());
    return exitCode;
}
