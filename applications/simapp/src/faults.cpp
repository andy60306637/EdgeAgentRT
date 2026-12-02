#include "simapp/faults.hpp"

#include "simapp/log.hpp"

#include <unistd.h>

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace simapp {

namespace {

int64_t uptimeS(const Status& s) { return (monoMs() - s.startMs) / 1000; }

}  // namespace

Faults::Faults(std::vector<Fault> faults, Status& status) : faults_(std::move(faults)), status_(status) {
    for (size_t i = 0; i < faults_.size(); ++i) fired_.push_back(std::make_unique<std::atomic<bool>>(false));
}

Faults::~Faults() {
    for (char* p : leaked_) std::free(p);
}

void Faults::atStage(const std::string& stage) {
    for (size_t i = 0; i < faults_.size(); ++i) {
        const Fault& f = faults_[i];
        if (f.stage != stage || fired_[i]->exchange(true)) continue;
        if (f.kind == FaultKind::Slow) {
            logs::groundTruth("inject " + f.text);
            int64_t left = f.delayMs;
            while (left > 0 && !status_.stop.load()) {
                const int64_t step = left < 200 ? left : 200;
                std::this_thread::sleep_for(std::chrono::milliseconds(step));
                left -= step;
            }
        } else if (f.kind == FaultKind::Crash) {
            logs::groundTruth("inject " + f.text);
            if (f.signal == "abrt") std::abort();
            if (f.signal == "segv") std::raise(SIGSEGV);
            if (f.signal == "kill") std::raise(SIGKILL);
            _exit(f.exitCode);
        }
    }
}

bool Faults::hangDue(const char* thread) {
    for (size_t i = 0; i < faults_.size(); ++i) {
        const Fault& f = faults_[i];
        if (f.kind != FaultKind::Hang || f.thread != thread) continue;
        if (uptimeS(status_) < f.afterS) return false;
        if (!fired_[i]->exchange(true)) logs::groundTruth("inject " + f.text);
        return true;
    }
    return false;
}

void Faults::leakStep(const Fault& f) {
    if (leakedMib_ >= static_cast<size_t>(f.maxMib)) return;
    for (int i = 0; i < f.rateMibS && leakedMib_ < static_cast<size_t>(f.maxMib); ++i) {
        char* p = static_cast<char*>(std::malloc(1024 * 1024));
        if (!p) return;
        std::memset(p, 0x5a, 1024 * 1024);  // touch it, so it is resident
        leaked_.push_back(p);
        ++leakedMib_;
    }
}

void Faults::mislead(const Fault& f) {
    // A plausible error with nothing behind it (F10-style): the system is healthy.
    if (f.area == "network") {
        logs::error(logs::get("simapp.net"), "N145", "upstream connection lost (errno 113, No route to host)");
    } else if (f.area == "video") {
        logs::error(logs::get("simapp.video"), "V175", "sensor timeout: no frame for 2000 ms");
    } else {
        logs::error(logs::get("simapp.storage"), "D125", "write failed on data partition (errno 5, Input/output error)");
    }
}

void Faults::run(Beat& beat) {
    logs::nameThread("fault");
    beat.start();
    while (!status_.stop.load()) {
        beat.tick();
        const int64_t up = uptimeS(status_);
        for (size_t i = 0; i < faults_.size(); ++i) {
            const Fault& f = faults_[i];
            if (f.kind == FaultKind::Leak && up >= f.afterS) {
                if (!fired_[i]->exchange(true)) logs::groundTruth("inject " + f.text);
                leakStep(f);
            } else if (f.kind == FaultKind::Mislead && up >= f.afterS && !fired_[i]->exchange(true)) {
                logs::groundTruth("inject " + f.text);
                mislead(f);
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    beat.finish();
}

}  // namespace simapp
