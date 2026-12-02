#pragma once

// In-app fault injection (scenario.hpp). Each injected fault writes one ground-truth line
// first. The product log only ever shows the consequences, as a real fault would.

#include "simapp/scenario.hpp"
#include "simapp/status.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace simapp {

class Faults {
public:
    Faults(std::vector<Fault> faults, Status& status);
    ~Faults();
    Faults(const Faults&) = delete;
    Faults& operator=(const Faults&) = delete;

    // Called by the init thread right after a stage's start line: may delay (slow) or end the
    // process without any shutdown (crash).
    void atStage(const std::string& stage);

    // Called by a thread on every loop: true once a hang fault for `thread` is due. The caller
    // then stops ticking its Beat (it still honours Status::stop so a clean stop stays possible).
    bool hangDue(const char* thread);

    // The fault thread: leak and mislead.
    void run(Beat& beat);

    size_t count() const { return faults_.size(); }

private:
    void leakStep(const Fault& f);
    void mislead(const Fault& f);

    std::vector<Fault> faults_;
    std::vector<std::unique_ptr<std::atomic<bool>>> fired_;
    Status& status_;
    std::vector<char*> leaked_;
    size_t leakedMib_ = 0;
};

}  // namespace simapp
