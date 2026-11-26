#pragma once

// Lock-step execution of several guest cores by quanta, shared by the PVX-1
// machine (v0.2) and the x86-64 system layer (v0.5).
//
// runRound() calls work(core) once for every core and returns when all calls
// are finished; between two rounds the caller (the "coordinator") is alone and
// may change shared state (events, mappings, scheduling) without locking.
//   * Parallel mode: core 0 runs on the calling thread, cores 1..n-1 on
//     dedicated host threads synchronised by two spin-then-block barriers per
//     round (see SpinBarrier.h).
//   * Sequential mode: the cores run one after another on the calling thread
//     (deterministic interleaving, used for reproducible tests).

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "emulator/system/SpinBarrier.h"

namespace ps5v::emu {

class QuantumRunner {
public:
    using Work = std::function<void(unsigned core)>;
    // Called once on each worker thread at start-up (thread tuning); returns a report line.
    using WorkerSetup = std::function<std::string(unsigned core)>;

    QuantumRunner(unsigned cores, bool parallel, Work work, WorkerSetup setup = {});
    ~QuantumRunner();
    QuantumRunner(const QuantumRunner&) = delete;
    QuantumRunner& operator=(const QuantumRunner&) = delete;

    void runRound();

    [[nodiscard]] unsigned cores() const { return cores_; }
    [[nodiscard]] bool parallel() const { return !threads_.empty(); }
    // One line per worker thread (core 1..n-1) once they have started; empty in sequential mode.
    [[nodiscard]] std::vector<std::string> workerReports() const;

private:
    void workerMain(unsigned core, const WorkerSetup& setup);

    const unsigned cores_;
    Work work_;
    SpinBarrier start_;
    SpinBarrier end_;
    std::atomic<bool> quit_{false};
    std::vector<std::thread> threads_;
    mutable std::mutex reportMutex_;
    std::vector<std::string> reports_;
};

}  // namespace ps5v::emu
