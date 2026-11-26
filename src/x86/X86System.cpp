#include "x86/X86System.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

#include "emulator/system/QuantumRunner.h"

namespace ps5v::x86 {

namespace {

constexpr uint64_t kPage = emu::GuestMemory::kPageSize;
constexpr uint64_t pageUp(uint64_t v) { return (v + kPage - 1) & ~(kPage - 1); }
constexpr uint64_t alignUp(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
constexpr unsigned kMaxCores = 8;

// First-fit allocator of page-aligned regions, with an unmapped guard page
// after each region (an overflow faults instead of reaching the next one).
class AreaAllocator {
public:
    AreaAllocator(uint64_t begin, uint64_t end) : begin_(begin), end_(end) {}
    std::optional<uint64_t> allocate(uint64_t size) {
        uint64_t cursor = begin_;
        for (const auto& [base, length] : regions_) {
            if (cursor + size + kPage <= base) break;
            cursor = std::max(cursor, base + length + kPage);
        }
        if (cursor + size > end_) return std::nullopt;
        regions_[cursor] = size;
        return cursor;
    }
    std::optional<uint64_t> sizeOf(uint64_t base) const {
        const auto it = regions_.find(base);
        return it == regions_.end() ? std::nullopt : std::optional<uint64_t>(it->second);
    }
    // Region containing [address, address + size), if any.
    std::optional<std::pair<uint64_t, uint64_t>> containing(uint64_t address, uint64_t size) const {
        auto it = regions_.upper_bound(address);
        if (it == regions_.begin()) return std::nullopt;
        --it;
        if (address >= it->first && size <= it->second && address - it->first <= it->second - size) return *it;
        return std::nullopt;
    }
    void release(uint64_t base) { regions_.erase(base); }

private:
    uint64_t begin_, end_;
    std::map<uint64_t, uint64_t> regions_;
};

uint8_t toPerms(uint64_t prot) {
    uint8_t p = 0;
    if (prot & 1) p |= emu::perm::Read;
    if (prot & 2) p |= emu::perm::Write;
    if (prot & 4) p |= emu::perm::Execute;
    return p;
}

struct Thread {
    enum class St : uint8_t { Runnable, Running, Join, Futex, Exited };
    uint32_t id = 0;
    CpuState state;
    St st = St::Runnable;
    uint32_t joinTarget = 0;
    uint64_t futexAddress = 0;
    uint64_t waitSequence = 0;
    int64_t exitCode = 0;
    uint64_t instructions = 0;
    uint64_t stackRegion = 0;  // regions of the system area to release
    uint64_t tlsRegion = 0;
};

struct Pending {
    bool active = false;
    uint64_t number = 0, a0 = 0, a1 = 0, a2 = 0;
};

struct Core {
    std::unique_ptr<X86Interpreter> cpu;
    Thread* thread = nullptr;
    uint64_t budget = 0;
    StopInfo stop;
    uint64_t executed = 0;
    uint64_t total = 0;
    Pending pending;
};

struct TlsTemplate {
    bool present = false;
    uint64_t address = 0;  // guest address of the initialisation image
    uint64_t fileSize = 0;
    uint64_t memSize = 0;
    uint64_t align = 1;
};

class Process {
public:
    explicit Process(const SystemConfig& cfg) : cfg_(cfg) {}

    Result<SystemRunResult> run(const loader::ElfImage& image);

private:
    // --- setup -----------------------------------------------------------------
    std::string createThread(uint64_t entry, uint64_t a0, uint64_t a1, Thread*& out);
    std::string setupTls(Thread& t);
    void releaseThreadMemory(Thread& t);

    // --- per core (worker threads) --------------------------------------------
    void runCore(unsigned index);
    void onSyscall(unsigned index, X86Interpreter& cpu);
    void emit(X86Interpreter& cpu, std::string_view text);

    // --- coordinator --------------------------------------------------------------
    void schedule();
    void handlePending(Core& core);
    void makeRunnable(Thread& t) {
        t.st = Thread::St::Runnable;
        runQueue_.push_back(&t);
    }
    void endProcess(StopReason reason, uint32_t thread, int64_t code, std::string message);
    std::string blockedDescription() const;
    uint64_t mapRegion(uint64_t size, uint8_t perms, AreaAllocator& area, const std::string& name);
    void flushCodeCaches() {
        for (auto& c : cores_) c->cpu->flushCodeCache();
    }

    SystemConfig cfg_;
    emu::GuestMemory memory_;
    TlsTemplate tls_;
    AreaAllocator heap_{kHeapAreaBase, kHeapAreaEnd};
    AreaAllocator system_{kSystemAreaBase, kSystemAreaEnd};
    uint64_t mappedBytes_ = 0;
    uint64_t peakMappedBytes_ = 0;
    std::vector<std::unique_ptr<Core>> cores_;
    std::vector<std::unique_ptr<Thread>> threads_;  // index = id - 1
    std::deque<Thread*> runQueue_;
    uint64_t waitSequence_ = 0;
    uint32_t alive_ = 0;
    uint32_t peakThreads_ = 0;
    std::mutex outputMutex_;
    std::string output_;
    std::atomic<uint64_t> syscalls_{0};
    std::chrono::steady_clock::time_point t0_;
    bool ended_ = false;
    StopInfo stop_;
    uint32_t stopThread_ = 0;
    int stopCore_ = -1;
};

// ---------------------------------------------------------------------------
uint64_t Process::mapRegion(uint64_t size, uint8_t perms, AreaAllocator& area, const std::string& name) {
    const auto base = area.allocate(size);
    if (!base) return 0;
    memory_.mapRam(name, *base, size, perms);
    return *base;
}

std::string Process::setupTls(Thread& t) {
    if (!tls_.present) return {};
    // Variant II (x86-64): [TLS image][thread pointer]; fs:0 holds the thread pointer itself.
    const uint64_t a = std::max<uint64_t>(tls_.align, 64);
    const uint64_t offset = alignUp(tls_.memSize, std::max<uint64_t>(tls_.align, 1));
    const uint64_t size = pageUp(offset + a + 64);
    const uint64_t region = mapRegion(size, emu::perm::RW, system_, std::format("TLS thread {}", t.id));
    if (!region) return "plus de place pour le TLS";
    const uint64_t tp = alignUp(region + offset, a);
    std::vector<uint8_t> image(static_cast<std::size_t>(tls_.fileSize));
    if (!memory_.peek(tls_.address, image) || !memory_.poke(tp - offset, image)) return "modele TLS illisible";
    const uint8_t* self = reinterpret_cast<const uint8_t*>(&tp);
    memory_.poke(tp, std::span<const uint8_t>(self, 8));
    t.state.fsBase = tp;
    t.tlsRegion = region;
    return {};
}

std::string Process::createThread(uint64_t entry, uint64_t a0, uint64_t a1, Thread*& out) {
    if (threads_.size() >= cfg_.maxThreads) return "nombre maximal de threads atteint";
    auto t = std::make_unique<Thread>();
    t->id = static_cast<uint32_t>(threads_.size() + 1);
    const uint64_t stackSize = pageUp(cfg_.threadStackSize);
    const uint64_t stack = mapRegion(stackSize, emu::perm::RW, system_, std::format("pile thread {}", t->id));
    if (!stack) return "plus de place pour une pile de thread";
    t->stackRegion = stack;
    t->state.rip = entry;
    t->state.gpr[reg::RDI] = a0;
    t->state.gpr[reg::RSI] = a1;
    t->state.gpr[reg::RSP] = stack + stackSize - 8;  // [RSP] = 0: returning faults at 0
    if (std::string err = setupTls(*t); !err.empty()) return err;
    out = t.get();
    threads_.push_back(std::move(t));
    ++alive_;
    peakThreads_ = std::max(peakThreads_, alive_);
    makeRunnable(*out);
    return {};
}

void Process::releaseThreadMemory(Thread& t) {
    for (uint64_t* region : {&t.stackRegion, &t.tlsRegion}) {
        if (*region) {
            memory_.unmapRam(*region);
            system_.release(*region);
            *region = 0;
        }
    }
}

// ---------------------------------------------------------------------------
// Cores (worker host threads)
// ---------------------------------------------------------------------------
void Process::runCore(unsigned index) {
    Core& c = *cores_[index];
    c.stop = {};
    c.executed = 0;
    c.pending.active = false;
    if (!c.thread || c.budget == 0) return;
    const uint64_t before = c.cpu->instructionsExecuted();
    c.stop = c.cpu->run(c.budget);
    c.executed = c.cpu->instructionsExecuted() - before;
}

void Process::emit(X86Interpreter& cpu, std::string_view text) {
    std::lock_guard lock(outputMutex_);
    if (output_.size() + text.size() > kMaxOutput) {
        cpu.fail(std::format("sortie console limitee a {} octets", kMaxOutput));
    }
    output_.append(text);
    if (cfg_.onOutput) cfg_.onOutput(text);
}

void Process::onSyscall(unsigned index, X86Interpreter& cpu) {
    Core& c = *cores_[index];
    CpuState& st = cpu.state();
    syscalls_.fetch_add(1, std::memory_order_relaxed);
    const uint64_t n = st.gpr[reg::RAX], a0 = st.gpr[reg::RDI];
    switch (n) {
        // Immediate calls: only the calling thread or the (locked) console are involved.
        case sys::PutChar: {
            const char ch = static_cast<char>(a0 & 0xFF);
            emit(cpu, std::string_view(&ch, 1));
            st.gpr[reg::RAX] = 0;
            return;
        }
        case sys::Puts: {
            std::string text;
            for (uint64_t i = 0;; ++i) {
                if (i >= kMaxOutput) cpu.fail("puts : chaine sans terminateur nul (plus de 1 Mio)");
                uint8_t ch = 0;
                if (!cpu.memory().read(a0 + i, ch)) {
                    cpu.fail(std::format("puts : chaine illisible ({})", emu::describe(cpu.memory().lastFault())));
                }
                if (ch == 0) break;
                text.push_back(static_cast<char>(ch));
            }
            emit(cpu, text);
            st.gpr[reg::RAX] = 0;
            return;
        }
        case sys::Clock:
            st.gpr[reg::RAX] = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0_).count());
            return;
        case sys::SetFsBase:
            if (a0 >= emu::GuestMemory::kAddressSpaceSize) {
                st.gpr[reg::RAX] = static_cast<uint64_t>(sys::ErrInvalid);
                return;
            }
            st.fsBase = a0;
            st.gpr[reg::RAX] = 0;
            return;
        case sys::ThreadId: st.gpr[reg::RAX] = c.thread->id; return;
        case sys::CoreCount: st.gpr[reg::RAX] = cores_.size(); return;
        // Calls that change shared state: handled by the coordinator between two quanta.
        case sys::Exit: case sys::Map: case sys::Unmap: case sys::Protect: case sys::ThreadCreate:
        case sys::ThreadExit: case sys::ThreadJoin: case sys::FutexWait: case sys::FutexWake: case sys::Yield:
            c.pending = {true, n, a0, st.gpr[reg::RSI], st.gpr[reg::RDX]};
            cpu.requestPause();
            return;
        default:
            cpu.fail(std::format("appel systeme {} inconnu (ABI de test du projet : 0 a 15, voir docs/x86-system.md)", n));
    }
}

// ---------------------------------------------------------------------------
// Coordinator (between two quanta, every core stopped)
// ---------------------------------------------------------------------------
void Process::endProcess(StopReason reason, uint32_t thread, int64_t code, std::string message) {
    if (ended_) return;
    ended_ = true;
    stop_.reason = reason;
    stop_.exitCode = code;
    stop_.message = std::move(message);
    stopThread_ = thread;
}

void Process::handlePending(Core& core) {
    Thread& t = *core.thread;
    const Pending p = core.pending;
    core.pending.active = false;
    uint64_t& rax = t.state.gpr[reg::RAX];
    auto ret = [&rax](int64_t v) { rax = static_cast<uint64_t>(v); };
    switch (p.number) {
        case sys::Exit:
            endProcess(StopReason::Exited, t.id, static_cast<int64_t>(p.a0), {});
            return;
        case sys::ThreadExit: {
            t.st = Thread::St::Exited;
            t.exitCode = static_cast<int64_t>(p.a0);
            --alive_;
            releaseThreadMemory(t);
            for (auto& other : threads_) {
                if (other->st == Thread::St::Join && other->joinTarget == t.id) {
                    other->state.gpr[reg::RAX] = static_cast<uint64_t>(t.exitCode);
                    makeRunnable(*other);
                }
            }
            return;
        }
        case sys::ThreadCreate: {
            Thread* created = nullptr;
            const std::string err = createThread(p.a0, p.a1, p.a2, created);
            ret(err.empty() ? static_cast<int64_t>(created->id) : sys::ErrAgain);
            return;
        }
        case sys::ThreadJoin: {
            if (p.a0 == t.id) return ret(sys::ErrDeadlock);
            if (p.a0 == 0 || p.a0 > threads_.size()) return ret(sys::ErrNoThread);
            Thread& target = *threads_[static_cast<std::size_t>(p.a0 - 1)];
            if (target.st == Thread::St::Exited) return ret(target.exitCode);
            t.st = Thread::St::Join;
            t.joinTarget = target.id;
            return;
        }
        case sys::FutexWait: {
            uint32_t value = 0;
            if ((p.a0 & 3) != 0 || !memory_.read(p.a0, value)) return ret(sys::ErrFault);
            if (value != static_cast<uint32_t>(p.a1)) return ret(sys::ErrAgain);
            t.st = Thread::St::Futex;
            t.futexAddress = p.a0;
            t.waitSequence = ++waitSequence_;
            ret(0);
            return;
        }
        case sys::FutexWake: {
            std::vector<Thread*> waiters;
            for (auto& other : threads_) {
                if (other->st == Thread::St::Futex && other->futexAddress == p.a0) waiters.push_back(other.get());
            }
            std::sort(waiters.begin(), waiters.end(),
                      [](const Thread* x, const Thread* y) { return x->waitSequence < y->waitSequence; });
            uint64_t woken = 0;
            for (Thread* w : waiters) {
                if (woken >= p.a1) break;
                makeRunnable(*w);
                ++woken;
            }
            return ret(static_cast<int64_t>(woken));
        }
        case sys::Yield:
            ret(0);
            makeRunnable(t);  // back of the run queue
            return;
        case sys::Map: {
            const uint64_t size = pageUp(p.a0);
            if (p.a0 == 0 || (p.a1 & ~7ULL) != 0) return ret(sys::ErrInvalid);
            if (size > cfg_.maxMappedBytes || mappedBytes_ + size > cfg_.maxMappedBytes) return ret(sys::ErrNoMemory);
            const uint64_t base = mapRegion(size, toPerms(p.a1), heap_, std::format("map thread {}", t.id));
            if (!base) return ret(sys::ErrNoMemory);
            mappedBytes_ += size;
            peakMappedBytes_ = std::max(peakMappedBytes_, mappedBytes_);
            return ret(static_cast<int64_t>(base));
        }
        case sys::Unmap: {
            const auto size = heap_.sizeOf(p.a0);
            if (!size || pageUp(p.a1) != *size) return ret(sys::ErrInvalid);
            memory_.unmapRam(p.a0);
            heap_.release(p.a0);
            mappedBytes_ -= *size;
            flushCodeCaches();  // the region may have held code
            return ret(0);
        }
        case sys::Protect: {
            if ((p.a0 & (kPage - 1)) != 0 || p.a1 == 0 || (p.a2 & ~7ULL) != 0) return ret(sys::ErrInvalid);
            if (!heap_.containing(p.a0, pageUp(p.a1))) return ret(sys::ErrInvalid);
            memory_.setPermissions(p.a0, pageUp(p.a1), toPerms(p.a2));
            flushCodeCaches();
            return ret(0);
        }
        default: return ret(sys::ErrInvalid);
    }
}

void Process::schedule() {
    // Round-robin: a thread that used its whole quantum yields its core when
    // others are waiting; cores whose thread blocked or ended are freed.
    for (auto& c : cores_) {
        if (!c->thread) continue;
        if (c->thread->st != Thread::St::Running) {
            c->thread = nullptr;
        } else if (!runQueue_.empty()) {
            makeRunnable(*c->thread);
            c->thread = nullptr;
        }
    }
    for (auto& c : cores_) {
        if (c->thread) continue;
        while (!runQueue_.empty() && runQueue_.front()->st != Thread::St::Runnable) runQueue_.pop_front();
        if (runQueue_.empty()) break;
        c->thread = runQueue_.front();
        runQueue_.pop_front();
        c->thread->st = Thread::St::Running;
    }
}

std::string Process::blockedDescription() const {
    std::string s;
    for (const auto& t : threads_) {
        if (t->st == Thread::St::Join) s += std::format(" ; le thread {} attend la fin du thread {}", t->id, t->joinTarget);
        if (t->st == Thread::St::Futex) s += std::format(" ; le thread {} attend le futex 0x{:X}", t->id, t->futexAddress);
    }
    return s;
}

Result<SystemRunResult> Process::run(const loader::ElfImage& image) {
    using R = Result<SystemRunResult>;
    if (cfg_.cores == 0 || cfg_.cores > kMaxCores) return R::fail(std::format("nombre de coeurs invalide (1 a {})", kMaxCores));
    if (cfg_.quantum == 0) return R::fail("quantum nul");
    const uint64_t base = image.positionIndependent() ? cfg_.pieBase : 0;
    auto loaded = loader::mapIntoMemory(image, memory_, base);
    if (!loaded) return R::fail(loaded.error());
    for (const auto& seg : image.segments) {
        if (seg.type == loader::elf::PT_TLS && seg.memSize) {
            tls_ = {true, base + seg.vaddr, seg.fileSize, seg.memSize, seg.align ? seg.align : 1};
            if ((tls_.align & (tls_.align - 1)) != 0 || tls_.align > kPage) return R::fail("alignement TLS invalide");
        }
    }
    const uint64_t stackSize = pageUp(cfg_.mainStackSize);
    if (stackSize == 0 || stackSize > (1ULL << 30)) return R::fail("taille de pile invalide (1 Gio au plus)");
    try {
        memory_.mapRam("pile x86-64", kStackTop - stackSize, stackSize, emu::perm::RW);
    } catch (const std::exception& e) {
        return R::fail(std::format("pile impossible a placer : {}", e.what()));
    }

    // Main thread (id 1).
    auto main = std::make_unique<Thread>();
    main->id = 1;
    main->state.rip = loaded.value().entry;
    main->state.gpr[reg::RSP] = kStackTop - 8;
    if (std::string err = setupTls(*main); !err.empty()) return R::fail(err);
    Thread* mainThread = main.get();
    threads_.push_back(std::move(main));
    alive_ = peakThreads_ = 1;
    makeRunnable(*mainThread);

    for (unsigned i = 0; i < cfg_.cores; ++i) {
        auto c = std::make_unique<Core>();
        c->cpu = std::make_unique<X86Interpreter>(memory_);
        c->cpu->setTraceDepth(cfg_.traceDepth);
        c->cpu->setSyscallHandler([this, i](X86Interpreter& cpu) { onSyscall(i, cpu); });
        cores_.push_back(std::move(c));
    }
    emu::QuantumRunner runner(cfg_.cores, cfg_.parallel, [this](unsigned i) { runCore(i); }, cfg_.workerThreadSetup);

    SystemRunResult result;
    t0_ = std::chrono::steady_clock::now();
    uint64_t total = 0;
    while (!ended_) {
        schedule();
        std::vector<Core*> active;
        for (auto& c : cores_) {
            c->budget = 0;
            if (c->thread) active.push_back(c.get());
        }
        if (active.empty()) {
            if (alive_ == 0) {
                endProcess(StopReason::Exited, 1, threads_[0]->exitCode, {});
            } else {
                endProcess(StopReason::Fault, 0, 0, "interblocage : aucun thread ne peut progresser" + blockedDescription());
            }
            break;
        }
        const uint64_t remaining = cfg_.maxInstructions - total;
        if (remaining == 0) {
            endProcess(StopReason::InstructionLimit, active.front()->thread->id, 0, {});
            stop_.address = active.front()->thread->state.rip;
            break;
        }
        // Share the remaining budget so that the limit is never exceeded.
        for (std::size_t i = 0; i < active.size(); ++i) {
            const uint64_t share = remaining / active.size() + (i < remaining % active.size() ? 1 : 0);
            active[i]->budget = std::min(cfg_.quantum, share);
            active[i]->cpu->state() = active[i]->thread->state;
        }
        runner.runRound();
        ++result.rounds;

        // Collect (core order: deterministic in sequential mode).
        for (unsigned i = 0; i < cores_.size(); ++i) {
            Core& c = *cores_[i];
            if (!c.thread || c.budget == 0) continue;
            Thread& t = *c.thread;
            t.state = c.cpu->state();
            t.instructions += c.executed;
            c.total += c.executed;
            total += c.executed;
            if ((c.stop.reason == StopReason::Fault || c.stop.reason == StopReason::Unsupported) && !ended_) {
                const std::string who = threads_.size() > 1 ? std::format("thread {} : ", t.id) : std::string{};
                endProcess(c.stop.reason, t.id, 0, who + c.stop.message);
                stop_.address = c.stop.address;
                stopCore_ = static_cast<int>(i);
            }
        }
        for (unsigned i = 0; i < cores_.size() && !ended_; ++i) {
            Core& c = *cores_[i];
            if (c.thread && c.pending.active) {
                handlePending(c);
                if (ended_) {
                    stop_.address = c.thread->state.rip;
                    stopCore_ = static_cast<int>(i);
                }
            }
        }
    }

    result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count();
    result.stop = stop_;
    result.stopThread = stopThread_;
    {
        std::lock_guard lock(outputMutex_);
        result.output = output_;
    }
    result.instructions = total;
    result.syscalls = syscalls_.load();
    result.base = base;
    result.entry = loaded.value().entry;
    result.cores = cfg_.cores;
    result.parallel = runner.parallel();
    result.peakThreads = peakThreads_;
    result.peakMappedBytes = peakMappedBytes_;
    result.tls = tls_.present;
    result.workerReports = runner.workerReports();
    for (auto& c : cores_) {
        result.coreInstructions.push_back(c->total);
        result.blocks += c->cpu->cachedBlocks();
    }
    const Thread* last = stopThread_ ? threads_[stopThread_ - 1].get() : threads_[0].get();
    result.finalState = last->state;
    if (stopCore_ >= 0) result.trace = cores_[static_cast<std::size_t>(stopCore_)]->cpu->recentInstructions();
    for (const auto& t : threads_) {
        ThreadReport r;
        r.id = t->id;
        r.exitCode = t->exitCode;
        r.instructions = t->instructions;
        switch (t->st) {
            case Thread::St::Exited: r.state = "termine"; break;
            case Thread::St::Join: r.state = std::format("bloque (attend le thread {})", t->joinTarget); break;
            case Thread::St::Futex: r.state = std::format("bloque (futex 0x{:X})", t->futexAddress); break;
            default:
                if (t->id == stopThread_) {
                    r.state = stop_.reason == StopReason::Exited ? "a appele exit" : "a provoque l'arret";
                } else {
                    r.state = "en cours";
                }
                break;
        }
        result.threads.push_back(std::move(r));
    }
    return R::ok(std::move(result));
}

}  // namespace

Result<SystemRunResult> runSystem(const loader::ElfImage& image, const SystemConfig& config) {
    Process process(config);
    return process.run(image);
}

}  // namespace ps5v::x86
