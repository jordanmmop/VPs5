#include "emulator/system/QuantumRunner.h"

#include <format>

namespace ps5v::emu {

QuantumRunner::QuantumRunner(unsigned cores, bool parallel, Work work, WorkerSetup setup)
    : cores_(cores == 0 ? 1 : cores), work_(std::move(work)), start_(cores_), end_(cores_) {
    if (parallel && cores_ > 1) {
        reports_.resize(cores_);
        for (unsigned core = 1; core < cores_; ++core) {
            threads_.emplace_back([this, core, setup] { workerMain(core, setup); });
        }
    }
}

QuantumRunner::~QuantumRunner() {
    if (threads_.empty()) return;
    quit_.store(true);
    start_.arriveAndWait();  // the workers observe quit_ and return
    for (auto& t : threads_) t.join();
}

void QuantumRunner::runRound() {
    if (threads_.empty()) {
        for (unsigned core = 0; core < cores_; ++core) work_(core);
        return;
    }
    start_.arriveAndWait();
    work_(0);
    end_.arriveAndWait();
}

std::vector<std::string> QuantumRunner::workerReports() const {
    std::lock_guard lock(reportMutex_);
    return reports_;
}

void QuantumRunner::workerMain(unsigned core, const WorkerSetup& setup) {
    std::string report = std::format("coeur {} : thread hote dedie", core);
    if (setup) report = setup(core);
    {
        std::lock_guard lock(reportMutex_);
        reports_[core] = std::move(report);
    }
    while (true) {
        start_.arriveAndWait();
        if (quit_.load()) return;
        work_(core);
        end_.arriveAndWait();
    }
}

}  // namespace ps5v::emu
