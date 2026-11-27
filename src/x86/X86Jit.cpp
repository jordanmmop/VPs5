#include "x86/X86Jit.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <unordered_map>
#include <new>

#include "x86/X86Interpreter.h"

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(ZYDIS_DISABLE_ENCODER)
#define PS5V_JIT_HOST 1
#endif

#include <cstdlib>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__)
#include <cpuid.h>
#endif

namespace ps5v::x86::jit {

std::string unavailableReason() {
#if defined(PS5V_JIT_HOST)
    return {};
#elif defined(ZYDIS_DISABLE_ENCODER)
    return "le Zydis de cette compilation n'a pas d'encodeur (ZYDIS_FEATURE_ENCODER)";
#else
    return "l'hote n'est pas un processeur x86-64";
#endif
}

#if !defined(PS5V_JIT_HOST)

struct Engine::Impl {
    Stats stats;
};
Engine::Engine(emu::GuestMemory&) : impl_(std::make_unique<Impl>()) {}
Engine::~Engine() = default;
bool Engine::ready() const { return false; }
const Block* Engine::translate(uint64_t, unsigned, bool& cacheFull) {
    cacheFull = false;
    return nullptr;
}
ExitInfo Engine::execute(const Block&, CpuState&, uint64_t) { return {}; }
void Engine::fillTlb() {}
void Engine::flushTlb() {}
void Engine::flush() {}
void Engine::syncGeneration(uint64_t) {}
const Stats& Engine::stats() const { return impl_->stats; }

#else

namespace {

// ---------------------------------------------------------------------------
// Host memory: [context + TLB (read/write)][code (W^X)] in one reservation, so
// that translated code reaches the context with RIP-relative addressing.
// ---------------------------------------------------------------------------
constexpr std::size_t kPage = 4096;
constexpr std::size_t kDataSize = 64 * 1024;
constexpr std::size_t kCodeSize = 8 * 1024 * 1024;
constexpr std::size_t kTlbEntries = 256;  // must stay 256 (index = one byte of the page number)
constexpr std::size_t kTargetEntries = 1024;  // indirect branch targets (index = low bits of the address)

struct TlbEntry {
    uint64_t tag = ~0ULL;  // guest page number (never matches when invalid)
    uint64_t delta = 0;    // host address - guest address
};

struct Context {
    uint64_t rsp = 0;  // guest RSP (the host keeps its own stack in RSP)
    uint64_t fsBase = 0;
    uint64_t gsBase = 0;
    uint64_t nextRip = 0;  // dynamic exits
    uint64_t exitId = 0;
    uint64_t missAddress = 0;
    uint64_t hostRsp = 0;
    uint64_t state = 0;  // CpuState* while translated code runs
    uint64_t target = 0;
    uint64_t flags = 0;
    uint64_t budget = 0;
    uint32_t hostMxcsr = 0;
    uint32_t guestMxcsr = 0x1F80;  // what the interpreter computes with: round to nearest, exceptions masked
    alignas(16) std::array<uint8_t, 160> hostXmm{};  // Windows: xmm6..xmm15 are callee-saved  // instructions left; each block entry charges its length
    std::array<uint64_t, 6> spill{};
    alignas(64) std::array<TlbEntry, kTlbEntries> read{};
    alignas(64) std::array<TlbEntry, kTlbEntries> write{};
    // Indirect branches (ret, jmp / call through a register or memory): guest
    // target -> translated block entry, looked up by the translated code.
    alignas(64) std::array<TlbEntry, kTargetEntries> targets{};  // tag = guest address, delta = host entry
    uint64_t targetJump = 0;
};
static_assert(sizeof(Context) <= kDataSize);

uint8_t* hostReserve(std::size_t size) {
#if defined(_WIN32)
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
#endif
}
void hostRelease(uint8_t* p, std::size_t size) {
#if defined(_WIN32)
    (void)size;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, size);
#endif
}
// Two views of the same memory: `exec` ([data RW][code RX], fixed once) runs
// the code, `write` (RW) receives it. No page is ever writable and executable
// in one view, and writing code needs no protection change (an mprotect /
// VirtualProtect call stops every core of the process to flush its TLB).
struct DualMapping {
    uint8_t* exec = nullptr;
    uint8_t* write = nullptr;
};
DualMapping hostDualMap(std::size_t dataSize, std::size_t codeSize) {
    DualMapping m;
    if (std::getenv("PS5V_JIT_SINGLE_MAPPING")) return m;  // diagnostic: protection-change path
    const std::size_t size = dataSize + codeSize;
#if defined(_WIN32)
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE,
                                  static_cast<DWORD>(static_cast<uint64_t>(size) >> 32), static_cast<DWORD>(size & 0xFFFFFFFFu),
                                  nullptr);
    if (!h) return m;
    auto* exec = static_cast<uint8_t*>(MapViewOfFile(h, FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE, 0, 0, size));
    auto* write = static_cast<uint8_t*>(MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, size));
    CloseHandle(h);  // the views keep the section alive
    DWORD old = 0;
    if (!exec || !write || !VirtualProtect(exec, dataSize, PAGE_READWRITE, &old) ||
        !VirtualProtect(exec + dataSize, codeSize, PAGE_EXECUTE_READ, &old)) {
        if (exec) UnmapViewOfFile(exec);
        if (write) UnmapViewOfFile(write);
        return m;
    }
#else
    const int fd = memfd_create("ps5v-jit", MFD_CLOEXEC);
    if (fd < 0) return m;
    void* exec = MAP_FAILED;
    void* write = MAP_FAILED;
    if (ftruncate(fd, static_cast<off_t>(size)) == 0) {
        exec = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        write = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    close(fd);  // the mappings keep the memory alive
    if (exec == MAP_FAILED || write == MAP_FAILED ||
        mprotect(static_cast<uint8_t*>(exec) + dataSize, codeSize, PROT_READ | PROT_EXEC) != 0) {
        if (exec != MAP_FAILED) munmap(exec, size);
        if (write != MAP_FAILED) munmap(write, size);
        return m;
    }
#endif
    m.exec = static_cast<uint8_t*>(exec);
    m.write = static_cast<uint8_t*>(write);
    return m;
}
void hostDualUnmap(const DualMapping& m, std::size_t size) {
#if defined(_WIN32)
    (void)size;
    UnmapViewOfFile(m.exec);
    UnmapViewOfFile(m.write);
#else
    munmap(m.exec, size);
    munmap(m.write, size);
#endif
}

bool hostProtect(uint8_t* p, std::size_t size, bool executable) {
#if defined(_WIN32)
    DWORD old = 0;
    if (!VirtualProtect(p, size, executable ? PAGE_EXECUTE_READ : PAGE_READWRITE, &old)) return false;
    if (executable) FlushInstructionCache(GetCurrentProcess(), p, size);
    return true;
#else
    return mprotect(p, size, executable ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE)) == 0;
#endif
}

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------
constexpr unsigned kRsp = 4;
constexpr ZydisRegister kGpr64[16] = {ZYDIS_REGISTER_RAX, ZYDIS_REGISTER_RCX, ZYDIS_REGISTER_RDX, ZYDIS_REGISTER_RBX,
                                      ZYDIS_REGISTER_RSP, ZYDIS_REGISTER_RBP, ZYDIS_REGISTER_RSI, ZYDIS_REGISTER_RDI,
                                      ZYDIS_REGISTER_R8,  ZYDIS_REGISTER_R9,  ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R11,
                                      ZYDIS_REGISTER_R12, ZYDIS_REGISTER_R13, ZYDIS_REGISTER_R14, ZYDIS_REGISTER_R15};
constexpr ZydisRegister kGpr32[16] = {ZYDIS_REGISTER_EAX,  ZYDIS_REGISTER_ECX,  ZYDIS_REGISTER_EDX,  ZYDIS_REGISTER_EBX,
                                      ZYDIS_REGISTER_ESP,  ZYDIS_REGISTER_EBP,  ZYDIS_REGISTER_ESI,  ZYDIS_REGISTER_EDI,
                                      ZYDIS_REGISTER_R8D,  ZYDIS_REGISTER_R9D,  ZYDIS_REGISTER_R10D, ZYDIS_REGISTER_R11D,
                                      ZYDIS_REGISTER_R12D, ZYDIS_REGISTER_R13D, ZYDIS_REGISTER_R14D, ZYDIS_REGISTER_R15D};
constexpr ZydisRegister kGpr16[16] = {ZYDIS_REGISTER_AX,   ZYDIS_REGISTER_CX,   ZYDIS_REGISTER_DX,   ZYDIS_REGISTER_BX,
                                      ZYDIS_REGISTER_SP,   ZYDIS_REGISTER_BP,   ZYDIS_REGISTER_SI,   ZYDIS_REGISTER_DI,
                                      ZYDIS_REGISTER_R8W,  ZYDIS_REGISTER_R9W,  ZYDIS_REGISTER_R10W, ZYDIS_REGISTER_R11W,
                                      ZYDIS_REGISTER_R12W, ZYDIS_REGISTER_R13W, ZYDIS_REGISTER_R14W, ZYDIS_REGISTER_R15W};
constexpr ZydisRegister kGpr8[16] = {ZYDIS_REGISTER_AL,   ZYDIS_REGISTER_CL,   ZYDIS_REGISTER_DL,   ZYDIS_REGISTER_BL,
                                     ZYDIS_REGISTER_SPL,  ZYDIS_REGISTER_BPL,  ZYDIS_REGISTER_SIL,  ZYDIS_REGISTER_DIL,
                                     ZYDIS_REGISTER_R8B,  ZYDIS_REGISTER_R9B,  ZYDIS_REGISTER_R10B, ZYDIS_REGISTER_R11B,
                                     ZYDIS_REGISTER_R12B, ZYDIS_REGISTER_R13B, ZYDIS_REGISTER_R14B, ZYDIS_REGISTER_R15B};

ZydisRegister gpr(unsigned index, unsigned bytes) {
    switch (bytes) {
        case 1: return kGpr8[index];
        case 2: return kGpr16[index];
        case 4: return kGpr32[index];
        default: return kGpr64[index];
    }
}

bool isHigh8(ZydisRegister r) {
    return r == ZYDIS_REGISTER_AH || r == ZYDIS_REGISTER_CH || r == ZYDIS_REGISTER_DH || r == ZYDIS_REGISTER_BH;
}

// General register index (0..15, hardware numbering) or -1. Not
// ZydisRegisterGetId: for byte registers it gives the position among
// AL..BH, SPL..DIL, R8B.. (R8B -> 12), not the register number.
int gprIndex(ZydisRegister r) {
    switch (ZydisRegisterGetClass(r)) {
        case ZYDIS_REGCLASS_GPR8:
        case ZYDIS_REGCLASS_GPR16:
        case ZYDIS_REGCLASS_GPR32:
        case ZYDIS_REGCLASS_GPR64:
            if (isHigh8(r)) return -1;
            return static_cast<int>(ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r)) -
                   static_cast<int>(ZYDIS_REGISTER_RAX);
        default: return -1;
    }
}

unsigned widthBytes(ZydisRegister r) { return ZydisRegisterGetWidth(ZYDIS_MACHINE_MODE_LONG_64, r) / 8; }

constexpr uint64_t kStatus = flags::Status;

// Instruction set extensions of the host. An instruction is executed
// natively only if the host has its extension (without BMI1, tzcnt would run
// as bsf, with another result).
struct HostFeatures {
    bool avx2fma = false;  // AVX, AVX2, FMA, and the OS saves the ymm registers (XGETBV)
    bool bmi1 = false, bmi2 = false, popcnt = false, lzcnt = false;
};
std::array<uint32_t, 4> cpuid(uint32_t leaf, uint32_t sub = 0) {
    std::array<uint32_t, 4> r{};
#if defined(_MSC_VER)
    int v[4];
    __cpuidex(v, static_cast<int>(leaf), static_cast<int>(sub));
    for (int i = 0; i < 4; ++i) r[static_cast<std::size_t>(i)] = static_cast<uint32_t>(v[i]);
#else
    __cpuid_count(leaf, sub, r[0], r[1], r[2], r[3]);
#endif
    return r;
}
HostFeatures hostFeatures() {
    HostFeatures f;
    if (cpuid(0)[0] < 7) return f;
    const auto l1 = cpuid(1), l7 = cpuid(7), e1 = cpuid(0x80000001);
    const uint32_t ecx = l1[2], ebx7 = l7[1];
    f.popcnt = (ecx >> 23) & 1;
    f.lzcnt = (e1[2] >> 5) & 1;  // ABM
    f.bmi1 = (ebx7 >> 3) & 1;
    f.bmi2 = (ebx7 >> 8) & 1;
    const bool fma = (ecx >> 12) & 1, osxsave = (ecx >> 27) & 1, avx = (ecx >> 28) & 1;
    if (fma && osxsave && avx) {
#if defined(_MSC_VER)
        const uint64_t xcr0 = _xgetbv(0);
#else
        uint32_t lo = 0, hi = 0;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        const uint64_t xcr0 = (uint64_t{hi} << 32) | lo;
#endif
        f.avx2fma = (xcr0 & 6) == 6 && ((ebx7 >> 5) & 1);  // SSE and AVX state enabled; AVX2
    }
    return f;
}

// Bit manipulation instructions of the interpreter, with the extension each needs.
bool bitManipulationOk(ZydisMnemonic m, const HostFeatures& f) {
    switch (m) {
        case ZYDIS_MNEMONIC_ANDN: case ZYDIS_MNEMONIC_TZCNT: return f.bmi1;
        case ZYDIS_MNEMONIC_MULX: case ZYDIS_MNEMONIC_SHLX: case ZYDIS_MNEMONIC_SHRX: case ZYDIS_MNEMONIC_SARX:
        case ZYDIS_MNEMONIC_RORX: return f.bmi2;
        case ZYDIS_MNEMONIC_POPCNT: return f.popcnt;
        case ZYDIS_MNEMONIC_LZCNT: return f.lzcnt;
        default: return false;
    }
}

// VEX instructions translated: exactly the vector subset of the interpreter
// (an instruction it refuses must stop the program, translated or not).
bool interpreterVectorMnemonic(ZydisMnemonic m) {
    static const std::vector<bool> table = [] {
        std::vector<bool> t(ZYDIS_MNEMONIC_MAX_VALUE + 1, false);
        const std::vector<std::string> names = X86Interpreter::supportedMnemonics();
        for (int i = 0; i <= ZYDIS_MNEMONIC_MAX_VALUE; ++i) {
            const char* n = ZydisMnemonicGetString(static_cast<ZydisMnemonic>(i));
            if (n && n[0] == 'v' && std::find(names.begin(), names.end(), n) != names.end()) t[static_cast<std::size_t>(i)] = true;
        }
        return t;
    }();
    return m >= 0 && m <= ZYDIS_MNEMONIC_MAX_VALUE && table[static_cast<std::size_t>(m)];
}

// Aligned vector moves fault (#GP) on a misaligned address: checked like atomics.
bool alignedVectorMove(ZydisMnemonic m) {
    return m == ZYDIS_MNEMONIC_VMOVAPS || m == ZYDIS_MNEMONIC_VMOVAPD || m == ZYDIS_MNEMONIC_VMOVDQA;
}

// ---------------------------------------------------------------------------
// Emitter
// ---------------------------------------------------------------------------
ZydisEncoderOperand R(ZydisRegister r) {
    ZydisEncoderOperand o{};
    o.type = ZYDIS_OPERAND_TYPE_REGISTER;
    o.reg.value = r;
    return o;
}
ZydisEncoderOperand M(ZydisRegister base, int64_t disp, unsigned size, ZydisRegister index = ZYDIS_REGISTER_NONE,
                      uint8_t scale = 0) {
    ZydisEncoderOperand o{};
    o.type = ZYDIS_OPERAND_TYPE_MEMORY;
    o.mem.base = base;
    o.mem.index = index;
    o.mem.scale = index == ZYDIS_REGISTER_NONE ? 0 : scale;
    o.mem.displacement = disp;
    o.mem.size = static_cast<ZyanU16>(size);
    return o;
}
ZydisEncoderOperand I(int64_t v) {
    ZydisEncoderOperand o{};
    o.type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
    o.imm.s = v;
    return o;
}

class Asm {
public:
    explicit Asm(uint64_t base) : base_(base) {}
    std::vector<uint8_t> bytes;
    bool ok = true;

    [[nodiscard]] uint64_t here() const { return base_ + bytes.size(); }
    void raw(std::initializer_list<uint8_t> b) { bytes.insert(bytes.end(), b); }
    void raw(const uint8_t* p, std::size_t n) { bytes.insert(bytes.end(), p, p + n); }

    // Absolute mode: a RIP-based memory operand holds the absolute target address.
    void ins(ZydisMnemonic m, std::initializer_list<ZydisEncoderOperand> ops) {
        ZydisEncoderRequest r{};
        r.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
        r.mnemonic = m;
        r.operand_count = static_cast<ZyanU8>(ops.size());
        std::copy(ops.begin(), ops.end(), r.operands);
        encode(r, true);
    }
    void encode(ZydisEncoderRequest& r, bool absolute) {
        uint8_t buf[ZYDIS_MAX_INSTRUCTION_LENGTH];
        ZyanUSize len = sizeof(buf);
        const ZyanStatus st = absolute ? ZydisEncoderEncodeInstructionAbsolute(&r, buf, &len, here())
                                       : ZydisEncoderEncodeInstruction(&r, buf, &len);
        if (!ZYAN_SUCCESS(st)) {
            ok = false;
            return;
        }
        raw(buf, len);
    }
    // rel32 branches to labels patched later.
    std::size_t jcc32(uint8_t cc) {
        raw({0x0F, static_cast<uint8_t>(0x80 | cc), 0, 0, 0, 0});
        return bytes.size() - 4;
    }
    std::size_t jmp32() {
        raw({0xE9, 0, 0, 0, 0});
        return bytes.size() - 4;
    }
    void bind(std::size_t field) { bindTo(field, bytes.size()); }
    void bindTo(std::size_t field, std::size_t target) {
        const auto rel = static_cast<int32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(field + 4));
        std::memcpy(bytes.data() + field, &rel, 4);
    }
    void jmpAbsolute(uint64_t target) {
        const std::size_t f = jmp32();
        const auto rel = static_cast<int32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(base_ + f + 4));
        std::memcpy(bytes.data() + f, &rel, 4);
    }

    // Helpers.
    void loadRip(ZydisRegister r, uint64_t abs) { ins(ZYDIS_MNEMONIC_MOV, {R(r), M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(abs), 8)}); }
    void storeRip(uint64_t abs, ZydisRegister r) { ins(ZYDIS_MNEMONIC_MOV, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(abs), 8), R(r)}); }
    void storeRipImm(uint64_t abs, int32_t v) { ins(ZYDIS_MNEMONIC_MOV, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(abs), 8), I(v)}); }
    void movImm(ZydisRegister r, uint64_t v) { ins(ZYDIS_MNEMONIC_MOV, {R(r), I(static_cast<int64_t>(v))}); }
    void lea(ZydisRegister d, ZydisRegister base, int64_t disp, ZydisRegister index = ZYDIS_REGISTER_NONE, uint8_t scale = 0) {
        ins(ZYDIS_MNEMONIC_LEA, {R(d), M(base, disp, 8, index, scale)});
    }

private:
    uint64_t base_;
};

// ---------------------------------------------------------------------------
// Instruction classes
// ---------------------------------------------------------------------------
enum class Kind : uint8_t { Generic, Lea, Nop, Push, Pop, Call, Ret, Jmp, Jcc, Leave, Div };

bool isGenericMnemonic(ZydisMnemonic m) {
    switch (m) {
        case ZYDIS_MNEMONIC_MOV: case ZYDIS_MNEMONIC_MOVZX: case ZYDIS_MNEMONIC_MOVSX: case ZYDIS_MNEMONIC_MOVSXD:
        case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_ADC: case ZYDIS_MNEMONIC_SBB:
        case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR: case ZYDIS_MNEMONIC_CMP:
        case ZYDIS_MNEMONIC_TEST: case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC: case ZYDIS_MNEMONIC_NEG:
        case ZYDIS_MNEMONIC_NOT: case ZYDIS_MNEMONIC_IMUL: case ZYDIS_MNEMONIC_MUL: case ZYDIS_MNEMONIC_SHL:
        case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR:
        case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: case ZYDIS_MNEMONIC_XCHG: case ZYDIS_MNEMONIC_XADD:
        case ZYDIS_MNEMONIC_CMPXCHG: case ZYDIS_MNEMONIC_CBW: case ZYDIS_MNEMONIC_CWDE: case ZYDIS_MNEMONIC_CDQE:
        case ZYDIS_MNEMONIC_CWD: case ZYDIS_MNEMONIC_CDQ: case ZYDIS_MNEMONIC_CQO: case ZYDIS_MNEMONIC_BSWAP:
        case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC:
        case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_SETLE:
        case ZYDIS_MNEMONIC_SETNB: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_SETNLE:
        case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_SETNP: case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_SETNZ:
        case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_SETZ:
        case ZYDIS_MNEMONIC_CMOVB: case ZYDIS_MNEMONIC_CMOVBE: case ZYDIS_MNEMONIC_CMOVL: case ZYDIS_MNEMONIC_CMOVLE:
        case ZYDIS_MNEMONIC_CMOVNB: case ZYDIS_MNEMONIC_CMOVNBE: case ZYDIS_MNEMONIC_CMOVNL:
        case ZYDIS_MNEMONIC_CMOVNLE: case ZYDIS_MNEMONIC_CMOVNO: case ZYDIS_MNEMONIC_CMOVNP:
        case ZYDIS_MNEMONIC_CMOVNS: case ZYDIS_MNEMONIC_CMOVNZ: case ZYDIS_MNEMONIC_CMOVO: case ZYDIS_MNEMONIC_CMOVP:
        case ZYDIS_MNEMONIC_CMOVS: case ZYDIS_MNEMONIC_CMOVZ: return true;
        default: return false;
    }
}

struct Decoded {
    ZydisDecodedInstruction d{};
    std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> ops{};
    std::array<uint8_t, 15> bytes{};
    uint64_t address = 0;
    Kind kind = Kind::Generic;
    uint64_t flagsLiveIn = kStatus;  // guest flags read before being overwritten, from this instruction on
};

// Guest jcc condition code (low nibble of 0F 8x) from the mnemonic.
int conditionCode(ZydisMnemonic m) {
    switch (m) {
        case ZYDIS_MNEMONIC_JO: return 0x0;
        case ZYDIS_MNEMONIC_JNO: return 0x1;
        case ZYDIS_MNEMONIC_JB: return 0x2;
        case ZYDIS_MNEMONIC_JNB: return 0x3;
        case ZYDIS_MNEMONIC_JZ: return 0x4;
        case ZYDIS_MNEMONIC_JNZ: return 0x5;
        case ZYDIS_MNEMONIC_JBE: return 0x6;
        case ZYDIS_MNEMONIC_JNBE: return 0x7;
        case ZYDIS_MNEMONIC_JS: return 0x8;
        case ZYDIS_MNEMONIC_JNS: return 0x9;
        case ZYDIS_MNEMONIC_JP: return 0xA;
        case ZYDIS_MNEMONIC_JNP: return 0xB;
        case ZYDIS_MNEMONIC_JL: return 0xC;
        case ZYDIS_MNEMONIC_JNL: return 0xD;
        case ZYDIS_MNEMONIC_JLE: return 0xE;
        case ZYDIS_MNEMONIC_JNLE: return 0xF;
        default: return -1;
    }
}

const ZydisDecodedOperand* visibleMemory(const Decoded& x) {
    for (unsigned i = 0; i < x.d.operand_count_visible; ++i) {
        if (x.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) return &x.ops[i];
    }
    return nullptr;
}

bool memoryOk(const ZydisDecodedOperand& m) {
    if (m.mem.base == ZYDIS_REGISTER_RIP) return m.mem.index == ZYDIS_REGISTER_NONE;
    if (m.mem.base != ZYDIS_REGISTER_NONE && ZydisRegisterGetClass(m.mem.base) != ZYDIS_REGCLASS_GPR64) return false;
    if (m.mem.index != ZYDIS_REGISTER_NONE && ZydisRegisterGetClass(m.mem.index) != ZYDIS_REGCLASS_GPR64) return false;
    return m.mem.disp.value >= INT32_MIN && m.mem.disp.value <= INT32_MAX;
}

// Decides whether (and how) the instruction is translated.
bool classify(Decoded& x, const HostFeatures& host) {
    const ZydisDecodedInstruction& d = x.d;
    if (d.machine_mode != ZYDIS_MACHINE_MODE_LONG_64 || d.address_width != 64) return false;
    if (d.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) return false;
    for (unsigned i = 0; i < d.operand_count; ++i) {
        const ZydisDecodedOperand& o = x.ops[i];
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && isHigh8(o.reg.value)) return false;
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.type == ZYDIS_MEMOP_TYPE_MEM && i < d.operand_count_visible &&
            !memoryOk(o)) {
            return false;
        }
    }
    const ZydisMnemonic m = d.mnemonic;
    const ZydisDecodedOperand& o0 = x.ops[0];
    const bool reg64 = o0.type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(o0.reg.value) == ZYDIS_REGCLASS_GPR64;
    switch (m) {
        case ZYDIS_MNEMONIC_NOP:
        case ZYDIS_MNEMONIC_ENDBR64: x.kind = Kind::Nop; return true;
        case ZYDIS_MNEMONIC_LEA:
            x.kind = Kind::Lea;
            return gprIndex(o0.reg.value) >= 0 && widthBytes(o0.reg.value) >= 4 && memoryOk(x.ops[1]);
        case ZYDIS_MNEMONIC_PUSH:
            x.kind = Kind::Push;
            if (d.operand_width != 64) return false;
            if (o0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) return true;
            return reg64 && gprIndex(o0.reg.value) != static_cast<int>(kRsp);
        case ZYDIS_MNEMONIC_POP:
            x.kind = Kind::Pop;
            return d.operand_width == 64 && reg64 && gprIndex(o0.reg.value) != static_cast<int>(kRsp);
        case ZYDIS_MNEMONIC_LEAVE: x.kind = Kind::Leave; return d.operand_width == 64;
        case ZYDIS_MNEMONIC_RET: x.kind = Kind::Ret; return d.operand_width == 64;
        case ZYDIS_MNEMONIC_CALL:
        case ZYDIS_MNEMONIC_JMP:
            x.kind = m == ZYDIS_MNEMONIC_CALL ? Kind::Call : Kind::Jmp;
            if (o0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) return o0.imm.is_relative;
            if (o0.type == ZYDIS_OPERAND_TYPE_REGISTER) return reg64 && gprIndex(o0.reg.value) != static_cast<int>(kRsp);
            return o0.type == ZYDIS_OPERAND_TYPE_MEMORY && o0.size == 64 && memoryOk(o0);
        default: break;
    }
    if (m == ZYDIS_MNEMONIC_DIV || m == ZYDIS_MNEMONIC_IDIV) {  // 16, 32, 64 bits (8 bits uses AH)
        x.kind = Kind::Div;
        if (d.operand_width < 16) return false;
        if (o0.type == ZYDIS_OPERAND_TYPE_MEMORY) return memoryOk(o0);
        return o0.type == ZYDIS_OPERAND_TYPE_REGISTER && gprIndex(o0.reg.value) >= 0 &&
               gprIndex(o0.reg.value) != static_cast<int>(kRsp);
    }
    if (conditionCode(m) >= 0) {
        x.kind = Kind::Jcc;
        return o0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && o0.imm.is_relative;
    }
    if (bitManipulationOk(m, host)) {
        // BMI1 / BMI2 / popcnt / lzcnt: general registers only, like the others.
    } else if (d.attributes & ZYDIS_ATTRIB_HAS_VEX) {
        if (!host.avx2fma || d.encoding != ZYDIS_INSTRUCTION_ENCODING_VEX || !interpreterVectorMnemonic(m)) return false;
    } else if (!isGenericMnemonic(m)) {
        return false;
    }
    x.kind = Kind::Generic;
    for (unsigned i = d.operand_count_visible; i < d.operand_count; ++i) {
        const ZydisDecodedOperand& o = x.ops[i];
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) return false;  // implicit memory (stack...)
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && gprIndex(o.reg.value) == static_cast<int>(kRsp)) return false;
    }
    // bt* with a register bit offset address memory outside the operand.
    if ((m == ZYDIS_MNEMONIC_BT || m == ZYDIS_MNEMONIC_BTS || m == ZYDIS_MNEMONIC_BTR || m == ZYDIS_MNEMONIC_BTC) &&
        o0.type == ZYDIS_OPERAND_TYPE_MEMORY && x.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        return false;
    }
    return true;
}

bool endsBlock(Kind k) { return k == Kind::Call || k == Kind::Ret || k == Kind::Jmp || k == Kind::Jcc; }

}  // namespace

// ---------------------------------------------------------------------------
struct Engine::Impl {
    emu::GuestMemory& mem;
    ZydisDecoder decoder{};
    uint8_t* region = nullptr;   // execution view: [context + TLB][code]
    uint8_t* writable = nullptr; // second view of the code (dual mapping), or null: protection changes
    Context* ctx = nullptr;
    uint8_t* code = nullptr;
    std::size_t codeUsed = 0;  // bytes, trampolines included
    std::size_t trampolineEnd = 0;
    uint64_t enterAddress = 0;
    uint64_t exitAddress = 0;
    std::vector<std::unique_ptr<Block>> blocks;
    std::unordered_map<uint64_t, Block*> byAddress;  // guest address -> translated block
    HostFeatures host;                               // extensions translated (host.avx2fma: ymm registers carried)
    bool vector = false;
    std::vector<Exit> exits;                         // exit ids are indices (stored by the code)
    uint64_t generation = ~0ULL;
    Stats stats;

    explicit Impl(emu::GuestMemory& m) : mem(m) {
        ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
        if (const DualMapping views = hostDualMap(kDataSize, kCodeSize); views.exec) {
            region = views.exec;
            writable = views.write;
        } else {
            region = hostReserve(kDataSize + kCodeSize);
            if (!region) return;
        }
        ctx = new (region) Context();
        code = region + kDataSize;
        host = hostFeatures();
        if (std::getenv("PS5V_JIT_NO_VECTOR")) host.avx2fma = false;  // diagnostic: vector code interpreted
        vector = host.avx2fma;
        if (!buildTrampolines()) {
            release();
            ctx = nullptr;
        }
    }
    ~Impl() { release(); }
    void release() {
        if (!region) return;
        if (writable) {
            hostDualUnmap(DualMapping{region, writable}, kDataSize + kCodeSize);
        } else {
            hostRelease(region, kDataSize + kCodeSize);
        }
        region = nullptr;
        writable = nullptr;
    }

    // Writes code bytes at `dst` (inside the execution view).
    bool writeCode(uint8_t* dst, const void* src, std::size_t n) {
        if (writable) {
            std::memcpy(writable + (dst - region), src, n);
#if defined(_WIN32)
            FlushInstructionCache(GetCurrentProcess(), dst, n);
#endif
            return true;
        }
        uint8_t* first = reinterpret_cast<uint8_t*>(at(dst) & ~(kPage - 1));
        const std::size_t span = ((at(dst) + n + kPage - 1) & ~(kPage - 1)) - at(first);
        if (!hostProtect(first, span, false)) return false;
        std::memcpy(dst, src, n);
        return hostProtect(first, span, true);
    }

    uint64_t at(const void* p) const { return reinterpret_cast<uint64_t>(p); }
    uint64_t ctxField(const void* field) const { return at(field); }

    // Copies `a` into the code area (made writable only meanwhile).
    const void* commit(const Asm& a) {
        if (!a.ok || codeUsed + a.bytes.size() > kCodeSize) return nullptr;
        uint8_t* dst = code + codeUsed;
        if (!writeCode(dst, a.bytes.data(), a.bytes.size())) return nullptr;
        codeUsed = (codeUsed + a.bytes.size() + 15) & ~std::size_t{15};
        return dst;
    }

    // enter(CpuState* state, const void* code) / shared exit.
    bool buildTrampolines() {
        Asm a(at(code));
        const ZydisRegister saved[] = {ZYDIS_REGISTER_RBX, ZYDIS_REGISTER_RBP, ZYDIS_REGISTER_RDI, ZYDIS_REGISTER_RSI,
                                       ZYDIS_REGISTER_R12, ZYDIS_REGISTER_R13, ZYDIS_REGISTER_R14, ZYDIS_REGISTER_R15};
#if defined(_WIN32)
        const unsigned arg0 = 1, arg1 = 2;  // rcx, rdx
#else
        const unsigned arg0 = 7, arg1 = 6;  // rdi, rsi
#endif
        // --- enter
        for (ZydisRegister r : saved) a.ins(ZYDIS_MNEMONIC_PUSH, {R(r)});
        a.storeRip(ctxField(&ctx->hostRsp), ZYDIS_REGISTER_RSP);
        a.storeRip(ctxField(&ctx->state), kGpr64[arg0]);
        a.storeRip(ctxField(&ctx->target), kGpr64[arg1]);
        a.ins(ZYDIS_MNEMONIC_PUSH, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(ctxField(&ctx->flags)), 8)});
        a.ins(ZYDIS_MNEMONIC_POPFQ, {});
        constexpr auto kYmm = static_cast<int64_t>(offsetof(CpuState, ymm));
        if (vector) {
#if defined(_WIN32)
            for (unsigned i = 0; i < 10; ++i) {
                a.ins(ZYDIS_MNEMONIC_VMOVDQU, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(ctxField(&ctx->hostXmm[16 * i])), 16),
                                               R(static_cast<ZydisRegister>(ZYDIS_REGISTER_XMM6 + i))});
            }
#endif
            a.ins(ZYDIS_MNEMONIC_VSTMXCSR, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(ctxField(&ctx->hostMxcsr)), 4)});
            a.ins(ZYDIS_MNEMONIC_VLDMXCSR, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(ctxField(&ctx->guestMxcsr)), 4)});
            for (unsigned i = 0; i < 16; ++i) {
                a.ins(ZYDIS_MNEMONIC_VMOVDQU, {R(static_cast<ZydisRegister>(ZYDIS_REGISTER_YMM0 + i)),
                                               M(kGpr64[arg0], kYmm + static_cast<int64_t>(32 * i), 32)});
            }
        }
        for (unsigned i = 0; i < 16; ++i) {
            if (i == kRsp || i == arg0) continue;
            a.ins(ZYDIS_MNEMONIC_MOV, {R(kGpr64[i]), M(kGpr64[arg0], static_cast<int64_t>(i * 8), 8)});
        }
        a.ins(ZYDIS_MNEMONIC_MOV, {R(kGpr64[arg0]), M(kGpr64[arg0], static_cast<int64_t>(arg0 * 8), 8)});
        a.ins(ZYDIS_MNEMONIC_JMP, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(ctxField(&ctx->target)), 8)});
        const std::size_t exitOffset = (a.bytes.size() + 15) & ~std::size_t{15};
        while (a.bytes.size() < exitOffset) a.raw({0xCC});
        // --- exit (guest registers live, guest flags in RFLAGS)
        a.ins(ZYDIS_MNEMONIC_PUSHFQ, {});
        a.ins(ZYDIS_MNEMONIC_POP, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(ctxField(&ctx->flags)), 8)});
        a.storeRip(ctxField(&ctx->spill[0]), ZYDIS_REGISTER_RAX);
        a.loadRip(ZYDIS_REGISTER_RAX, ctxField(&ctx->state));
        if (vector) {
            for (unsigned i = 0; i < 16; ++i) {
                a.ins(ZYDIS_MNEMONIC_VMOVDQU, {M(ZYDIS_REGISTER_RAX, kYmm + static_cast<int64_t>(32 * i), 32),
                                               R(static_cast<ZydisRegister>(ZYDIS_REGISTER_YMM0 + i))});
            }
            a.ins(ZYDIS_MNEMONIC_VLDMXCSR, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(ctxField(&ctx->hostMxcsr)), 4)});
            a.ins(ZYDIS_MNEMONIC_VZEROUPPER, {});
#if defined(_WIN32)
            for (unsigned i = 0; i < 10; ++i) {
                a.ins(ZYDIS_MNEMONIC_VMOVDQU, {R(static_cast<ZydisRegister>(ZYDIS_REGISTER_XMM6 + i)),
                                               M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(ctxField(&ctx->hostXmm[16 * i])), 16)});
            }
#endif
        }
        for (unsigned i = 1; i < 16; ++i) {
            if (i == kRsp) continue;
            a.ins(ZYDIS_MNEMONIC_MOV, {M(ZYDIS_REGISTER_RAX, static_cast<int64_t>(i * 8), 8), R(kGpr64[i])});
        }
        a.loadRip(ZYDIS_REGISTER_RCX, ctxField(&ctx->spill[0]));
        a.ins(ZYDIS_MNEMONIC_MOV, {M(ZYDIS_REGISTER_RAX, 0, 8), R(ZYDIS_REGISTER_RCX)});
        a.ins(ZYDIS_MNEMONIC_CLD, {});
        a.loadRip(ZYDIS_REGISTER_RSP, ctxField(&ctx->hostRsp));
        for (int i = 7; i >= 0; --i) a.ins(ZYDIS_MNEMONIC_POP, {R(saved[i])});
        a.raw({0xC3});
        const void* p = commit(a);
        if (!p) return false;
        enterAddress = at(p);
        exitAddress = at(p) + exitOffset;
        trampolineEnd = codeUsed;
        return true;
    }

    void flushTlb() {
        for (auto& e : ctx->read) e = TlbEntry{};
        for (auto& e : ctx->write) e = TlbEntry{};
    }

    // Turns an exit into a direct jump to the translated block of its target.
    void link(Exit& x) {
        const auto it = byAddress.find(x.rip);
        if (it == byAddress.end()) return;
        uint8_t* field = const_cast<uint8_t*>(x.block->code) + x.patchOffset;
        const auto rel = static_cast<int32_t>(at(it->second->code) - (at(field) + 4));
        if (!writeCode(field, &rel, 4)) return;
        x.linked = true;
        ++stats.links;
    }

    void flush() {
        for (auto& t : ctx->targets) t = TlbEntry{};
        byAddress.clear();
        exits.clear();
        blocks.clear();
        codeUsed = trampolineEnd;
        stats.codeBytes = 0;
        ++stats.flushes;
    }
};

// ---------------------------------------------------------------------------
// Translation of one block
// ---------------------------------------------------------------------------
namespace {

constexpr ZydisRegister kScratchOrder[] = {ZYDIS_REGISTER_R11, ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R9,
                                           ZYDIS_REGISTER_R8,  ZYDIS_REGISTER_R15, ZYDIS_REGISTER_R14,
                                           ZYDIS_REGISTER_R13, ZYDIS_REGISTER_R12, ZYDIS_REGISTER_RBX,
                                           ZYDIS_REGISTER_RBP, ZYDIS_REGISTER_RSI, ZYDIS_REGISTER_RDI,
                                           ZYDIS_REGISTER_RDX, ZYDIS_REGISTER_RCX, ZYDIS_REGISTER_RAX};

struct MissStub {
    std::vector<std::size_t> branches;  // rel32 fields to bind to the stub
    ZydisRegister address;              // holds the guest address at the branch (NONE: not a TLB miss)
    std::vector<std::pair<ZydisRegister, unsigned>> restore;  // register, spill slot
    uint32_t exitId;
};

class Translator {
public:
    Translator(Engine::Impl& e, Block& out, uint64_t base) : e_(e), ctx_(*e.ctx), out_(out), a_(base) {}

    bool emitBlock(std::vector<Decoded>& insns, bool fallthrough) {
        // Entry: charge the block to the budget, leave if it does not cover it.
        const auto count = static_cast<int32_t>(out_.count);
        a_.ins(ZYDIS_MNEMONIC_PUSHFQ, {});
        a_.ins(ZYDIS_MNEMONIC_SUB, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(field(&ctx_.budget)), 8), I(count)});
        const std::size_t short_ = a_.jcc32(0x2);  // jb: budget < count
        if (insns.front().flagsLiveIn) {
            a_.ins(ZYDIS_MNEMONIC_POPFQ, {});
        } else {
            a_.lea(ZYDIS_REGISTER_RSP, ZYDIS_REGISTER_RSP, 8);
        }
        for (std::size_t i = 0; i < insns.size() && a_.ok; ++i) emit(insns[i], static_cast<uint32_t>(i));
        if (fallthrough) {
            const Decoded& last = insns.back();
            exitTo(last.address + last.d.length, static_cast<uint32_t>(insns.size()));
        }
        a_.bind(short_);
        a_.ins(ZYDIS_MNEMONIC_ADD, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(field(&ctx_.budget)), 8), I(count)});
        a_.ins(ZYDIS_MNEMONIC_POPFQ, {});
        const uint32_t refused = newExit(out_.address, 0, false, false);
        e_.exits[refused].refund = 0;  // nothing was charged
        a_.storeRipImm(field(&ctx_.exitId), static_cast<int32_t>(refused));
        a_.jmpAbsolute(e_.exitAddress);
        for (const MissStub& s : stubs_) {
            for (std::size_t f : s.branches) a_.bind(f);
            if (s.address != ZYDIS_REGISTER_NONE) a_.storeRip(field(&ctx_.missAddress), s.address);
            a_.ins(ZYDIS_MNEMONIC_POPFQ, {});
            for (auto [r, slot] : s.restore) a_.loadRip(r, field(&ctx_.spill[slot]));
            a_.storeRipImm(field(&ctx_.exitId), static_cast<int32_t>(s.exitId));
            a_.jmpAbsolute(e_.exitAddress);
        }
        return a_.ok;
    }

    Asm& assembler() { return a_; }

private:
    Engine::Impl& e_;
    Context& ctx_;
    Block& out_;
    Asm a_;
    std::vector<MissStub> stubs_;
    // Scratch registers of the current instruction.
    uint32_t used_ = 0;  // guest registers the instruction uses (bit per index)
    std::vector<std::pair<ZydisRegister, unsigned>> spilled_;

    uint64_t field(const void* p) const { return reinterpret_cast<uint64_t>(p); }

    uint32_t newExit(uint64_t rip, uint32_t completed, bool dynamic, bool miss) {
        Exit x;
        x.rip = rip;
        x.completed = completed;
        x.refund = out_.count - completed;
        x.dynamic = dynamic;
        x.miss = miss;
        x.block = &out_;
        e_.exits.push_back(x);
        return static_cast<uint32_t>(e_.exits.size() - 1);
    }
    // Constant target: a jump (to the next instruction until the exit is
    // linked to the target's translated block), then the exit itself.
    void exitTo(uint64_t rip, uint32_t completed) {
        const uint32_t id = newExit(rip, completed, false, false);
        const std::size_t f = a_.jmp32();
        a_.bindTo(f, a_.bytes.size());
        e_.exits[id].linkable = true;
        e_.exits[id].patchOffset = static_cast<uint32_t>(f);
        a_.storeRipImm(field(&ctx_.exitId), static_cast<int32_t>(id));
        a_.jmpAbsolute(e_.exitAddress);
    }
    void exitDynamic(uint32_t completed) {
        a_.storeRipImm(field(&ctx_.exitId), static_cast<int32_t>(newExit(0, completed, true, false)));
        a_.jmpAbsolute(e_.exitAddress);
    }
    // Target in ctx.nextRip: jump straight to its translated block if the
    // target table knows it (its entry charges the budget), else leave.
    void dynamicJump(uint32_t completed) {
        used_ = 1U << kRsp;
        spilled_.clear();
        const ZydisRegister s1 = scratch(), s2 = scratch(), s3 = scratch();
        const auto spilled = spilled_;
        const ZydisRegister s2d = gpr(static_cast<unsigned>(gprIndex(s2)), 4);
        a_.loadRip(s1, field(&ctx_.nextRip));
        a_.ins(ZYDIS_MNEMONIC_PUSHFQ, {});
        a_.ins(ZYDIS_MNEMONIC_MOV, {R(s2d), R(gpr(static_cast<unsigned>(gprIndex(s1)), 4))});
        a_.ins(ZYDIS_MNEMONIC_AND, {R(s2d), I(static_cast<int64_t>(kTargetEntries - 1))});
        a_.ins(ZYDIS_MNEMONIC_SHL, {R(s2d), I(4)});
        a_.ins(ZYDIS_MNEMONIC_LEA, {R(s3), M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(field(ctx_.targets.data())), 8)});
        a_.ins(ZYDIS_MNEMONIC_ADD, {R(s2), R(s3)});
        a_.ins(ZYDIS_MNEMONIC_CMP, {R(s1), M(s2, 0, 8)});
        const std::size_t miss = a_.jcc32(0x5);
        a_.ins(ZYDIS_MNEMONIC_MOV, {R(s1), M(s2, 8, 8)});
        a_.storeRip(field(&ctx_.targetJump), s1);
        a_.ins(ZYDIS_MNEMONIC_POPFQ, {});
        restoreScratch();
        a_.ins(ZYDIS_MNEMONIC_JMP, {M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(field(&ctx_.targetJump)), 8)});
        a_.bind(miss);
        a_.ins(ZYDIS_MNEMONIC_POPFQ, {});
        for (auto [r, slot] : spilled) a_.loadRip(r, field(&ctx_.spill[slot]));
        exitDynamic(completed);
    }

    // div / idiv: the cases that fault (#DE) are left to the interpreter, which
    // raises the precise fault: zero divisor, unsigned quotient overflow, and
    // for idiv a dividend that is not the sign extension of RAX or a divisor
    // of -1 (with a sign-extended dividend, the only overflows). The flags are
    // kept around the division, as in the interpreter (they are undefined on
    // the processor).
    void division(const Decoded& x, uint32_t index) {
        const unsigned n = x.d.operand_width / 8;
        const bool sign = x.d.mnemonic == ZYDIS_MNEMONIC_IDIV;
        const ZydisDecodedOperand& o = x.ops[0];
        ZydisRegister divisor = o.reg.value;
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const bool rsp = (usedRegisters(x) & (1U << kRsp)) != 0;
            const ZydisRegister sr = rsp ? scratch() : ZYDIS_REGISTER_NONE;
            if (rsp) a_.loadRip(sr, field(&ctx_.rsp));
            const ZydisRegister s1 = scratch(), s2 = scratch(), s3 = scratch();
            effectiveAddress(x, o, s1, sr, s2);
            translate(s1, s2, s3, n, false, false, true, x.address, index);
            divisor = gpr(static_cast<unsigned>(gprIndex(s2)), n);
            a_.ins(ZYDIS_MNEMONIC_MOV, {R(divisor), M(s1, 0, n)});
        }
        const ZydisRegister t = sign ? gpr(static_cast<unsigned>(gprIndex(scratch())), n) : ZYDIS_REGISTER_NONE;
        const ZydisRegister rax = gpr(0, n), rdx = gpr(2, n);
        a_.ins(ZYDIS_MNEMONIC_PUSHFQ, {});
        MissStub slow{{}, ZYDIS_REGISTER_NONE, spilled_, newExit(x.address, index, false, false)};
        a_.ins(ZYDIS_MNEMONIC_TEST, {R(divisor), R(divisor)});
        slow.branches.push_back(a_.jcc32(0x4));  // jz
        if (!sign) {
            a_.ins(ZYDIS_MNEMONIC_CMP, {R(rdx), R(divisor)});
            slow.branches.push_back(a_.jcc32(0x3));  // jae: quotient does not fit
        } else {
            a_.ins(ZYDIS_MNEMONIC_MOV, {R(t), R(rax)});
            a_.ins(ZYDIS_MNEMONIC_SAR, {R(t), I(static_cast<int64_t>(n * 8 - 1))});
            a_.ins(ZYDIS_MNEMONIC_CMP, {R(t), R(rdx)});
            slow.branches.push_back(a_.jcc32(0x5));  // jne: not a sign-extended dividend
            a_.ins(ZYDIS_MNEMONIC_CMP, {R(divisor), I(-1)});
            slow.branches.push_back(a_.jcc32(0x4));  // je
        }
        a_.ins(sign ? ZYDIS_MNEMONIC_IDIV : ZYDIS_MNEMONIC_DIV, {R(divisor)});
        a_.ins(ZYDIS_MNEMONIC_POPFQ, {});
        stubs_.push_back(std::move(slow));
        restoreScratch();
    }

    ZydisRegister scratch() {
        for (ZydisRegister r : kScratchOrder) {
            const int i = gprIndex(r);
            if (used_ & (1U << i)) continue;
            used_ |= 1U << i;
            const unsigned slot = static_cast<unsigned>(spilled_.size());
            a_.storeRip(field(&ctx_.spill[slot]), r);
            spilled_.emplace_back(r, slot);
            return r;
        }
        a_.ok = false;
        return ZYDIS_REGISTER_RAX;
    }
    void restoreScratch() {
        for (auto [r, slot] : spilled_) a_.loadRip(r, field(&ctx_.spill[slot]));
        spilled_.clear();
    }

    static uint32_t usedRegisters(const Decoded& x) {
        uint32_t u = 0;
        for (unsigned i = 0; i < x.d.operand_count; ++i) {
            const ZydisDecodedOperand& o = x.ops[i];
            if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                if (const int g = gprIndex(o.reg.value); g >= 0) u |= 1U << g;
            } else if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                if (const int g = gprIndex(o.mem.base); g >= 0) u |= 1U << g;
                if (const int g = gprIndex(o.mem.index); g >= 0) u |= 1U << g;
            }
        }
        return u;
    }

    // Guest effective address of `m` into `dst` (rsp mapped to `rsp`).
    void effectiveAddress(const Decoded& x, const ZydisDecodedOperand& m, ZydisRegister dst, ZydisRegister rsp,
                          ZydisRegister tmp) {
        auto map = [&](ZydisRegister r) { return gprIndex(r) == static_cast<int>(kRsp) ? rsp : r; };
        if (m.mem.base == ZYDIS_REGISTER_RIP) {
            a_.movImm(dst, x.address + x.d.length + static_cast<uint64_t>(m.mem.disp.value));
        } else if (m.mem.base == ZYDIS_REGISTER_NONE && m.mem.index == ZYDIS_REGISTER_NONE) {
            a_.movImm(dst, static_cast<uint64_t>(m.mem.disp.value));
        } else if (m.mem.base == ZYDIS_REGISTER_NONE) {
            a_.ins(ZYDIS_MNEMONIC_LEA, {R(dst), M(ZYDIS_REGISTER_NONE, m.mem.disp.value, 8, map(m.mem.index), m.mem.scale)});
        } else {
            a_.lea(dst, map(m.mem.base), m.mem.disp.value, map(m.mem.index), m.mem.scale);
        }
        if (m.mem.segment == ZYDIS_REGISTER_FS || m.mem.segment == ZYDIS_REGISTER_GS) {
            a_.loadRip(tmp, field(m.mem.segment == ZYDIS_REGISTER_FS ? &ctx_.fsBase : &ctx_.gsBase));
            a_.lea(dst, dst, 0, tmp, 1);
        }
    }

    // Guest address in `s1` -> host address in `s1` through the TLB; leaves
    // the translated code at instruction `index` on a miss.
    // `aligned`: a misaligned address also leaves (split lock, aligned vector move).
    void translate(ZydisRegister s1, ZydisRegister s2, ZydisRegister s3, unsigned size, bool write, bool aligned,
                   bool flagsLive, uint64_t rip, uint32_t index) {
        a_.ins(ZYDIS_MNEMONIC_PUSHFQ, {});
        const ZydisRegister s2d = gpr(static_cast<unsigned>(gprIndex(s2)), 4);
        const ZydisRegister s2b = gpr(static_cast<unsigned>(gprIndex(s2)), 1);
        a_.ins(ZYDIS_MNEMONIC_MOV, {R(s2), R(s1)});
        a_.ins(ZYDIS_MNEMONIC_SHR, {R(s2), I(12)});
        a_.ins(ZYDIS_MNEMONIC_MOVZX, {R(s2d), R(s2b)});
        a_.ins(ZYDIS_MNEMONIC_SHL, {R(s2d), I(4)});
        a_.ins(ZYDIS_MNEMONIC_LEA, {R(s3), M(ZYDIS_REGISTER_RIP, static_cast<int64_t>(field(write ? ctx_.write.data() : ctx_.read.data())), 8)});
        a_.ins(ZYDIS_MNEMONIC_ADD, {R(s2), R(s3)});
        a_.lea(s3, s1, static_cast<int64_t>(size) - 1);
        a_.ins(ZYDIS_MNEMONIC_SHR, {R(s3), I(12)});
        a_.ins(ZYDIS_MNEMONIC_CMP, {R(s3), M(s2, 0, 8)});
        MissStub stub{{a_.jcc32(0x5)}, s1, spilled_, newExit(rip, index, false, true)};
        if (aligned && size > 1) {
            a_.ins(ZYDIS_MNEMONIC_TEST, {R(gpr(static_cast<unsigned>(gprIndex(s1)), 1)), I(static_cast<int64_t>(size - 1))});
            stub.branches.push_back(a_.jcc32(0x5));
        }
        stubs_.push_back(std::move(stub));
        a_.ins(ZYDIS_MNEMONIC_ADD, {R(s1), M(s2, 8, 8)});
        if (flagsLive) {
            a_.ins(ZYDIS_MNEMONIC_POPFQ, {});
        } else {
            a_.lea(ZYDIS_REGISTER_RSP, ZYDIS_REGISTER_RSP, 8);
        }
    }

    // Pushes the 64-bit value of `value` (a register that is not a scratch) or of `imm`.
    void push(const Decoded& x, uint32_t index, ZydisRegister value, bool isImm, int64_t imm, bool flagsLive) {
        const ZydisRegister s1 = scratch(), s2 = scratch(), s3 = scratch();
        a_.loadRip(s1, field(&ctx_.rsp));
        a_.lea(s1, s1, -8);
        translate(s1, s2, s3, 8, true, false, flagsLive, x.address, index);
        if (isImm && imm >= INT32_MIN && imm <= INT32_MAX) {
            a_.ins(ZYDIS_MNEMONIC_MOV, {M(s1, 0, 8), I(imm)});
        } else if (isImm) {
            a_.movImm(s2, static_cast<uint64_t>(imm));
            a_.ins(ZYDIS_MNEMONIC_MOV, {M(s1, 0, 8), R(s2)});
        } else {
            a_.ins(ZYDIS_MNEMONIC_MOV, {M(s1, 0, 8), R(value)});
        }
        a_.loadRip(s2, field(&ctx_.rsp));
        a_.lea(s2, s2, -8);
        a_.storeRip(field(&ctx_.rsp), s2);
    }

    // Loads the qword at guest RSP into `dst` and adds 8 + extra to RSP.
    void pop(const Decoded& x, uint32_t index, ZydisRegister dst, int64_t extra, bool flagsLive) {
        const ZydisRegister s1 = scratch(), s2 = scratch(), s3 = scratch();
        a_.loadRip(s1, field(&ctx_.rsp));
        translate(s1, s2, s3, 8, false, false, flagsLive, x.address, index);
        if (dst == ZYDIS_REGISTER_NONE) {  // return address -> next RIP
            a_.ins(ZYDIS_MNEMONIC_MOV, {R(s1), M(s1, 0, 8)});
            a_.storeRip(field(&ctx_.nextRip), s1);
        } else {
            a_.ins(ZYDIS_MNEMONIC_MOV, {R(dst), M(s1, 0, 8)});
        }
        a_.loadRip(s2, field(&ctx_.rsp));
        a_.lea(s2, s2, 8 + extra);
        a_.storeRip(field(&ctx_.rsp), s2);
    }

    // Loads the 64-bit branch target operand (register or memory) into ctx.nextRip.
    void dynamicTarget(const Decoded& x, uint32_t index, bool flagsLive) {
        const ZydisDecodedOperand& o = x.ops[0];
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            a_.storeRip(field(&ctx_.nextRip), o.reg.value);
            return;
        }
        const bool rsp = (usedRegisters(x) & (1U << kRsp)) != 0;
        const ZydisRegister sr = rsp ? scratch() : ZYDIS_REGISTER_NONE;
        if (rsp) a_.loadRip(sr, field(&ctx_.rsp));
        const ZydisRegister s1 = scratch(), s2 = scratch(), s3 = scratch();
        effectiveAddress(x, o, s1, sr, s2);
        translate(s1, s2, s3, 8, false, false, flagsLive, x.address, index);
        a_.ins(ZYDIS_MNEMONIC_MOV, {R(s1), M(s1, 0, 8)});
        a_.storeRip(field(&ctx_.nextRip), s1);
        restoreScratch();
    }

    void emit(const Decoded& x, uint32_t index) {
        used_ = usedRegisters(x) | (1U << kRsp);  // RSP is never a scratch register
        spilled_.clear();
        const bool live = x.flagsLiveIn != 0;
        const uint64_t next = x.address + x.d.length;
        switch (x.kind) {
            case Kind::Nop: return;
            case Kind::Generic: generic(x, index, live); return;
            case Kind::Div: division(x, index); return;
            case Kind::Lea: lea(x); return;
            case Kind::Push: {
                const ZydisDecodedOperand& o = x.ops[0];
                if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    push(x, index, ZYDIS_REGISTER_NONE, true, o.imm.value.s, live);
                } else {
                    push(x, index, o.reg.value, false, 0, live);
                }
                restoreScratch();
                return;
            }
            case Kind::Pop:
                pop(x, index, x.ops[0].reg.value, 0, live);
                restoreScratch();
                return;
            case Kind::Leave: {  // mov rsp, rbp ; pop rbp (nothing changes before the load succeeded)
                used_ |= 1U << 5;
                const ZydisRegister s1 = scratch(), s2 = scratch(), s3 = scratch();
                a_.ins(ZYDIS_MNEMONIC_MOV, {R(s1), R(ZYDIS_REGISTER_RBP)});
                translate(s1, s2, s3, 8, false, false, live, x.address, index);
                a_.lea(s2, ZYDIS_REGISTER_RBP, 8);
                a_.storeRip(field(&ctx_.rsp), s2);
                a_.ins(ZYDIS_MNEMONIC_MOV, {R(ZYDIS_REGISTER_RBP), M(s1, 0, 8)});
                restoreScratch();
                return;
            }
            case Kind::Ret: {
                const int64_t extra = x.d.operand_count_visible > 0 ? static_cast<int64_t>(x.ops[0].imm.value.u) : 0;
                pop(x, index, ZYDIS_REGISTER_NONE, extra, live);
                restoreScratch();
                dynamicJump(index + 1);
                return;
            }
            case Kind::Jmp:
                if (x.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    exitTo(next + x.ops[0].imm.value.u, index + 1);
                } else {
                    dynamicTarget(x, index, live);
                    dynamicJump(index + 1);
                }
                return;
            case Kind::Call: {
                const bool relative = x.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
                // The target is read before the return address is pushed (call [rsp+8] semantics).
                if (!relative) dynamicTarget(x, index, true);
                used_ = usedRegisters(x) | (1U << kRsp);
                spilled_.clear();
                const ZydisRegister s1 = scratch();
                a_.movImm(s1, next);
                push(x, index, s1, false, 0, true);
                restoreScratch();
                if (relative) {
                    exitTo(next + x.ops[0].imm.value.u, index + 1);
                } else {
                    dynamicJump(index + 1);
                }
                return;
            }
            case Kind::Jcc: {
                const std::size_t taken = a_.jcc32(static_cast<uint8_t>(conditionCode(x.d.mnemonic)));
                exitTo(next, index + 1);
                a_.bind(taken);
                exitTo(next + x.ops[0].imm.value.u, index + 1);
                return;
            }
        }
    }

    void lea(const Decoded& x) {
        const ZydisDecodedOperand& m = x.ops[1];
        const ZydisRegister dst = x.ops[0].reg.value;
        const unsigned width = widthBytes(dst);
        const int di = gprIndex(dst);
        const bool rsp = (usedRegisters(x) & (1U << kRsp)) != 0;
        const ZydisRegister sr = rsp ? scratch() : ZYDIS_REGISTER_NONE;
        if (rsp) a_.loadRip(sr, field(&ctx_.rsp));
        const ZydisRegister d = di == static_cast<int>(kRsp) ? gpr(static_cast<unsigned>(gprIndex(sr)), width) : dst;
        if (m.mem.base == ZYDIS_REGISTER_RIP) {
            const uint64_t v = x.address + x.d.length + static_cast<uint64_t>(m.mem.disp.value);
            a_.movImm(d, width == 4 ? (v & 0xFFFFFFFFULL) : v);
        } else {
            ZydisEncoderRequest r{};
            if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(&x.d, x.ops.data(), x.d.operand_count_visible, &r))) {
                a_.ok = false;
                return;
            }
            r.operands[0].reg.value = d;
            auto map = [&](ZydisRegister g) { return gprIndex(g) == static_cast<int>(kRsp) ? sr : g; };
            r.operands[1].mem.base = map(r.operands[1].mem.base);
            r.operands[1].mem.index = map(r.operands[1].mem.index);
            r.prefixes &= ~ZYDIS_ATTRIB_HAS_SEGMENT;
            a_.encode(r, false);
        }
        if (di == static_cast<int>(kRsp)) a_.storeRip(field(&ctx_.rsp), sr);
        restoreScratch();
    }

    void generic(const Decoded& x, uint32_t index, bool flagsLive) {
        const ZydisDecodedOperand* m = visibleMemory(x);
        const bool rsp = (usedRegisters(x) & (1U << kRsp)) != 0;
        if (!m && !rsp) {  // identity mapping: the original bytes are valid host code
            a_.raw(x.bytes.data(), x.d.length);
            return;
        }
        const ZydisRegister sr = rsp ? scratch() : ZYDIS_REGISTER_NONE;
        if (rsp) a_.loadRip(sr, field(&ctx_.rsp));
        ZydisRegister s1 = ZYDIS_REGISTER_NONE;
        if (m) {
            s1 = scratch();
            const ZydisRegister s2 = scratch(), s3 = scratch();
            effectiveAddress(x, *m, s1, sr, s2);
            const bool write = (m->actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
            const bool aligned = (x.d.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0 || x.d.mnemonic == ZYDIS_MNEMONIC_XCHG ||
                                 alignedVectorMove(x.d.mnemonic);
            translate(s1, s2, s3, m->size / 8, write, aligned, flagsLive, x.address, index);
        }
        ZydisEncoderRequest r{};
        if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(&x.d, x.ops.data(), x.d.operand_count_visible, &r))) {
            a_.ok = false;
            return;
        }
        bool writesRsp = false;
        for (unsigned i = 0; i < r.operand_count; ++i) {
            ZydisEncoderOperand& o = r.operands[i];
            if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                o.mem.base = s1;
                o.mem.index = ZYDIS_REGISTER_NONE;
                o.mem.scale = 0;
                o.mem.displacement = 0;
            } else if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && gprIndex(o.reg.value) == static_cast<int>(kRsp)) {
                o.reg.value = gpr(static_cast<unsigned>(gprIndex(sr)), widthBytes(o.reg.value));
                if (x.ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) writesRsp = true;
            }
        }
        r.prefixes &= ~ZYDIS_ATTRIB_HAS_SEGMENT;
        a_.encode(r, false);
        if (writesRsp) a_.storeRip(field(&ctx_.rsp), sr);
        restoreScratch();
    }
};

}  // namespace

// ---------------------------------------------------------------------------
Engine::Engine(emu::GuestMemory& memory) : impl_(std::make_unique<Impl>(memory)) {}
Engine::~Engine() = default;

bool Engine::ready() const { return impl_->ctx != nullptr; }
const Stats& Engine::stats() const { return impl_->stats; }

const Block* Engine::translate(uint64_t address, unsigned maxInstructions, bool& cacheFull) {
    cacheFull = false;
    Impl& e = *impl_;
    if (!e.ctx) return nullptr;
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<Decoded> insns;
    uint64_t a = address;
    bool ended = false;
    while (insns.size() < maxInstructions) {
        Decoded x;
        std::size_t got = 0;
        while (got < x.bytes.size() && e.mem.peek(a + got, std::span<uint8_t>(x.bytes.data() + got, 1))) ++got;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&e.decoder, x.bytes.data(), got, &x.d, x.ops.data()))) break;
        x.address = a;
        if (!classify(x, e.host)) break;
        a += x.d.length;
        insns.push_back(x);
        if (endsBlock(insns.back().kind)) {
            ended = true;
            break;
        }
    }
    if (insns.empty()) {
        ++e.stats.rejected;
        return nullptr;
    }
    // Flag liveness (backwards): flags may be read after the block.
    uint64_t live = kStatus;
    for (std::size_t i = insns.size(); i-- > 0;) {
        const ZydisAccessedFlags* f = insns[i].d.cpu_flags;
        if (f) {
            uint64_t written = (f->modified | f->set_0 | f->set_1 | f->undefined) & kStatus;
            // A shift or rotate by a count of 0 leaves every flag unchanged:
            // it never ends the liveness of the flags before it.
            switch (insns[i].d.mnemonic) {
                case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: case ZYDIS_MNEMONIC_ROL:
                case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: written = 0; break;
                // Undefined after a division: the interpreter keeps them, and so does the translation.
                case ZYDIS_MNEMONIC_DIV: case ZYDIS_MNEMONIC_IDIV: written = 0; break;
                default: break;
            }
            live = (live & ~written) | (f->tested & kStatus);
        }
        insns[i].flagsLiveIn = live;
    }
    auto block = std::make_unique<Block>();
    block->count = static_cast<uint32_t>(insns.size());
    block->address = address;
    const std::size_t firstExit = e.exits.size();
    Translator t(e, *block, e.at(e.code + e.codeUsed));
    if (!t.emitBlock(insns, !ended)) {
        e.exits.resize(firstExit);
        ++e.stats.rejected;
        return nullptr;
    }
    const void* p = e.commit(t.assembler());
    if (!p) {
        e.exits.resize(firstExit);
        cacheFull = true;
        return nullptr;
    }
    block->code = static_cast<const uint8_t*>(p);
    e.byAddress[address] = block.get();
    e.ctx->targets[address & (kTargetEntries - 1)] = TlbEntry{address, e.at(block->code)};
    e.stats.codeBytes += t.assembler().bytes.size();
    ++e.stats.blocks;
    e.stats.instructions += block->count;
    e.stats.compileSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    e.blocks.push_back(std::move(block));
    return e.blocks.back().get();
}

ExitInfo Engine::execute(const Block& block, CpuState& state, uint64_t budget) {
    Impl& e = *impl_;
    Context& c = *e.ctx;
    constexpr uint64_t kKept = kStatus | flags::DF;
    c.rsp = state.gpr[kRsp];
    c.fsBase = state.fsBase;
    c.gsBase = state.gsBase;
    c.flags = (state.rflags & kKept) | 0x202;
    c.budget = budget;
    using EnterFn = void (*)(CpuState*, const void*);
    reinterpret_cast<EnterFn>(e.enterAddress)(&state, block.code);
    state.gpr[kRsp] = c.rsp;
    state.rflags = (state.rflags & ~kKept) | (c.flags & kKept);
    Exit& x = e.exits[c.exitId];
    state.rip = x.dynamic ? c.nextRip : x.rip;
    const uint64_t executed = budget - c.budget - x.refund;
    ++e.stats.entries;
    e.stats.executed += executed;
    if (x.miss) ++e.stats.misses;
    if (x.linkable && !x.linked) e.link(x);
    if (x.dynamic) {  // target table entry taken by another address meanwhile
        if (const auto it = e.byAddress.find(state.rip); it != e.byAddress.end()) {
            c.targets[state.rip & (kTargetEntries - 1)] = TlbEntry{state.rip, e.at(it->second->code)};
        }
    }
    return ExitInfo{executed, x.block, x.completed, x.miss};
}

void Engine::fillTlb() {
    Impl& e = *impl_;
    const uint64_t address = e.ctx->missAddress;
    if (address >= emu::GuestMemory::kAddressSpaceSize) return;
    const uint64_t page = address >> emu::GuestMemory::kPageBits;
    const uint64_t pageAddress = page << emu::GuestMemory::kPageBits;
    uint8_t* host = e.mem.hostPointer(pageAddress, emu::GuestMemory::kPageSize);
    if (!host) return;  // MMIO or unmapped: always served by the interpreter
    const uint8_t perms = e.mem.permissionsAt(pageAddress);
    const TlbEntry entry{page, reinterpret_cast<uint64_t>(host) - pageAddress};
    const std::size_t i = page & (kTlbEntries - 1);
    if (perms & emu::perm::Read) e.ctx->read[i] = entry;
    if ((perms & (emu::perm::Read | emu::perm::Write)) == (emu::perm::Read | emu::perm::Write)) e.ctx->write[i] = entry;
}

void Engine::flushTlb() {
    if (impl_->ctx) impl_->flushTlb();
}

void Engine::flush() {
    if (impl_->ctx) impl_->flush();
}

void Engine::syncGeneration(uint64_t generation) {
    if (generation == impl_->generation || !impl_->ctx) return;
    impl_->flushTlb();
    impl_->generation = generation;
}

#endif  // PS5V_JIT_HOST

}  // namespace ps5v::x86::jit
