#include "x86/NativeRunner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <format>
#include <mutex>
#include <thread>
#include <vector>

#include "emulator/diagnostics/HostMetrics.h"
#include "x86/X86Disassembler.h"
#include "x86/X86Program.h"
#include "x86/X86System.h"

#if defined(__x86_64__) || defined(_M_X64)
#define PS5V_NATIVE_X86 1
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csetjmp>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#endif

namespace ps5v::x86 {

namespace {

constexpr uint64_t kPage = emu::GuestMemory::kPageSize;
uint64_t pageDown(uint64_t v) { return v & ~(kPage - 1); }
uint64_t pageUp(uint64_t v) { return (v + kPage - 1) & ~(kPage - 1); }

// ---------------------------------------------------------------------------
// Host memory
// ---------------------------------------------------------------------------
enum class Prot { None, Read, ReadWrite, ReadExec };

#if defined(_WIN32)
DWORD toWin(Prot p) {
    switch (p) {
        case Prot::Read: return PAGE_READONLY;
        case Prot::ReadWrite: return PAGE_READWRITE;
        case Prot::ReadExec: return PAGE_EXECUTE_READ;
        default: return PAGE_NOACCESS;
    }
}
#else
int toPosix(Prot p) {
    switch (p) {
        case Prot::Read: return PROT_READ;
        case Prot::ReadWrite: return PROT_READ | PROT_WRITE;
        case Prot::ReadExec: return PROT_READ | PROT_EXEC;
        default: return PROT_NONE;
    }
}
#endif

// One host allocation at a chosen (or any) address.
class HostSpan {
public:
    HostSpan() = default;
    HostSpan(const HostSpan&) = delete;
    HostSpan& operator=(const HostSpan&) = delete;
    ~HostSpan() { release(); }

    // `address` 0 = anywhere. Returns false if the range is not available.
    bool allocate(uint64_t address, uint64_t size) {
        release();
#if defined(_WIN32)
        void* p = VirtualAlloc(reinterpret_cast<void*>(address), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) return false;
        if (address && reinterpret_cast<uint64_t>(p) != address) {
            VirtualFree(p, 0, MEM_RELEASE);
            return false;
        }
#else
        const int flags = MAP_PRIVATE | MAP_ANONYMOUS | (address ? MAP_FIXED_NOREPLACE : 0);
        void* p = mmap(reinterpret_cast<void*>(address), size, PROT_READ | PROT_WRITE, flags, -1, 0);
        if (p == MAP_FAILED) return false;
        if (address && reinterpret_cast<uint64_t>(p) != address) {  // old kernel: hint ignored
            munmap(p, size);
            return false;
        }
#endif
        base_ = reinterpret_cast<uint64_t>(p);
        size_ = size;
        return true;
    }
    bool protect(uint64_t address, uint64_t size, Prot p) {
#if defined(_WIN32)
        DWORD old = 0;
        return VirtualProtect(reinterpret_cast<void*>(address), size, toWin(p), &old) != 0;
#else
        return mprotect(reinterpret_cast<void*>(address), size, toPosix(p)) == 0;
#endif
    }
    void release() {
        if (!base_) return;
#if defined(_WIN32)
        VirtualFree(reinterpret_cast<void*>(base_), 0, MEM_RELEASE);
#else
        munmap(reinterpret_cast<void*>(base_), size_);
#endif
        base_ = 0;
        size_ = 0;
    }
    [[nodiscard]] uint64_t base() const { return base_; }

private:
    uint64_t base_ = 0;
    uint64_t size_ = 0;
};

#if defined(_WIN32)
constexpr uint64_t kAllocationGranularity = 64 * 1024;
#else
constexpr uint64_t kAllocationGranularity = kPage;
#endif

// ---------------------------------------------------------------------------
// Trap handling
// ---------------------------------------------------------------------------
enum class End : uint8_t { None, Exit, Fault, BadSyscall, NativeUnsupported, PutsFault, OutputFull, Timeout };

// Region obtained by the guest through map() (test ABI v2), host-allocated.
struct NativeRegion {
    uint64_t base = 0;
    uint64_t size = 0;
    uint64_t prot = 0;
};
constexpr uint64_t kNativeMapBudget = 1ULL << 30;

void* hostMapRegion(uint64_t size, uint64_t prot) {
#if defined(_WIN32)
    const DWORD p = (prot & 4) ? ((prot & 2) ? PAGE_EXECUTE_READWRITE : (prot & 1) ? PAGE_EXECUTE_READ : PAGE_EXECUTE)
                    : (prot & 2) ? PAGE_READWRITE
                    : (prot & 1) ? PAGE_READONLY
                                 : PAGE_NOACCESS;
    return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, p);
#else
    const int p = ((prot & 1) ? PROT_READ : 0) | ((prot & 2) ? PROT_WRITE : 0) | ((prot & 4) ? PROT_EXEC : 0);
    void* r = mmap(nullptr, size, p, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return r == MAP_FAILED ? nullptr : r;
#endif
}
void hostUnmapRegion(uint64_t base, uint64_t size) {
#if defined(_WIN32)
    (void)size;
    VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
#else
    munmap(reinterpret_cast<void*>(base), size);
#endif
}
bool hostProtectRegion(uint64_t base, uint64_t size, uint64_t prot) {
#if defined(_WIN32)
    const DWORD p = (prot & 4) ? ((prot & 2) ? PAGE_EXECUTE_READWRITE : (prot & 1) ? PAGE_EXECUTE_READ : PAGE_EXECUTE)
                    : (prot & 2) ? PAGE_READWRITE
                    : (prot & 1) ? PAGE_READONLY
                                 : PAGE_NOACCESS;
    DWORD old = 0;
    return VirtualProtect(reinterpret_cast<void*>(base), size, p, &old) != 0;
#else
    const int p = ((prot & 1) ? PROT_READ : 0) | ((prot & 2) ? PROT_WRITE : 0) | ((prot & 4) ? PROT_EXEC : 0);
    return mprotect(reinterpret_cast<void*>(base), size, p) == 0;
#endif
}

struct NativeContext {
    std::vector<uint64_t> patched;                             // sorted addresses of the replaced syscalls
    std::vector<std::pair<uint64_t, uint64_t>> readable;       // [begin, end) readable image ranges
    std::string output;                                        // capacity reserved: no allocation in the trap
    uint64_t timeoutStub = 0;
    uint64_t stackBase = 0;  // dedicated guest stack [stackBase, stackTop)
    uint64_t stackTop = 0;
    volatile int phase = 0;  // 0 before entry, 1 guest running, 2 finished
    End end = End::None;
    int64_t exitCode = 0;
    uint64_t faultRip = 0;
    uint64_t faultAddress = 0;
    uint64_t detail = 0;  // signal / exception code, or unknown syscall number
    uint64_t syscalls = 0;
    std::array<NativeRegion, 64> regions{};  // map() regions (fixed: no allocation in the trap)
    uint64_t mappedBytes = 0;
    std::chrono::steady_clock::time_point t0{}, t1{};
#if defined(_WIN32)
    CONTEXT host{};
#else
    sigjmp_buf env{};
#endif
};

thread_local NativeContext* tContext = nullptr;

bool isPatched(const NativeContext& c, uint64_t rip) { return std::binary_search(c.patched.begin(), c.patched.end(), rip); }

bool isReadable(const NativeContext& c, uint64_t a) {
    if (a >= c.stackBase && a < c.stackTop) return true;  // guest stack
    for (const auto& [b, e] : c.readable) {
        if (a >= b && a < e) return true;
    }
    for (const NativeRegion& r : c.regions) {
        if (r.size && (r.prot & 1) && a >= r.base && a < r.base + r.size) return true;
    }
    return false;
}

// Implements the test ABI. Returns true to resume the guest after the trap.
// Runs inside the trap handler: no allocation (output capacity is reserved).
bool serviceSyscall(NativeContext& c, uint64_t& rax, uint64_t rdi, uint64_t rsi, uint64_t rdx, uint64_t& rcx,
                    uint64_t& r11, uint64_t rflags, uint64_t& rip) {
    ++c.syscalls;
    uint64_t result = 0;
    auto error = [&result](int64_t e) { result = static_cast<uint64_t>(e); };
    const uint64_t page = emu::GuestMemory::kPageSize;
    switch (rax) {
        case testabi::Exit:
            c.end = End::Exit;
            c.exitCode = static_cast<int64_t>(rdi);
            return false;
        case testabi::PutChar:
            if (c.output.size() >= kMaxOutput) {
                c.end = End::OutputFull;
                return false;
            }
            c.output.push_back(static_cast<char>(rdi & 0xFF));
            break;
        case testabi::Puts:
            for (uint64_t a = rdi;; ++a) {
                if (!isReadable(c, a)) {
                    c.end = End::PutsFault;
                    c.faultAddress = a;
                    return false;
                }
                const char ch = *reinterpret_cast<const volatile char*>(a);
                if (ch == 0) break;
                if (c.output.size() >= kMaxOutput) {
                    c.end = End::OutputFull;
                    return false;
                }
                c.output.push_back(ch);
            }
            break;
        // Test ABI v2, single-threaded part: memory, clock.
        case sys::Map: {
            const uint64_t size = (rdi + page - 1) & ~(page - 1);
            if (rdi == 0 || (rsi & ~7ULL)) {
                error(sys::ErrInvalid);
                break;
            }
            NativeRegion* slot = nullptr;
            for (NativeRegion& r : c.regions) {
                if (!r.size) {
                    slot = &r;
                    break;
                }
            }
            void* p = (slot && size <= kNativeMapBudget && c.mappedBytes + size <= kNativeMapBudget)
                          ? hostMapRegion(size, rsi)
                          : nullptr;
            if (!p) {
                error(sys::ErrNoMemory);
                break;
            }
            *slot = {reinterpret_cast<uint64_t>(p), size, rsi};
            c.mappedBytes += size;
            result = reinterpret_cast<uint64_t>(p);
            break;
        }
        case sys::Unmap: {
            error(sys::ErrInvalid);
            for (NativeRegion& r : c.regions) {
                if (r.size && r.base == rdi && r.size == ((rsi + page - 1) & ~(page - 1))) {
                    hostUnmapRegion(r.base, r.size);
                    c.mappedBytes -= r.size;
                    r = {};
                    result = 0;
                    break;
                }
            }
            break;
        }
        case sys::Protect: {
            error(sys::ErrInvalid);
            const uint64_t size = (rsi + page - 1) & ~(page - 1);
            if ((rdi & (page - 1)) || rsi == 0 || (rdx & ~7ULL)) break;
            for (NativeRegion& r : c.regions) {
                if (r.size && rdi >= r.base && size <= r.size && rdi - r.base <= r.size - size) {
                    if (hostProtectRegion(rdi, size, rdx)) {
                        // puts() safety: the region is readable only if every page still is.
                        if (!(rdx & 1)) r.prot &= ~1ULL;
                        result = 0;
                    }
                    break;
                }
            }
            break;
        }
        case sys::Clock:
            result = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - c.t0).count());
            break;
        case sys::ThreadId: result = 1; break;
        case sys::CoreCount: result = 1; break;
        case sys::SetFsBase: case sys::ThreadCreate: case sys::ThreadExit: case sys::ThreadJoin:
        case sys::FutexWait: case sys::FutexWake: case sys::Yield:
            c.end = End::NativeUnsupported;
            c.detail = rax;
            return false;
        default:
            c.end = End::BadSyscall;
            c.detail = rax;
            return false;
    }
    rax = result;
    rcx = rip + 2;  // what `syscall` does
    r11 = rflags;
    rip += 2;
    return true;
}

#if defined(PS5V_NATIVE_X86)
#if defined(_WIN32)
LONG CALLBACK onException(PEXCEPTION_POINTERS ep) {
    NativeContext* c = tContext;
    if (!c || c->phase != 1) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* x = ep->ContextRecord;
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    const uint64_t rip = x->Rip;
    if (code == EXCEPTION_ILLEGAL_INSTRUCTION && isPatched(*c, rip)) {
        uint64_t rax = x->Rax, rcx = x->Rcx, r11 = x->R11, newRip = rip;
        if (serviceSyscall(*c, rax, x->Rdi, x->Rsi, x->Rdx, rcx, r11, x->EFlags, newRip)) {
            x->Rax = rax;
            x->Rcx = rcx;
            x->R11 = r11;
            x->Rip = newRip;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    } else if (code == EXCEPTION_ILLEGAL_INSTRUCTION && rip == c->timeoutStub) {
        c->end = End::Timeout;
    } else {
        c->end = End::Fault;
        c->detail = code;
        c->faultRip = rip;
        const EXCEPTION_RECORD* r = ep->ExceptionRecord;
        c->faultAddress = (code == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) ? r->ExceptionInformation[1] : 0;
    }
    c->phase = 2;
    *x = c->host;  // back to the host frame captured before entering the guest
    return EXCEPTION_CONTINUE_EXECUTION;
}
#else
constexpr int kTrapSignals[] = {SIGILL, SIGSEGV, SIGBUS, SIGFPE, SIGTRAP, SIGUSR2};
struct sigaction gPrevious[65];

void forwardSignal(int sig, siginfo_t* info, void* raw) {
    const struct sigaction& o = gPrevious[sig];
    if (o.sa_flags & SA_SIGINFO) {
        if (o.sa_sigaction) o.sa_sigaction(sig, info, raw);
        return;
    }
    if (o.sa_handler == SIG_IGN) return;
    if (o.sa_handler == SIG_DFL) {
        signal(sig, SIG_DFL);  // a fault re-executes and takes the default action
        if (sig == SIGUSR2) raise(sig);
        return;
    }
    o.sa_handler(sig);
}

void onSignal(int sig, siginfo_t* info, void* raw) {
    NativeContext* c = tContext;
    if (!c || c->phase != 1) {
        if (sig != SIGUSR2 || !c) forwardSignal(sig, info, raw);
        return;
    }
    auto* uc = static_cast<ucontext_t*>(raw);
    greg_t* g = uc->uc_mcontext.gregs;
    const uint64_t rip = static_cast<uint64_t>(g[REG_RIP]);
    if (sig == SIGILL && isPatched(*c, rip)) {
        uint64_t rax = static_cast<uint64_t>(g[REG_RAX]), rcx = static_cast<uint64_t>(g[REG_RCX]);
        uint64_t r11 = static_cast<uint64_t>(g[REG_R11]), newRip = rip;
        if (serviceSyscall(*c, rax, static_cast<uint64_t>(g[REG_RDI]), static_cast<uint64_t>(g[REG_RSI]),
                           static_cast<uint64_t>(g[REG_RDX]), rcx, r11, static_cast<uint64_t>(g[REG_EFL]), newRip)) {
            g[REG_RAX] = static_cast<greg_t>(rax);
            g[REG_RCX] = static_cast<greg_t>(rcx);
            g[REG_R11] = static_cast<greg_t>(r11);
            g[REG_RIP] = static_cast<greg_t>(newRip);
            return;
        }
    } else if (sig == SIGUSR2) {
        c->end = End::Timeout;
    } else {
        c->end = End::Fault;
        c->detail = static_cast<uint64_t>(sig);
        c->faultRip = rip;
        c->faultAddress = reinterpret_cast<uint64_t>(info->si_addr);
    }
    c->phase = 2;
    siglongjmp(c->env, 1);
}
#endif
#endif  // PS5V_NATIVE_X86

std::mutex gNativeMutex;  // one native run at a time (process-wide trap handlers)

// Entry stub: x86-64 code that switches to the dedicated guest stack,
// clears the registers and jumps to the entry point. Arguments: entry point,
// stack top (16-byte aligned). The `ud2` at kTimeoutStubOffset is where the
// watchdog redirects a guest that runs too long (Windows).
constexpr std::size_t kTimeoutStubOffset = 64;
std::vector<uint8_t> entryStub() {
    std::vector<uint8_t> code = {
#if defined(_WIN32)
        0x49, 0x89, 0xCB,  // mov r11, rcx (Windows x64: arguments in rcx, rdx)
        0x48, 0x89, 0xD4,  // mov rsp, rdx
#else
        0x49, 0x89, 0xFB,  // mov r11, rdi (System V: arguments in rdi, rsi)
        0x48, 0x89, 0xF4,  // mov rsp, rsi
#endif
        0x6A, 0x00,        // push 0 (fake return address: RSP = 8 mod 16, as after a call)
        0x31, 0xC0, 0x31, 0xDB, 0x31, 0xC9, 0x31, 0xD2, 0x31, 0xF6, 0x31, 0xFF, 0x31, 0xED,  // eax..ebp
        0x45, 0x31, 0xC0, 0x45, 0x31, 0xC9, 0x45, 0x31, 0xD2,                                // r8d..r10d
        0x45, 0x31, 0xE4, 0x45, 0x31, 0xED, 0x45, 0x31, 0xF6, 0x45, 0x31, 0xFF,              // r12d..r15d
        0xC5, 0xFC, 0x77,                                                                    // vzeroall
        0x41, 0xFF, 0xE3,                                                                    // jmp r11
    };
    code.resize(kTimeoutStubOffset, 0xCC);
    code.push_back(0x0F);  // ud2: timeout landing point
    code.push_back(0x0B);
    return code;
}

using EntryFn = void (*)(uint64_t entry, uint64_t stackTop);

#if defined(PS5V_NATIVE_X86)
void guestThread(NativeContext* c, EntryFn stub, uint64_t entry) {
    tContext = c;
#if defined(_WIN32)
    // Like a fiber: the thread's stack bounds describe the guest stack while it runs.
#if defined(__GNUC__)
    // NtCurrentTeb() of MinGW trips -Warray-bounds (gs-relative read seen as an access to address 0).
    NT_TIB* tib = nullptr;
    __asm__("movq %%gs:0x30, %0" : "=r"(tib));
#else
    NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
#endif
    PVOID const savedBase = tib->StackBase, savedLimit = tib->StackLimit;
    RtlCaptureContext(&c->host);
    if (c->phase == 0) {
        c->phase = 1;
        tib->StackBase = reinterpret_cast<PVOID>(c->stackTop);
        tib->StackLimit = reinterpret_cast<PVOID>(c->stackBase);
        c->t0 = std::chrono::steady_clock::now();
        stub(entry, c->stackTop);  // never returns: the exception handler restores c->host
    }
    tib->StackBase = savedBase;
    tib->StackLimit = savedLimit;
#else
    // The trap handler runs on an alternate signal stack: it never uses the
    // guest stack, and jumping back from it is accepted by the hardened
    // longjmp of glibc (_FORTIFY_SOURCE), which refuses a jump from another
    // stack otherwise.
    std::vector<uint8_t> altStack(256 * 1024);
    stack_t ss{}, oldSs{};
    ss.ss_sp = altStack.data();
    ss.ss_size = altStack.size();
    sigaltstack(&ss, &oldSs);
    if (sigsetjmp(c->env, 1) == 0) {
        c->phase = 1;
        c->t0 = std::chrono::steady_clock::now();
        stub(entry, c->stackTop);  // never returns: the signal handler jumps back here
    }
    sigaltstack(&oldSs, nullptr);
#endif
    c->t1 = std::chrono::steady_clock::now();
    tContext = nullptr;
}
#endif

std::string signalName(uint64_t code) {
#if defined(_WIN32)
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "violation d'acces";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "instruction illegale";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "division par zero";
        case EXCEPTION_INT_OVERFLOW: return "depassement de division";
        case EXCEPTION_BREAKPOINT: return "point d'arret";
        case EXCEPTION_PRIV_INSTRUCTION: return "instruction privilegiee";
        case EXCEPTION_DATATYPE_MISALIGNMENT: return "acces non aligne";
        case EXCEPTION_STACK_OVERFLOW: return "debordement de pile";
        default: return std::format("exception 0x{:08X}", code);
    }
#else
    switch (static_cast<int>(code)) {
        case SIGSEGV: return "SIGSEGV (acces memoire invalide)";
        case SIGBUS: return "SIGBUS (acces memoire invalide)";
        case SIGILL: return "SIGILL (instruction illegale)";
        case SIGFPE: return "SIGFPE (erreur de division)";
        case SIGTRAP: return "SIGTRAP (point d'arret)";
        default: return std::format("signal {}", code);
    }
#endif
}

}  // namespace

// ---------------------------------------------------------------------------
ExecutableBuffer::ExecutableBuffer(std::span<const uint8_t> code) {
    if (code.empty()) return;
    size_ = static_cast<std::size_t>(pageUp(code.size()));
#if defined(_WIN32)
    memory_ = VirtualAlloc(nullptr, size_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory_) return;
    std::memcpy(memory_, code.data(), code.size());
    DWORD old = 0;
    if (!VirtualProtect(memory_, size_, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(memory_, 0, MEM_RELEASE);
        memory_ = nullptr;
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), memory_, size_);
#else
    void* p = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return;
    std::memcpy(p, code.data(), code.size());
    if (mprotect(p, size_, PROT_READ | PROT_EXEC) != 0) {
        munmap(p, size_);
        return;
    }
    memory_ = p;
#endif
}

ExecutableBuffer::~ExecutableBuffer() {
    if (!memory_) return;
#if defined(_WIN32)
    VirtualFree(memory_, 0, MEM_RELEASE);
#else
    munmap(memory_, size_);
#endif
}

std::string nativeExecutionUnavailableReason() {
#if !defined(PS5V_NATIVE_X86)
    return "l'hote n'est pas un processeur x86-64";
#else
    const auto info = diag::queryHostSystemInfo();
    std::string missing;
    for (const char* f : {"SSE4.2", "POPCNT", "AVX", "AVX2", "FMA3", "BMI1", "BMI2"}) {
        if (std::find(info.cpuFeatures.begin(), info.cpuFeatures.end(), f) == info.cpuFeatures.end()) {
            missing += missing.empty() ? f : std::string(", ") + f;
        }
    }
    if (!missing.empty()) {
        return "extensions du processeur hote absentes (programmes compiles pour Zen 2) : " + missing;
    }
    return {};
#endif
}

Result<NativeRunResult> runNative(const loader::ElfImage& image, const NativeRunOptions& options) {
    using R = Result<NativeRunResult>;
#if !defined(PS5V_NATIVE_X86)
    (void)image;
    (void)options;
    return R::fail("execution native impossible : " + nativeExecutionUnavailableReason());
#else
    if (const std::string why = nativeExecutionUnavailableReason(); !why.empty()) {
        return R::fail("execution native impossible : " + why);
    }

    // 1. Every syscall site, from a disassembly that must cover all the code.
    std::vector<uint64_t> sites;  // relative to the load base
    std::size_t codeBytes = 0;
    for (const CodeRange& range : disassembleExecutable(image)) {
        for (const Instruction& ins : range.instructions) {
            if (!ins.valid) {
                return R::fail(std::format("execution native refusee : octet non decodable a 0x{:X} dans {} "
                                           "(le remplacement des syscall ne serait pas sur)",
                                           ins.address, range.name));
            }
            if (ins.mnemonic == "syscall") sites.push_back(ins.address);
            codeBytes += ins.length;
        }
    }
    if (codeBytes == 0) return R::fail("execution native refusee : aucune section de code");
    // Executable bytes outside the disassembled code sections must be padding,
    // otherwise a syscall hidden there would run unpatched.
    std::vector<std::pair<uint64_t, uint64_t>> code;
    for (const auto& sec : image.sections) {
        if ((sec.flags & 0x4) && sec.size) code.emplace_back(sec.addr, sec.addr + sec.size);
    }
    if (!code.empty()) {
        for (const auto& seg : image.segments) {
            if (seg.type != loader::elf::PT_LOAD || !(seg.flags & loader::elf::PF_X)) continue;
            const auto bytes = image.contentsAt(seg.vaddr, seg.fileSize);
            for (std::size_t i = 0; i < bytes.size(); ++i) {
                const uint64_t v = seg.vaddr + i;
                const bool covered = std::any_of(code.begin(), code.end(),
                                                 [v](const auto& r) { return v >= r.first && v < r.second; });
                if (!covered && bytes[i] != 0x00 && bytes[i] != 0xCC) {
                    return R::fail(std::format("execution native refusee : octets executables hors des sections de "
                                               "code a 0x{:X}",
                                               v));
                }
            }
        }
    }

    // 2. Host addresses: the guest addresses (or, for a PIE, any free range).
    uint64_t lowest = UINT64_MAX, highest = 0;
    for (const auto& seg : image.segments) {
        if (seg.type != loader::elf::PT_LOAD || seg.memSize == 0) continue;
        lowest = std::min(lowest, pageDown(seg.vaddr));
        highest = std::max(highest, pageUp(seg.vaddr + seg.memSize));
    }
    const uint64_t spanStart = lowest & ~(kAllocationGranularity - 1);
    const uint64_t span = highest - spanStart;
    HostSpan host;
    uint64_t base = 0;
    if (image.positionIndependent()) {
        base = options.pieBase;
        if (!host.allocate(base + spanStart, span)) {
            if (!host.allocate(0, span + kAllocationGranularity)) return R::fail("execution native : memoire insuffisante");
            const uint64_t any = (host.base() + kAllocationGranularity - 1) & ~(kAllocationGranularity - 1);
            host.release();
            base = any - spanStart;
            if (!host.allocate(base + spanStart, span)) return R::fail("execution native : aucune adresse libre");
        }
    } else if (!host.allocate(spanStart, span)) {
        return R::fail(std::format("execution native : la plage 0x{:X}-0x{:X} demandee par ce programme a adresses "
                                   "fixes est deja utilisee dans le processus hote",
                                   spanStart, highest));
    }

    // 3. Image built by the loader (segments, BSS, relocations, RELRO), copied page by page.
    emu::GuestMemory guest;
    auto loaded = loader::mapIntoMemory(image, guest, base);
    if (!loaded) return R::fail(loaded.error());
    for (const auto& m : loaded.value().mappings) {
        for (uint64_t a = m.address; a < m.address + m.size; a += kPage) {
            guest.peek(a, std::span<uint8_t>(reinterpret_cast<uint8_t*>(a), kPage));
        }
    }
    NativeContext ctx;
    for (uint64_t rel : sites) {
        auto* p = reinterpret_cast<uint8_t*>(base + rel);
        if (p[0] != 0x0F || p[1] != 0x05) return R::fail("execution native : site de syscall incoherent");
        p[1] = 0x0B;  // syscall -> ud2
        ctx.patched.push_back(base + rel);
    }
    std::sort(ctx.patched.begin(), ctx.patched.end());
    if (!host.protect(base + spanStart, span, Prot::None)) return R::fail("execution native : protection impossible");
    for (const auto& m : loaded.value().mappings) {
        const Prot p = (m.permissions & emu::perm::Execute) ? Prot::ReadExec
                       : (m.permissions & emu::perm::Write) ? Prot::ReadWrite
                       : (m.permissions & emu::perm::Read)  ? Prot::Read
                                                            : Prot::None;
        if (!host.protect(m.address, m.size, p)) return R::fail("execution native : protection impossible");
        if (m.permissions & emu::perm::Read) ctx.readable.emplace_back(m.address, m.address + m.size);
    }
#if defined(_WIN32)
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(base + spanStart), span);
#endif

    // Dedicated, fully committed guest stack (same size as the interpreter's).
    HostSpan stack;
    if (!stack.allocate(0, kDefaultStackSize)) return R::fail("execution native : pile impossible a allouer");
    ctx.stackBase = stack.base();
    ctx.stackTop = stack.base() + kDefaultStackSize;

    const std::vector<uint8_t> stubCode = entryStub();
    ExecutableBuffer stub(stubCode);
    if (!stub.valid()) return R::fail("execution native : memoire executable indisponible");
    ctx.timeoutStub = reinterpret_cast<uint64_t>(stub.data()) + kTimeoutStubOffset;
    ctx.output.reserve(kMaxOutput + 1);
    const auto entryFn = reinterpret_cast<EntryFn>(stub.data());
    const uint64_t entry = loaded.value().entry;

    // 4. Run on a dedicated thread, with the trap handlers installed.
    std::lock_guard lock(gNativeMutex);
    std::mutex doneMutex;
    std::condition_variable doneCv;
    bool done = false;
    bool timedOut = false;
#if defined(_WIN32)
    PVOID veh = AddVectoredExceptionHandler(1, &onException);
    if (!veh) return R::fail("execution native : gestionnaire d'exceptions impossible a installer");
    struct ThreadArgs {
        NativeContext* c;
        EntryFn fn;
        uint64_t entry;
        std::mutex* m;
        std::condition_variable* cv;
        bool* done;
    } args{&ctx, entryFn, entry, &doneMutex, &doneCv, &done};
    HANDLE thread = CreateThread(
        nullptr, 8u << 20,
        [](LPVOID p) -> DWORD {
            auto* a = static_cast<ThreadArgs*>(p);
            guestThread(a->c, a->fn, a->entry);
            std::lock_guard l(*a->m);
            *a->done = true;
            a->cv->notify_all();
            return 0;
        },
        &args, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread) {
        RemoveVectoredExceptionHandler(veh);
        return R::fail("execution native : thread impossible a creer");
    }
    {
        std::unique_lock l(doneMutex);
        if (!doneCv.wait_for(l, std::chrono::duration<double>(options.timeoutSeconds), [&] { return done; })) {
            timedOut = true;
            SuspendThread(thread);
            CONTEXT tc{};
            tc.ContextFlags = CONTEXT_CONTROL;
            if (ctx.phase == 1 && GetThreadContext(thread, &tc)) {
                tc.Rip = ctx.timeoutStub;
                SetThreadContext(thread, &tc);
            }
            ResumeThread(thread);
            doneCv.wait(l, [&] { return done; });
        }
    }
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    RemoveVectoredExceptionHandler(veh);
#else
    struct sigaction sa {};
    sa.sa_sigaction = &onSignal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : kTrapSignals) sigaction(sig, &sa, &gPrevious[sig]);
    std::thread runner([&] {
        guestThread(&ctx, entryFn, entry);
        std::lock_guard l(doneMutex);
        done = true;
        doneCv.notify_all();
    });
    {
        std::unique_lock l(doneMutex);
        while (!doneCv.wait_for(l, std::chrono::duration<double>(timedOut ? 0.1 : options.timeoutSeconds),
                                [&] { return done; })) {
            timedOut = true;
            pthread_kill(runner.native_handle(), SIGUSR2);  // the handler ends the guest
        }
    }
    runner.join();
    for (int sig : kTrapSignals) sigaction(sig, &gPrevious[sig], nullptr);
#endif

    for (NativeRegion& r : ctx.regions) {  // regions the program did not release
        if (r.size) hostUnmapRegion(r.base, r.size);
        r = {};
    }

    NativeRunResult result;
    result.base = base;
    result.entry = entry;
    result.patchedSyscalls = ctx.patched.size();
    result.syscalls = ctx.syscalls;
    result.output = std::move(ctx.output);
    result.seconds = std::chrono::duration<double>(ctx.t1 - ctx.t0).count();
    StopInfo& st = result.stop;
    st.address = ctx.faultRip;
    switch (ctx.end) {
        case End::Exit:
            st.reason = StopReason::Exited;
            st.exitCode = ctx.exitCode;
            break;
        case End::Timeout:
            st.reason = StopReason::InstructionLimit;
            st.message = std::format("delai de {} s depasse", options.timeoutSeconds);
            break;
        case End::Fault:
            st.reason = StopReason::Fault;
            st.message = std::format("{} a 0x{:X} (adresse 0x{:X})", signalName(ctx.detail), ctx.faultRip,
                                     ctx.faultAddress);
            break;
        case End::BadSyscall:
            st.reason = StopReason::Fault;
            st.message = std::format("appel systeme {} inconnu (ABI de test du projet : 0 a 15)", ctx.detail);
            break;
        case End::NativeUnsupported:
            st.reason = StopReason::Unsupported;
            st.message = std::format("appel systeme {} (threads, futex ou TLS) non pris en charge en execution "
                                     "native : seul l'interpreteur le fournit",
                                     ctx.detail);
            break;
        case End::PutsFault:
            st.reason = StopReason::Fault;
            st.message = std::format("puts : chaine illisible a 0x{:X}", ctx.faultAddress);
            break;
        case End::OutputFull:
            st.reason = StopReason::Fault;
            st.message = std::format("sortie console limitee a {} octets", kMaxOutput);
            break;
        case End::None:
            st.reason = StopReason::Fault;
            st.message = timedOut ? "arret force apres le delai" : "fin inattendue du programme";
            break;
    }
    return R::ok(std::move(result));
#endif
}

}  // namespace ps5v::x86
