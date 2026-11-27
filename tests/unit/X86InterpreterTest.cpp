#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include "loader/ElfLoader.h"
#include "x86/NativeRunner.h"
#include "x86/X86Disassembler.h"
#include "x86/X86Interpreter.h"
#include "x86/X86Program.h"

using namespace ps5v;
using namespace ps5v::x86;
namespace fs = std::filesystem;

namespace {

loader::ElfImage loadProgram(const std::string& name) {
    std::ifstream f(fs::path(PS5V_X86_DIR) / "bin" / (name + ".elf"), std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    auto r = loader::parseElf64(bytes);
    EXPECT_TRUE(r) << name;
    return r ? std::move(r).value() : loader::ElfImage{};
}

struct Expected {
    const char* program;
    const char* output;
    int64_t exitCode;
};

// Outputs derived from the sources (tests/x86/src) and confirmed by native execution.
const Expected kPrograms[] = {
    {"hello", "Bonjour depuis un programme x86-64 de test\n", 0},
    {"fibonacci", "0 1 1 2 3 5 8 13 21 34 55 89 144 233 377 610 987 1597 2584 4181 \n", 0},
    {"relocations", "carre (7) = 49\ndouble (7) = 14\nplus un (7) = 8\n", 71},
    {"simd", "16320\n", 0},
    {"benchmark",
     "nombres premiers <= 1000000 : 78498\nhachage xorshift : 6441201370623168\nproduit scalaire : 1572488\n", 0},
    // v0.7: outputs computed independently by scripts/x86-test-outputs.py (exact arithmetic in Python).
    {"vector",
     "produits de matrices : -4466\nproduit scalaire x4 : -207992\nxorshift 8 voies : 7147026958225068453\n"
     "quotients tronques : 374589401\n",
     0},
    {"calls",
     "fib(24) : 46368\nsomme des pgcd : 336784\npuissances modulaires : 1514509775246\ndivisions signees : 38374\n"
     "tri par pointeur de fonction : -8738970729915540135\nmachine a pile : 691816020003\n"
     "appels par table : 4945061276\n",
     0},
};

// A tiny guest: code page (RX unless writable) at 0x10000, data page at 0x20000.
constexpr uint64_t kCode = 0x10000, kData = 0x20000;

struct TinyGuest {
    emu::GuestMemory memory;
    X86Interpreter cpu{memory};
    std::string output;
    explicit TinyGuest(const std::vector<uint8_t>& code, uint8_t codePerms = emu::perm::RX) {
        memory.mapRam("code", kCode, 0x1000, emu::perm::RW);
        memory.poke(kCode, code);
        memory.setPermissions(kCode, 0x1000, codePerms);
        memory.mapRam("data", kData, 0x1000, emu::perm::RW);
        memory.mapRam("pile", 0x30000, 0x1000, emu::perm::RW);
        cpu.state().rip = kCode;
        cpu.state().gpr[reg::RSP] = 0x30800;
        cpu.setSyscallHandler([this](X86Interpreter& c) { handleTestAbiSyscall(c, output, {}); });
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// Programs: the success criterion of step 0.4
// ---------------------------------------------------------------------------
TEST(X86ProgramTest, EveryTestProgramPrintsExactlyItsExpectedOutput) {
    for (const Expected& e : kPrograms) {
        for (const char* kind : {"static", "pie"}) {
            const std::string name = std::string(e.program) + "-" + kind;
            auto run = runProgram(loadProgram(name));
            ASSERT_TRUE(run) << name << " : " << run.error();
            const ProgramRunResult& r = run.value();
            EXPECT_EQ(r.stop.reason, StopReason::Exited) << name << " : " << r.stop.message;
            EXPECT_EQ(r.stop.exitCode, e.exitCode) << name;
            EXPECT_EQ(r.output, e.output) << name;
            EXPECT_GT(r.instructions, 0U);
        }
    }
}

TEST(X86ProgramTest, NativeExecutionGivesTheSameResults) {
    if (const std::string why = nativeExecutionUnavailableReason(); !why.empty()) GTEST_SKIP() << why;
    for (const Expected& e : kPrograms) {
        for (const char* kind : {"static", "pie"}) {
            const std::string name = std::string(e.program) + "-" + kind;
            auto run = runNative(loadProgram(name));
            ASSERT_TRUE(run) << name << " : " << run.error();
            const NativeRunResult& r = run.value();
            EXPECT_EQ(r.stop.reason, StopReason::Exited) << name << " : " << r.stop.message;
            EXPECT_EQ(r.stop.exitCode, e.exitCode) << name;
            EXPECT_EQ(r.output, e.output) << name;
            EXPECT_GT(r.patchedSyscalls, 0U);
        }
    }
}

TEST(X86ProgramTest, IntegerResultsOfTheBenchmarkAreIndependentlyRecomputed) {
    // Same algorithms as tests/x86/src/benchmark.c, computed by the host compiler.
    std::vector<uint8_t> composite(1000001, 0);
    uint64_t primes = 0;
    for (uint64_t i = 2; i <= 1000000; ++i) {
        if (composite[i]) continue;
        ++primes;
        for (uint64_t j = i * i; j <= 1000000; j += i) composite[j] = 1;
    }
    uint64_t x = 0x9E3779B97F4A7C15ULL, acc = 0;
    for (uint64_t i = 0; i < 3000000; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        acc += (x * 0x2545F4914F6CDD1DULL) >> 32;  // wrapping 64-bit multiplication
    }
    EXPECT_EQ(primes, 78498U);
    EXPECT_EQ(acc, 6441201370623168ULL);
}

TEST(X86ProgramTest, FaultsAndEndlessLoopsAreReportedByBothEngines) {
    const loader::ElfImage fault = loadProgram("fault-static");
    auto i = runProgram(fault);
    ASSERT_TRUE(i);
    EXPECT_EQ(i.value().stop.reason, StopReason::Fault);
    EXPECT_EQ(i.value().output, "avant la faute\n");
    EXPECT_NE(i.value().stop.message.find("ecriture de 8 octet(s) a 0x00000010"), std::string::npos)
        << i.value().stop.message;

    ProgramRunOptions budget;
    budget.maxInstructions = 200000;
    auto spin = runProgram(loadProgram("spin-pie"), budget);
    ASSERT_TRUE(spin);
    EXPECT_EQ(spin.value().stop.reason, StopReason::InstructionLimit);
    EXPECT_EQ(spin.value().instructions, 200000U);
    EXPECT_EQ(spin.value().output, "boucle infinie\n");

    if (const std::string why = nativeExecutionUnavailableReason(); !why.empty()) GTEST_SKIP() << why;
    auto n = runNative(fault);
    ASSERT_TRUE(n) << n.error();
    EXPECT_EQ(n.value().stop.reason, StopReason::Fault);
    EXPECT_EQ(n.value().output, "avant la faute\n");
    EXPECT_EQ(n.value().stop.address, i.value().stop.address) << "same faulting instruction";
    EXPECT_NE(n.value().stop.message.find("0x10)"), std::string::npos) << n.value().stop.message;

    NativeRunOptions shortDelay;
    shortDelay.timeoutSeconds = 0.3;
    auto ns = runNative(loadProgram("spin-static"), shortDelay);
    ASSERT_TRUE(ns) << ns.error();
    EXPECT_EQ(ns.value().stop.reason, StopReason::InstructionLimit);
    EXPECT_NE(ns.value().stop.message.find("delai"), std::string::npos);
    EXPECT_EQ(ns.value().output, "boucle infinie\n");
}

TEST(X86ProgramTest, PositionIndependentProgramsRunAbove4GiB) {
    auto run = runProgram(loadProgram("relocations-pie"));
    ASSERT_TRUE(run);
    EXPECT_EQ(run.value().base, loader::kDefaultPieBase);
    EXPECT_GE(run.value().entry, 1ULL << 32);
    EXPECT_GT(run.value().blocks, 0U);
}

// ---------------------------------------------------------------------------
// Explicit errors instead of approximations
// ---------------------------------------------------------------------------
TEST(X86InterpreterTest, UnsupportedInstructionsStopWithAnExplicitMessage) {
    struct Case {
        std::vector<uint8_t> code;
        const char* expect;
    };
    const Case cases[] = {
        {{0x0F, 0xA2}, "cpuid"},                                                 // outside the subset
        {{0x0F, 0x58, 0xC1}, "addps"},                                           // legacy SSE (not VEX)
        {{0x62, 0xF1, 0x74, 0x48, 0x58, 0xC2}, "EVEX"},                          // AVX-512
        {{0xD9, 0xEE}, "fldz"},                                                  // x87
        {{0xF3, 0x48, 0xAB}, "stosq"},                                           // string instruction
        {{0x48, 0x31, 0xC0, 0x0F, 0x31}, "rdtsc"},                               // after a supported one
    };
    for (const Case& c : cases) {
        TinyGuest g(c.code);
        const StopInfo st = g.cpu.run(100);
        EXPECT_EQ(st.reason, StopReason::Unsupported) << st.message;
        EXPECT_NE(st.message.find(c.expect), std::string::npos) << st.message;
        EXPECT_NE(st.message.find("0x1"), std::string::npos) << st.message;  // address shown
        EXPECT_NE(st.message.find("non prise en charge"), std::string::npos) << st.message;
    }
    // The supported instruction before rdtsc did execute; RIP points at rdtsc.
    TinyGuest g({0x48, 0x31, 0xC0, 0x0F, 0x31});
    g.cpu.state().gpr[reg::RAX] = 42;
    const StopInfo st = g.cpu.run(100);
    EXPECT_EQ(g.cpu.state().gpr[reg::RAX], 0U);
    EXPECT_EQ(st.address, kCode + 3);
    EXPECT_EQ(g.cpu.state().rip, kCode + 3);
}

TEST(X86InterpreterTest, FaultsArePreciseAndDescribed) {
    struct Case {
        std::vector<uint8_t> code;
        const char* expect;
    };
    const Case cases[] = {
        {{0x48, 0x8B, 0x04, 0x25, 0, 0, 0, 0}, "faute memoire"},     // mov rax, [0]
        {{0x48, 0x89, 0x05, 0xF9, 0xFF, 0xFF, 0xFF}, "faute memoire"},  // mov [rip-7], rax (code page)
        {{0x48, 0xF7, 0xF3}, "division par zero"},                  // div rbx with rbx = 0
        {{0xCC}, "int3"},
        {{0x06}, "#UD"},                                           // invalid in 64-bit mode
        {{0x0F, 0x0B}, "ud2"},
        {{0xF4}, "privilegiee"},                                   // hlt
        {{0xC5, 0xFC, 0x28, 0x46, 0x01}, "non alignee"},            // vmovaps ymm0, [rsi+1]
    };
    for (const Case& c : cases) {
        TinyGuest g(c.code);
        g.cpu.state().gpr[reg::RSI] = kData;
        g.cpu.state().gpr[reg::RAX] = 0x1234;
        const StopInfo st = g.cpu.run(100);
        EXPECT_EQ(st.reason, StopReason::Fault) << st.message;
        EXPECT_NE(st.message.find(c.expect), std::string::npos) << st.message;
        EXPECT_EQ(st.address, kCode);
        EXPECT_EQ(g.cpu.state().rip, kCode) << "RIP must point at the faulting instruction";
        EXPECT_EQ(g.cpu.state().gpr[reg::RAX], 0x1234U) << "no partial update";
    }
}

TEST(X86InterpreterTest, FsAndGsSegmentBasesAreApplied) {
    // mov rax, fs:[8] ; mov rbx, gs:[rcx+16] ; mov fs:[0], rbx
    TinyGuest g({0x64, 0x48, 0x8B, 0x04, 0x25, 0x08, 0, 0, 0, 0x65, 0x48, 0x8B, 0x59, 0x10, 0x64, 0x48, 0x89, 0x1C,
                 0x25, 0, 0, 0, 0});
    const uint64_t a = 0x1122334455667788ULL, b = 0x99;
    g.memory.poke(kData + 8, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&a), 8));
    g.memory.poke(kData + 0x120, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&b), 8));
    g.cpu.state().fsBase = kData;
    g.cpu.state().gsBase = kData + 0x100;
    g.cpu.state().gpr[reg::RCX] = 0x10;
    g.cpu.run(3);
    EXPECT_EQ(g.cpu.state().gpr[reg::RAX], a);
    EXPECT_EQ(g.cpu.state().gpr[reg::RBX], b);
    uint64_t stored = 0;
    ASSERT_TRUE(g.memory.read(kData, stored));
    EXPECT_EQ(stored, b);
}

TEST(X86InterpreterTest, JumpingToDataIsAFetchFault) {
    // jmp rsi, with RSI pointing at the (non-executable) data page.
    TinyGuest g({0xFF, 0xE6});
    g.cpu.state().gpr[reg::RSI] = kData;
    const StopInfo st = g.cpu.run(10);
    EXPECT_EQ(st.reason, StopReason::Fault);
    EXPECT_EQ(st.address, kData);
    EXPECT_NE(st.message.find("faute memoire"), std::string::npos) << st.message;
}

TEST(X86InterpreterTest, SyscallsFollowTheTestAbi) {
    // mov edi, 'A' ; mov eax, 1 ; syscall ; mov edi, 7 ; xor eax, eax ; syscall
    TinyGuest g({0xBF, 0x41, 0, 0, 0, 0xB8, 0x01, 0, 0, 0, 0x0F, 0x05, 0xBF, 0x07, 0, 0, 0, 0x31, 0xC0, 0x0F, 0x05});
    const StopInfo st = g.cpu.run(100);
    EXPECT_EQ(st.reason, StopReason::Exited);
    EXPECT_EQ(st.exitCode, 7);
    EXPECT_EQ(g.output, "A");
    EXPECT_EQ(g.cpu.state().gpr[reg::RCX], kCode + 21) << "syscall stores the return address in RCX";

    // Unknown system call: explicit error.
    TinyGuest bad({0xB8, 0x63, 0, 0, 0, 0x0F, 0x05});  // mov eax, 99 ; syscall
    const StopInfo st2 = bad.cpu.run(100);
    EXPECT_EQ(st2.reason, StopReason::Fault);
    EXPECT_NE(st2.message.find("appel systeme 99 inconnu"), std::string::npos) << st2.message;
    EXPECT_EQ(st2.address, kCode + 5);
}

TEST(X86InterpreterTest, InstructionBudgetIsHonoured) {
    TinyGuest g({0xEB, 0xFE});  // jmp $
    const StopInfo st = g.cpu.run(1000);
    EXPECT_EQ(st.reason, StopReason::InstructionLimit);
    EXPECT_EQ(g.cpu.instructionsExecuted(), 1000U);
    EXPECT_EQ(g.cpu.state().rip, kCode);
}

TEST(X86InterpreterTest, WritableCodeIsNeverCachedAndReadOnlyCodeIsCached) {
    // mov eax, 1 ; mov edi, eax ; xor eax, eax ; syscall -> exit(1)
    const std::vector<uint8_t> code = {0xB8, 0x01, 0, 0, 0, 0x89, 0xC7, 0x31, 0xC0, 0x0F, 0x05};
    for (const bool writable : {true, false}) {
        TinyGuest g(code, writable ? emu::perm::RWX : emu::perm::RX);
        EXPECT_EQ(g.cpu.run(100).exitCode, 1);
        const uint8_t two = 2;
        g.memory.poke(kCode + 1, std::span<const uint8_t>(&two, 1));  // now mov eax, 2
        g.cpu.state().rip = kCode;
        const int64_t second = g.cpu.run(100).exitCode;
        if (writable) {
            EXPECT_EQ(second, 2) << "self-modifying code must see the new bytes";
            EXPECT_EQ(g.cpu.cachedBlocks(), 0U);
        } else {
            EXPECT_EQ(second, 1) << "read-only code is decoded once";
            g.cpu.flushCodeCache();
            g.cpu.state().rip = kCode;
            EXPECT_EQ(g.cpu.run(100).exitCode, 2);
        }
    }
}

TEST(X86InterpreterTest, StackAndControlFlowInstructions) {
    // Forms that the native harness cannot run (they move RSP or RIP), checked
    // against hand-computed results. Code at 0x10000, stack top 0x30800.
    const std::vector<uint8_t> code = {
        0x6A, 0xF6,                          // 00 push -10
        0x48, 0x8F, 0x06,                    // 02 pop qword ptr [rsi]        (data <- -10)
        0xE8, 0x0B, 0x00, 0x00, 0x00,        // 05 call 0x15
        0x48, 0x89, 0xC3,                    // 0a mov rbx, rax              (after return)
        0x48, 0x31, 0xC9,                    // 0d xor rcx, rcx
        0xE3, 0x01,                          // 10 jrcxz 0x13 (taken)
        0xCC,                                // 12 int3 (skipped)
        0xEB, 0x0E,                          // 13 jmp 0x23
        0x55,                                // 15 push rbp
        0x48, 0x89, 0xE5,                    // 16 mov rbp, rsp
        0x6A, 0x07,                          // 19 push 7
        0x58,                                // 1b pop rax
        0xC9,                                // 1c leave
        0xC2, 0x00, 0x00,                    // 1d ret 0
        0xCC, 0xCC, 0xCC,                    // 20 padding
        0x48, 0x83, 0xC1, 0x01,              // 23 add rcx, 1
        0xE3, 0x02,                          // 27 jrcxz (not taken)
        0xC5, 0xFC, 0x77,                    // 29 vzeroall
        0x0F, 0x0B,                          // 2c ud2: end
    };
    TinyGuest g(code);
    g.cpu.state().gpr[reg::RSI] = kData;
    g.cpu.state().gpr[reg::RBP] = 0x5555;
    g.cpu.state().ymm[5].bytes.fill(0xAB);
    const StopInfo st = g.cpu.run(100);
    EXPECT_EQ(st.reason, StopReason::Fault);
    EXPECT_EQ(st.address, kCode + 0x2C) << st.message;
    uint64_t stored = 0;
    ASSERT_TRUE(g.memory.read(kData, stored));
    EXPECT_EQ(stored, static_cast<uint64_t>(-10));
    EXPECT_EQ(g.cpu.state().gpr[reg::RBX], 7U);
    EXPECT_EQ(g.cpu.state().gpr[reg::RBP], 0x5555U) << "leave restored the frame pointer";
    EXPECT_EQ(g.cpu.state().gpr[reg::RSP], 0x30800U) << "balanced stack";
    EXPECT_EQ(g.cpu.state().gpr[reg::RCX], 1U);
    EXPECT_EQ(g.cpu.state().ymm[5].bytes[31], 0) << "vzeroall";
}

TEST(X86InterpreterTest, TraceKeepsTheLastInstructions) {
    TinyGuest g({0x90, 0x90, 0x90, 0xCC});
    g.cpu.setTraceDepth(2);
    g.cpu.run(10);
    const auto t = g.cpu.recentInstructions();
    ASSERT_EQ(t.size(), 2U);
    EXPECT_EQ(t[0], kCode + 2);
    EXPECT_EQ(t[1], kCode + 3);
}

// ---------------------------------------------------------------------------
// Differential test: every instruction of the subset against the host CPU
// ---------------------------------------------------------------------------
namespace {

enum class InputKind { Int, Float, Double, FloatNaN, DoubleNaN, DivU64, DivU32, DivS64, DivS32, CmpXchgMem, CmpXchgReg };
constexpr uint64_t kCf = flags::CF, kPf = flags::PF, kAf = flags::AF, kZf = flags::ZF, kSf = flags::SF, kOf = flags::OF;
constexpr uint64_t kAll = flags::Status, kLogic = kAll & ~kAf, kShiftN = kAll & ~kAf & ~kOf, kRot = kAll & ~kOf,
                   kMul = kCf | kOf, kNone = 0, kCnt = kCf | kZf, kAndn = kCf | kOf | kSf | kZf;

struct DiffCase {
    const char* text;
    std::array<uint8_t, 15> bytes;
    uint8_t length;
    uint64_t mask;
    InputKind kind;
};
const DiffCase kDiffCases[] = {
#include "X86DiffCases.inc"
};

// Layout shared with the native harness (offsets used by its machine code).
struct alignas(32) RegFile {
    uint64_t gpr[6];  // rax, rbx, rcx, rdx, rsi, rdi
    uint64_t flags;
    uint64_t pad;
    uint8_t ymm[4][32];
};
static_assert(offsetof(RegFile, flags) == 48 && offsetof(RegFile, ymm) == 64);
constexpr unsigned kGprOrder[6] = {reg::RAX, reg::RBX, reg::RCX, reg::RDX, reg::RSI, reg::RDI};

std::vector<uint8_t> nativeHarness(const DiffCase& c) {
    std::vector<uint8_t> code = {
#if defined(_WIN32)
        0x49, 0x89, 0xCB,  // mov r11, rcx
#else
        0x49, 0x89, 0xFB,  // mov r11, rdi
#endif
        0x53, 0x56, 0x57,                                            // push rbx, rsi, rdi
        0xC4, 0xC1, 0x7E, 0x6F, 0x43, 0x40,                          // vmovdqu ymm0, [r11+64]
        0xC4, 0xC1, 0x7E, 0x6F, 0x4B, 0x60,                          // vmovdqu ymm1, [r11+96]
        0xC4, 0xC1, 0x7E, 0x6F, 0x93, 0x80, 0x00, 0x00, 0x00,        // vmovdqu ymm2, [r11+128]
        0xC4, 0xC1, 0x7E, 0x6F, 0x9B, 0xA0, 0x00, 0x00, 0x00,        // vmovdqu ymm3, [r11+160]
        0x49, 0x8B, 0x03, 0x49, 0x8B, 0x5B, 0x08, 0x49, 0x8B, 0x4B, 0x10,  // mov rax/rbx/rcx
        0x49, 0x8B, 0x53, 0x18, 0x49, 0x8B, 0x73, 0x20, 0x49, 0x8B, 0x7B, 0x28,  // mov rdx/rsi/rdi
        0x41, 0xFF, 0x73, 0x30, 0x9D,                                // push [r11+48] ; popfq
    };
    code.insert(code.end(), c.bytes.begin(), c.bytes.begin() + c.length);
    const uint8_t epilogue[] = {
        0x9C, 0x41, 0x8F, 0x43, 0x30,                                // pushfq ; pop [r11+48]
        0x49, 0x89, 0x03, 0x49, 0x89, 0x5B, 0x08, 0x49, 0x89, 0x4B, 0x10,
        0x49, 0x89, 0x53, 0x18, 0x49, 0x89, 0x73, 0x20, 0x49, 0x89, 0x7B, 0x28,
        0xC4, 0xC1, 0x7E, 0x7F, 0x43, 0x40, 0xC4, 0xC1, 0x7E, 0x7F, 0x4B, 0x60,
        0xC4, 0xC1, 0x7E, 0x7F, 0x93, 0x80, 0x00, 0x00, 0x00, 0xC4, 0xC1, 0x7E, 0x7F, 0x9B, 0xA0, 0x00, 0x00, 0x00,
        0x5F, 0x5E, 0x5B,                                            // pop rdi, rsi, rbx
        0xC5, 0xF8, 0x77, 0xC3,                                      // vzeroupper ; ret
    };
    code.insert(code.end(), std::begin(epilogue), std::end(epilogue));
    return code;
}

struct Rng {
    uint64_t s;
    uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    uint64_t gpr() {
        static constexpr uint64_t special[] = {0, 1, ~0ULL, 0x7FFFFFFFFFFFFFFFULL, 0x8000000000000000ULL, 0xFFFFFFFFULL,
                                               0x80000000ULL, 0x7FFFFFFFULL, 0xFF, 0x80, 0x7F, 0xFFFF, 0x8000, 2, 63, 64};
        const uint64_t r = next();
        switch (r % 4) {
            case 0: return special[(r >> 8) % std::size(special)];
            case 1: return (r >> 8) % 70;
            default: return next();
        }
    }
    float f32(bool nan) {
        static constexpr float special[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 3.5f, -2.5f, 1e-40f, 2147483648.0f,
                                            -2147483648.0f, 9.3e18f, 1e10f, std::numeric_limits<float>::infinity(),
                                            -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::max()};
        const uint64_t r = next();
        if (nan && r % 16 == 0) return std::numeric_limits<float>::quiet_NaN();
        if (r % 4 == 0) return special[(r >> 8) % std::size(special)];
        const uint32_t bits = static_cast<uint32_t>(((r >> 8) & 0x807FFFFFULL) | ((100 + (r >> 40) % 60) << 23));
        float v;
        std::memcpy(&v, &bits, 4);
        return v;
    }
    double f64(bool nan) {
        static constexpr double special[] = {0.0, -0.0, 1.0, -1.0, 0.5, 3.5, -2.5, 1e-310, 2147483648.0, -2147483649.0,
                                             9.3e18, 1e300, std::numeric_limits<double>::infinity(),
                                             -std::numeric_limits<double>::infinity()};
        const uint64_t r = next();
        if (nan && r % 16 == 0) return std::numeric_limits<double>::quiet_NaN();
        if (r % 4 == 0) return special[(r >> 8) % std::size(special)];
        const uint64_t bits = (next() & 0x800FFFFFFFFFFFFFULL) | ((1000 + (r >> 40) % 60) << 52);
        double v;
        std::memcpy(&v, &bits, 8);
        return v;
    }
    void fill(uint8_t* p, std::size_t bytes, InputKind k) {
        const bool f = k == InputKind::Float || k == InputKind::FloatNaN;
        const bool d = k == InputKind::Double || k == InputKind::DoubleNaN;
        for (std::size_t i = 0; i < bytes;) {
            if (f) {
                const float v = f32(k == InputKind::FloatNaN);
                std::memcpy(p + i, &v, 4);
                i += 4;
            } else if (d) {
                const double v = f64(k == InputKind::DoubleNaN);
                std::memcpy(p + i, &v, 8);
                i += 8;
            } else {
                const uint64_t v = gpr();
                std::memcpy(p + i, &v, 8);
                i += 8;
            }
        }
    }
};

void makeInputs(Rng& rng, const DiffCase& c, RegFile& in, uint8_t (&buffer)[64]) {
    for (uint64_t& g : in.gpr) g = rng.gpr();
    in.flags = 0x202 | (rng.next() & flags::Status);
    for (auto& y : in.ymm) rng.fill(y, 32, c.kind);
    rng.fill(buffer, sizeof(buffer), c.kind);
    uint64_t& rax = in.gpr[0];
    uint64_t& rbx = in.gpr[1];
    uint64_t& rdx = in.gpr[3];
    switch (c.kind) {
        case InputKind::DivU64:
            if (rbx == 0) rbx = 3;
            rdx %= rbx;
            break;
        case InputKind::DivU32:
            if ((rbx & 0xFFFFFFFFULL) == 0) rbx |= 7;
            rdx = (rdx & ~0xFFFFFFFFULL) | ((rdx & 0xFFFFFFFFULL) % (rbx & 0xFFFFFFFFULL));
            break;
        case InputKind::DivS64:
            if (rbx == 0 || rbx == ~0ULL) rbx = 5;
            rdx = (rax >> 63) ? ~0ULL : 0;  // cqo
            break;
        case InputKind::DivS32:
            if ((rbx & 0xFFFFFFFFULL) == 0 || (rbx & 0xFFFFFFFFULL) == 0xFFFFFFFFULL) rbx = 5;
            rdx = (rax & 0x80000000ULL) ? 0xFFFFFFFFULL : 0;  // cdq
            break;
        case InputKind::CmpXchgMem:  // make the comparison succeed half of the time
            if (rng.next() & 1) std::memcpy(&rax, buffer, 8);
            break;
        case InputKind::CmpXchgReg:
            if (rng.next() & 1) rax = in.gpr[2];  // rcx
            break;
        default: break;
    }
}

std::string hexBytes(const uint8_t* p, std::size_t n) {
    std::string s;
    for (std::size_t i = 0; i < n; ++i) s += std::format("{:02x}", p[n - 1 - i]);
    return s;
}

}  // namespace

// Every case on the host CPU and in the emulator: the interpreter alone, or
// with the dynamic recompiler translating each instruction as its own block
// (translated = true; instructions it does not translate stay interpreted).
void differentialCampaign(bool translated) {
    // PS5V_DIFF_ITERATIONS=N for a longer campaign (default 300 inputs per instruction).
    int kIterations = 300;
    if (const char* env = std::getenv("PS5V_DIFF_ITERATIONS")) kIterations = std::max(1, std::atoi(env));
    std::size_t compared = 0, failedCases = 0, translatedCases = 0;
    uint64_t translatedRuns = 0;
    for (const DiffCase& c : kDiffCases) {
        ExecutableBuffer native(nativeHarness(c));
        ASSERT_TRUE(native.valid());
        const auto call = reinterpret_cast<void (*)(RegFile*)>(native.data());
        TinyGuest g(std::vector<uint8_t>(c.bytes.begin(), c.bytes.begin() + c.length));
        if (translated) {
            ASSERT_TRUE(g.cpu.setJit(JitOptions{true, 1, 1}));
        }
        Rng rng{0x2545F4914F6CDD1DULL ^ (static_cast<uint64_t>(c.length) << 32) ^ std::hash<std::string>{}(c.text)};
        int mismatches = 0;
        for (int it = 0; it < kIterations && mismatches == 0; ++it) {
            RegFile in{};
            alignas(64) uint8_t buffer[64];
            makeInputs(rng, c, in, buffer);
            // Native reference (RSI = host buffer).
            RegFile hw = in;
            alignas(64) uint8_t hwBuffer[64];
            std::memcpy(hwBuffer, buffer, 64);
            hw.gpr[4] = reinterpret_cast<uint64_t>(hwBuffer);
            call(&hw);
            // Interpreter (RSI = guest buffer).
            CpuState& st = g.cpu.state();
            st = CpuState{};
            for (int i = 0; i < 6; ++i) st.gpr[kGprOrder[i]] = in.gpr[i];
            st.gpr[reg::RSI] = kData;
            st.gpr[reg::RSP] = 0x30800;
            st.rflags = in.flags;
            for (std::size_t i = 0; i < 4; ++i) std::memcpy(st.ymm[i].bytes.data(), in.ymm[i], 32);
            st.rip = kCode;
            g.memory.poke(kData, std::span<const uint8_t>(buffer, 64));
            // One instruction (two for the "jcc ; or" sequences when the branch is not taken).
            StopInfo stop = g.cpu.run(1);
            if (stop.reason == StopReason::InstructionLimit && st.rip != kCode + c.length) stop = g.cpu.run(1);
            if (stop.reason != StopReason::InstructionLimit || st.rip != kCode + c.length) {
                ADD_FAILURE() << c.text << " : arret inattendu : " << stop.message;
                ++mismatches;
                break;
            }
            uint8_t emuBuffer[64];
            g.memory.peek(kData, emuBuffer);
            std::string diff;
            for (int i = 0; i < 6; ++i) {
                uint64_t a = st.gpr[kGprOrder[i]], b = hw.gpr[i];
                if (i == 4) {  // RSI: compare the offset into the buffer
                    a -= kData;
                    b -= reinterpret_cast<uint64_t>(hwBuffer);
                }
                if (a != b) diff += std::format(" gpr{}: emu {:#x} cpu {:#x};", i, a, b);
            }
            if ((st.rflags ^ hw.flags) & c.mask) {
                diff += std::format(" flags: emu {:#x} cpu {:#x} (masque {:#x});", st.rflags & c.mask, hw.flags & c.mask,
                                    c.mask);
            }
            for (std::size_t i = 0; i < 4; ++i) {
                if (std::memcmp(st.ymm[i].bytes.data(), hw.ymm[i], 32) != 0) {
                    diff += std::format(" ymm{}: emu {} cpu {};", i, hexBytes(st.ymm[i].bytes.data(), 32),
                                        hexBytes(hw.ymm[i], 32));
                }
            }
            if (std::memcmp(emuBuffer, hwBuffer, 64) != 0) diff += " memoire differente;";
            if (!diff.empty()) {
                ++mismatches;
                ADD_FAILURE() << c.text << " (iteration " << it << ") :" << diff << "\n  entrees : rax " << std::hex
                              << in.gpr[0] << " rbx " << in.gpr[1] << " rcx " << in.gpr[2] << " rdx " << in.gpr[3]
                              << " flags " << in.flags << " ymm1 " << hexBytes(in.ymm[1], 32) << " ymm2 "
                              << hexBytes(in.ymm[2], 32);
            }
            ++compared;
        }
        if (mismatches) ++failedCases;
        if (translated && g.cpu.jitStats().executed > 0) {
            ++translatedCases;
            translatedRuns += g.cpu.jitStats().executed;
        }
    }
    EXPECT_EQ(failedCases, 0U);
    std::cout << std::format("[ x86 ] {} instructions x {} entrees aleatoires comparees au processeur hote ({} executions)\n",
                             std::size(kDiffCases), kIterations, compared);
    if (translated) {
        std::cout << std::format("[ x86 ] code traduit : {} cas sur {} executes par le recompilateur ({} executions), "
                                 "les autres laisses a l'interpreteur\n",
                                 translatedCases, std::size(kDiffCases), translatedRuns);
        EXPECT_GT(translatedCases, std::size(kDiffCases) / 4) << "the recompiler must really be exercised";
    }
}

TEST(X86DifferentialTest, EveryInstructionOfTheSubsetMatchesTheHostCpu) {
    if (const std::string why = nativeExecutionUnavailableReason(); !why.empty()) GTEST_SKIP() << why;
    differentialCampaign(false);
}

TEST(X86DifferentialTest, TranslatedInstructionsMatchTheHostCpu) {
    if (const std::string why = nativeExecutionUnavailableReason(); !why.empty()) GTEST_SKIP() << why;
    if (const std::string why = jit::unavailableReason(); !why.empty()) GTEST_SKIP() << why;
    differentialCampaign(true);
}


TEST(X86DifferentialTest, EveryCaseDecodesToTheExpectedInstruction) {
    // Guards the generated table: Zydis must read the same instruction as llvm-mc wrote.
    for (const DiffCase& c : kDiffCases) {
        const auto ins = disassemble(std::span<const uint8_t>(c.bytes.data(), c.length), 0, 1);
        ASSERT_EQ(ins.size(), 1U) << c.text;
        EXPECT_TRUE(ins[0].valid) << c.text;
        const bool sequence = std::string(c.text).find(';') != std::string::npos;  // "jcc +4 ; or rdi, 1"
        EXPECT_EQ(ins[0].length, sequence ? 2 : c.length) << c.text;
        std::string expected = c.text;
        if (expected.rfind("lock ", 0) == 0) expected = expected.substr(5);  // prefix, not the mnemonic
        expected = expected.substr(0, expected.find(' '));
        if (expected == "movabs") expected = "mov";
        const std::string got = ins[0].mnemonic;
        const bool synonym = (expected[0] == 'c' || expected[0] == 's' || expected[0] == 'j') &&
                             got.substr(0, 1) == expected.substr(0, 1);
        EXPECT_TRUE(got == expected || synonym) << c.text << " decode en " << got;
    }
}

// ---------------------------------------------------------------------------
// Dynamic recompilation: regression test (v0.7). Byte registers r8b..r15b,
// sil, dil, bpl must count as used by the instruction, so that they are
// never taken as scratch registers of the memory translation (Zydis numbers
// byte registers differently from the hardware: R8B is its 12th).
// ---------------------------------------------------------------------------
TEST(X86JitTest, ByteRegistersKeepTheirHardwareNumber) {
    if (const std::string why = jit::unavailableReason(); !why.empty()) GTEST_SKIP() << why;
    const std::vector<uint8_t> code = {
        0x44, 0x88, 0x1e,              // mov byte ptr [rsi], r11b
        0x44, 0x88, 0x56, 0x01,        // mov byte ptr [rsi + 1], r10b
        0x44, 0x88, 0x4e, 0x02,        // mov byte ptr [rsi + 2], r9b
        0x44, 0x88, 0x46, 0x03,        // mov byte ptr [rsi + 3], r8b
        0x44, 0x88, 0x7e, 0x04,        // mov byte ptr [rsi + 4], r15b
        0x40, 0x88, 0x7e, 0x05,        // mov byte ptr [rsi + 5], dil
        0x40, 0x88, 0x6e, 0x06,        // mov byte ptr [rsi + 6], bpl
        0x44, 0x00, 0x66, 0x07,        // add byte ptr [rsi + 7], r12b
        0x44, 0x8a, 0x6e, 0x08,        // mov r13b, byte ptr [rsi + 8]
        0x44, 0x02, 0x76, 0x09,        // add r14b, byte ptr [rsi + 9]
        0x66, 0x44, 0x89, 0x5e, 0x0a,  // mov word ptr [rsi + 10], r11w
        0xff, 0xc9,                    // dec ecx
        0x75, 0xd0,                    // jne start (4 passes: the first one fills the TLB)
        0xf4,                          // hlt
    };
    struct Outcome {
        StopReason reason;
        std::array<uint64_t, 16> gpr;
        std::array<uint8_t, 16> data;
        uint64_t translated;
    };
    auto run = [&code](bool translated) {
        TinyGuest g(code);
        if (translated) {
            EXPECT_TRUE(g.cpu.setJit(JitOptions{true, 1, 64}));
        }
        CpuState& st = g.cpu.state();
        for (unsigned i = 0; i < 16; ++i) st.gpr[i] = (0x0101010101010101ULL * (i + 3)) ^ 0x0123456789ABCDEFULL;
        st.gpr[reg::RSI] = kData;
        st.gpr[reg::RSP] = 0x30800;
        st.gpr[reg::RCX] = 4;
        Outcome o{g.cpu.run(1000).reason, st.gpr, {}, g.cpu.jitStats().executed};
        g.memory.peek(kData, o.data);
        return o;
    };
    const Outcome a = run(false), b = run(true);
    EXPECT_EQ(a.reason, b.reason);
    EXPECT_EQ(a.gpr, b.gpr);
    EXPECT_EQ(a.data, b.data);
    EXPECT_GT(b.translated, 20U) << "the stores must run in translated code";
}

// Translated divisions (v0.7): the cases that fault are left to the
// interpreter (precise #DE, same message, same state) and the flags are kept,
// as in the interpreter. Each case runs with the interpreter alone, then with
// every block translated at its first execution; everything must match.
TEST(X86JitTest, TranslatedDivisionsMatchTheInterpreterIncludingFaults) {
    if (const std::string why = jit::unavailableReason(); !why.empty()) GTEST_SKIP() << why;
    struct Case {
        const char* what;
        std::vector<uint8_t> code;
        uint64_t rax, rdx, rbx;
    };
    const uint64_t kMin = 0x8000000000000000ULL;
    // Each code ends with hlt (f4); "loop" versions divide 3 times (dec ecx ; jnz).
    const std::vector<uint8_t> divRbx = {0x48, 0xf7, 0xf3, 0xf4}, idivRbx = {0x48, 0xf7, 0xfb, 0xf4};
    const Case cases[] = {
        {"div rbx", divRbx, 1000003, 0, 7},
        {"div rbx, diviseur nul", divRbx, 5, 0, 0},
        {"div rbx, quotient trop grand", divRbx, 5, 9, 3},
        {"idiv rbx", idivRbx, static_cast<uint64_t>(-1000003), ~0ULL, 7},
        {"idiv rbx, INT64_MIN / -1", idivRbx, kMin, ~0ULL, ~0ULL},
        {"idiv rbx, dividende non etendu (valide)", idivRbx, 5, 1, 3},
        {"idiv rbx, dividende non etendu (depassement)", idivRbx, 5, 0x7000000000000000ULL, 2},
        {"div ebx", {0xf7, 0xf3, 0xf4}, 0xFFFFFFFF12345678ULL, 0x00000000000000FFULL, 0x1000},
        {"idiv bx", {0x66, 0xf7, 0xfb, 0xf4}, 0xFFFFFFFFFFFF8001ULL, 0xFFFFFFFFFFFFFFFFULL, 0x7},
        {"div qword ptr [rsi] (x3)", {0x48, 0xf7, 0x36, 0xff, 0xc9, 0x75, 0xf9, 0xf4}, 99999999999ULL, 0, 0},
        {"div qword ptr [rsi], diviseur nul en memoire (x3)", {0x48, 0xf7, 0x36, 0xff, 0xc9, 0x75, 0xf9, 0xf4}, 5, 0, 0},
    };
    for (const Case& c : cases) {
        auto run = [&c](bool translated) {
            TinyGuest g(c.code);
            if (translated) {
                EXPECT_TRUE(g.cpu.setJit(JitOptions{true, 1, 64}));
            }
            CpuState& st = g.cpu.state();
            st.gpr[reg::RAX] = c.rax;
            st.gpr[reg::RDX] = c.rdx;
            st.gpr[reg::RBX] = c.rbx;
            st.gpr[reg::RCX] = 3;
            st.gpr[reg::RSI] = kData;
            st.rflags = 0x202 | flags::CF | flags::ZF | flags::OF;  // must survive the division
            const uint64_t divisor = std::string(c.what).find("nul") != std::string::npos ? 0 : 7;
            g.memory.poke(kData, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&divisor), 8));
            const StopInfo stop = g.cpu.run(100);
            return std::tuple{stop.reason, stop.message, stop.address, st.gpr, st.rflags, g.cpu.jitStats().executed};
        };
        const auto a = run(false), b = run(true);
        EXPECT_EQ(std::get<0>(a), std::get<0>(b)) << c.what;
        EXPECT_EQ(std::get<1>(a), std::get<1>(b)) << c.what;
        EXPECT_EQ(std::get<2>(a), std::get<2>(b)) << c.what;
        EXPECT_EQ(std::get<3>(a), std::get<3>(b)) << c.what;
        EXPECT_EQ(std::get<4>(a), std::get<4>(b)) << c.what;
        if (std::get<1>(a).find("#DE") == std::string::npos && std::string(c.what).find("non etendu") == std::string::npos) {
            EXPECT_GT(std::get<5>(b), 0U) << c.what << " : la division doit passer par le code traduit";
        }
    }
}
