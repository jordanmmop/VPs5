#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <format>
#include <set>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "emulator/system/QuantumRunner.h"
#include "gpu/CommandProcessor.h"
#include "gpu/VulkanGpu.h"
#include "loader/ElfLoader.h"
#include "x86/NativeRunner.h"
#include "x86/X86System.h"

using namespace ps5v;
using namespace ps5v::x86;
namespace fs = std::filesystem;

namespace {

loader::ElfImage load(const std::string& name) {
    std::ifstream f(fs::path(PS5V_X86_DIR) / "bin" / (name + ".elf"), std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    auto r = loader::parseElf64(bytes);
    EXPECT_TRUE(r) << name;
    return r ? std::move(r).value() : loader::ElfImage{};
}

SystemRunResult runOk(const std::string& name, unsigned cores, bool parallel, uint64_t quantum = 20000,
                      bool lockstep = false, bool jit = true) {
    SystemConfig cfg;
    cfg.cores = cores;
    cfg.parallel = parallel;
    cfg.quantum = quantum;
    cfg.lockstep = lockstep;
    cfg.jit.enabled = jit;
    auto r = runSystem(load(name), cfg);
    EXPECT_TRUE(r) << name << " : " << (r ? "" : r.error());
    return r ? std::move(r).value() : SystemRunResult{};
}

struct Expected {
    const char* program;
    const char* output;
};

// Outputs derived from tests/x86/src (and checked by hand / independent computation).
const Expected kPrograms[] = {
    {"heap",
     "somme des pages : 4310646276\noctets non nuls dans une page neuve : 0\nunmap : 0\nadresse reutilisee : 1\n"
     "unmap partiel refuse : 22\nmap de taille nulle refuse : 22\nmap trop grand refuse : 12\nprotect : 0\n"
     "valeur relue : 1234\nhorloge croissante : 1\n"},
    {"tls",
     "code de sortie du thread : 1105\ncode de sortie du thread : 1205\ncode de sortie du thread : 1305\n"
     "resultat : 1005001\nresultat : 1105002\nresultat : 1205003\nresultat : 1305004\n"
     "copie du thread principal : 1005\nrelue apres les autres threads : 1005\n"},
    {"threads",
     "compteur atomique : 160000\ncompteur sous mutex : 40000\nsomme des tranches : 3758080000\nmaximum : 7007\n"
     "codes de sortie : 828\n"},
    {"parallel", "total : 33554924768725\n"},
};

struct Configuration {
    unsigned cores;
    bool parallel;
    uint64_t quantum;
    bool lockstep = false;  // parallel only: v0.5 lock-step rounds instead of free-running cores
    bool jit = true;        // translated code (default); false: interpreter alone
};
const Configuration kConfigurations[] = {
    {1, false, 20000},         {4, false, 997},           {2, true, 20000},         {4, true, 100},
    {8, true, 5000},           {2, true, 20000, true},    {4, true, 997, true},     {1, false, 20000, false, false},
    {4, true, 100, false, false}, {4, true, 997, true, false}};

}  // namespace

TEST(X86SystemTest, ProgramsGiveTheExactOutputOnEveryConfiguration) {
    for (const Expected& e : kPrograms) {
        for (const char* kind : {"static", "pie"}) {
            for (const Configuration& c : kConfigurations) {
                // The heavy measurement program: parallel configurations only (test duration).
                if (std::string(e.program) == "parallel" && (!c.parallel || c.cores < 4)) continue;
                const std::string name = std::string(e.program) + "-" + kind;
                const SystemRunResult r = runOk(name, c.cores, c.parallel, c.quantum, c.lockstep, c.jit);
                EXPECT_EQ(r.stop.reason, StopReason::Exited)
                    << name << " (" << c.cores << " coeurs) : " << r.stop.message;
                EXPECT_EQ(r.stop.exitCode, 0) << name;
                EXPECT_EQ(r.output, e.output) << name << " (" << c.cores << " coeurs, parallele " << c.parallel
                                              << ", lockstep " << c.lockstep << ", jit " << c.jit << ")";
            }
        }
    }
}

TEST(X86SystemTest, SequentialModeIsDeterministic) {
    const SystemRunResult a = runOk("threads-pie", 4, false, 997);
    const SystemRunResult b = runOk("threads-pie", 4, false, 997);
    EXPECT_EQ(a.instructions, b.instructions);
    EXPECT_EQ(a.rounds, b.rounds);
    EXPECT_EQ(a.coreInstructions, b.coreInstructions);
    EXPECT_EQ(a.syscalls, b.syscalls);
    EXPECT_FALSE(a.parallel);
}

TEST(X86SystemTest, ThreadsAreSpreadOverTheCores) {
    // Lock-step rounds: every core gets a thread at each round by construction.
    // (With free-running cores, the share of each core depends on the host
    // scheduler, and the check failed on a loaded test machine.)
    const SystemRunResult r = runOk("parallel-static", 4, true, 20000, true, false);
    ASSERT_EQ(r.coreInstructions.size(), 4U);
    for (uint64_t n : r.coreInstructions) EXPECT_GT(n, r.instructions / 8) << "every core did a real share";
    EXPECT_TRUE(r.parallel);
    EXPECT_EQ(r.threads.size(), 9U);
    EXPECT_EQ(r.peakThreads, 9U);
    EXPECT_EQ(r.threads[0].state, "a appele exit");
    for (std::size_t i = 1; i < r.threads.size(); ++i) EXPECT_EQ(r.threads[i].state, "termine");
}

TEST(X86SystemTest, ThreadLocalStorageIsSetUpFromTheElf) {
    const SystemRunResult r = runOk("tls-static", 2, true);
    EXPECT_TRUE(r.tls);
    EXPECT_FALSE(runOk("hello-static", 1, false).tls);
}

// Sequential, lock-step parallel and free-running parallel modes.
struct Mode {
    const char* name;
    bool parallel;
    bool lockstep;
};
const Mode kModes[] = {{"sequentiel", false, false}, {"lockstep", true, true}, {"libre", true, false}};

TEST(X86SystemTest, DeadlockIsDetectedAndExplained) {
    for (const Mode& m : kModes) {
        const SystemRunResult r = runOk("deadlock-static", 2, m.parallel, 20000, m.lockstep);
        EXPECT_EQ(r.stop.reason, StopReason::Fault) << m.name;
        EXPECT_NE(r.stop.message.find("interblocage"), std::string::npos) << m.name << " : " << r.stop.message;
        EXPECT_NE(r.stop.message.find("le thread 1 attend la fin du thread 2"), std::string::npos) << r.stop.message;
        EXPECT_NE(r.stop.message.find("le thread 2 attend le futex"), std::string::npos) << r.stop.message;
        EXPECT_EQ(r.output, "attente du thread\n") << m.name;
    }
}

TEST(X86SystemTest, AFaultInASecondaryThreadStopsTheProcess) {
    for (const Mode& m : kModes) {
        const SystemRunResult r = runOk("threadfault-pie", 4, m.parallel, 20000, m.lockstep);
        EXPECT_EQ(r.stop.reason, StopReason::Fault) << m.name;
        EXPECT_EQ(r.stopThread, 2U) << m.name;
        EXPECT_EQ(r.stop.message.rfind("thread 2 : ", 0), 0U) << m.name << " : " << r.stop.message;
        EXPECT_NE(r.stop.message.find("a 0x00000020"), std::string::npos) << r.stop.message;
        ASSERT_GE(r.threads.size(), 2U);
        EXPECT_EQ(r.threads[1].state, "a provoque l'arret") << m.name;
    }
}

TEST(X86SystemTest, EveryErrorPathOfTheAbiReturnsItsCode) {
    for (const Mode& m : kModes) {
        const SystemRunResult r = runOk("syscalls-static", 2, m.parallel, 20000, m.lockstep);
        EXPECT_EQ(r.output,
                  "thread_id : 1\ncore_count >= 1 : 1\njoin de soi-meme : 35\njoin d'un thread inexistant : 3\n"
                  "futex_wait non aligne : 14\nfutex_wait valeur differente : 11\nfutex_wake sans attente : 0\n"
                  "set_fs_base hors espace : 22\nprotect hors region : 22\nmap droits invalides : 22\n"
                  "join d'un thread : 42\nsecond join du meme thread : 42\nappel inconnu :\n")
            << m.name;
        EXPECT_EQ(r.stop.reason, StopReason::Fault) << m.name;
        EXPECT_NE(r.stop.message.find("appel systeme 99 inconnu"), std::string::npos) << r.stop.message;
    }
}

TEST(X86SystemTest, InstructionBudgetIsExactWithSeveralCores) {
    for (const Mode& m : kModes) {
        SystemConfig cfg;
        cfg.cores = 4;
        cfg.parallel = m.parallel;
        cfg.lockstep = m.lockstep;
        cfg.maxInstructions = 123457;
        auto r = runSystem(load("parallel-pie"), cfg);
        ASSERT_TRUE(r) << m.name;
        EXPECT_EQ(r.value().stop.reason, StopReason::InstructionLimit) << m.name;
        EXPECT_EQ(r.value().instructions, 123457U) << m.name;
    }
}

// The profile accounts for what each mode really did (docs/x86-performance.md).
TEST(X86SystemTest, ProfileDescribesTheSchedulingOfEachMode) {
    const SystemRunResult lock = runOk("threads-static", 4, true, 20000, true);
    EXPECT_GT(lock.profile.rounds, 0U);
    EXPECT_GT(lock.profile.deferredCalls, 0U) << "lock-step: shared-state calls are handled between rounds";
    EXPECT_EQ(lock.profile.worldStops, 0U);

    const SystemRunResult free = runOk("threads-static", 4, true);
    EXPECT_EQ(free.profile.rounds, 0U) << "free-running cores have no rounds";
    EXPECT_EQ(free.profile.callsByNumber[sys::ThreadCreate], 8U);
    // Every core is stopped for thread creation (memory map change), not for futex calls.
    EXPECT_EQ(free.profile.worldStops, 8U);
    EXPECT_EQ(free.profile.deferredCalls, free.profile.worldStops);
    uint64_t calls = 0;
    for (uint64_t n : free.profile.callsByNumber) calls += n;
    EXPECT_EQ(calls, free.syscalls);
    EXPECT_EQ(free.profile.immediateCalls + free.profile.deferredCalls, free.syscalls);
}

TEST(X86SystemTest, InvalidConfigurationsAreRefused) {
    SystemConfig cfg;
    cfg.cores = 9;
    EXPECT_FALSE(runSystem(load("hello-static"), cfg));
    cfg.cores = 1;
    cfg.quantum = 0;
    EXPECT_FALSE(runSystem(load("hello-static"), cfg));
}

TEST(X86SystemTest, NativeExecutionMatchesForMemoryAndClockCalls) {
    if (const std::string why = nativeExecutionUnavailableReason(); !why.empty()) GTEST_SKIP() << why;
    for (const char* name : {"heap-static", "heap-pie"}) {
        auto n = runNative(load(name));
        ASSERT_TRUE(n) << n.error();
        EXPECT_EQ(n.value().stop.reason, StopReason::Exited) << n.value().stop.message;
        // The host chooses its own addresses: only the address-reuse line may differ.
        std::string expected = kPrograms[0].output, got = n.value().output;
        const std::string reuse = "adresse reutilisee : ";
        for (std::string* s : {&expected, &got}) {
            const auto p = s->find(reuse);
            ASSERT_NE(p, std::string::npos);
            s->erase(p, s->find('\n', p) - p + 1);
        }
        EXPECT_EQ(got, expected) << name;
    }
    // Threads exist only in the interpreter: explicit refusal.
    auto t = runNative(load("threads-static"));
    ASSERT_TRUE(t);
    EXPECT_EQ(t.value().stop.reason, StopReason::Unsupported);
    EXPECT_NE(t.value().stop.message.find("seul l'interpreteur"), std::string::npos);
}

TEST(QuantumRunnerTest, EveryCoreRunsExactlyOncePerRound) {
    for (const bool parallel : {false, true}) {
        std::vector<std::atomic<int>> counts(5);
        std::vector<std::thread::id> ids(5);
        emu::QuantumRunner runner(5, parallel, [&](unsigned core) {
            counts[core].fetch_add(1);
            ids[core] = std::this_thread::get_id();
        });
        for (int i = 0; i < 2000; ++i) runner.runRound();
        for (auto& c : counts) EXPECT_EQ(c.load(), 2000);
        EXPECT_EQ(runner.parallel(), parallel);
        EXPECT_EQ(ids[0], std::this_thread::get_id()) << "core 0 runs on the caller";
        if (parallel) {
            EXPECT_NE(ids[1], std::this_thread::get_id());
            EXPECT_NE(ids[1], ids[2]);
        } else {
            EXPECT_EQ(ids[4], std::this_thread::get_id());
        }
    }
}

// ---------------------------------------------------------------------------
// Dynamic recompilation (v0.6): translated code against the interpreter alone,
// in the deterministic sequential mode. Everything must be identical to the
// instruction: output, end, instruction counts (per core and per thread),
// scheduling rounds, final registers and a hash of the whole guest memory.
// ---------------------------------------------------------------------------
TEST(X86JitTest, TranslatedCodeGivesExactlyTheInterpreterResults) {
    if (const std::string why = jit::unavailableReason(); !why.empty()) GTEST_SKIP() << why;
    struct Case {
        const char* program;
        uint64_t maxInstructions;
    };
    const Case cases[] = {{"hello", 0},    {"fibonacci", 0}, {"relocations", 0}, {"fault", 0},   {"simd", 0},
                          {"heap", 0},     {"tls", 0},       {"threads", 0},     {"syscalls", 0}, {"deadlock", 0},
                          {"threadfault", 0}, {"spin", 1'234'567}, {"benchmark", 0}, {"parallel", 0},
                          {"vector", 0},   {"calls", 0},     {"gpu", 0},         {"shaders", 0},
                          {"rdna", 0},     {"compute", 0},   {"graphics", 0}};
    // Programs whose blocks run often enough to be translated (simd: vector
    // code, left to the interpreter; the others run most blocks only once).
    const std::set<std::string> translatedAtThreshold2 = {"fibonacci", "heap", "tls",       "threads",
                                                          "syscalls",  "spin", "benchmark", "parallel",
                                                          "vector",    "calls",  "gpu",       "shaders", "rdna",
                                                          "compute", "graphics"};
    for (const Case& c : cases) {
        for (const char* kind : {"static", "pie"}) {
            const std::string name = std::string(c.program) + "-" + kind;
            const loader::ElfImage image = load(name);
            // 1 core: blocks translated at their 2nd execution; 4 cores: at the
            // first one (fault paths of short programs through translated code too).
            for (const auto& [cores, quantum] : {std::pair<unsigned, uint64_t>{1, 20000}, {4, 997}}) {
                SystemConfig cfg;
                cfg.cores = cores;
                cfg.parallel = false;
                cfg.quantum = quantum;
                cfg.hashMemory = true;
                if (c.maxInstructions) cfg.maxInstructions = c.maxInstructions;
                cfg.jit.enabled = false;
                auto gpuA = gpu::CommandProcessor::create(gpu::Mode::Reference).value();
                cfg.gpu = gpuA.get();
                auto ra = runSystem(image, cfg);
                cfg.jit.enabled = true;
                cfg.jit.threshold = cores == 1 ? 2 : 1;
                auto gpuB = gpu::CommandProcessor::create(gpu::Mode::Reference).value();
                cfg.gpu = gpuB.get();
                auto rb = runSystem(image, cfg);
                ASSERT_TRUE(ra && rb) << name;
                const SystemRunResult& a = ra.value();
                const SystemRunResult& b = rb.value();
                const std::string where = std::format("{} ({} coeur(s), quantum {})", name, cores, quantum);
                EXPECT_TRUE(b.jitActive) << where;
                EXPECT_EQ(a.stop.reason, b.stop.reason) << where;
                EXPECT_EQ(a.stop.exitCode, b.stop.exitCode) << where;
                EXPECT_EQ(a.stop.address, b.stop.address) << where;
                EXPECT_EQ(a.stop.message, b.stop.message) << where;
                EXPECT_EQ(a.output, b.output) << where;
                EXPECT_EQ(a.instructions, b.instructions) << where;
                EXPECT_EQ(a.syscalls, b.syscalls) << where;
                EXPECT_EQ(a.rounds, b.rounds) << where;
                EXPECT_EQ(a.coreInstructions, b.coreInstructions) << where;
                ASSERT_EQ(a.threads.size(), b.threads.size()) << where;
                for (std::size_t i = 0; i < a.threads.size(); ++i) {
                    EXPECT_EQ(a.threads[i].instructions, b.threads[i].instructions) << where << " thread " << i + 1;
                    EXPECT_EQ(a.threads[i].state, b.threads[i].state) << where;
                    EXPECT_EQ(a.threads[i].exitCode, b.threads[i].exitCode) << where;
                }
                EXPECT_EQ(a.finalState.gpr, b.finalState.gpr) << where;
                EXPECT_EQ(a.finalState.rip, b.finalState.rip) << where;
                EXPECT_EQ(a.finalState.rflags & flags::Status, b.finalState.rflags & flags::Status) << where;
                EXPECT_EQ(a.finalState.fsBase, b.finalState.fsBase) << where;
                for (std::size_t i = 0; i < 16; ++i) EXPECT_EQ(a.finalState.ymm[i].bytes, b.finalState.ymm[i].bytes) << where;
                EXPECT_EQ(a.memoryHash, b.memoryHash) << where;
                EXPECT_EQ(a.jit.executed, 0U);
                if (translatedAtThreshold2.contains(c.program) || (cfg.jit.threshold == 1 && c.program != std::string("simd"))) {
                    EXPECT_GT(b.jit.executed, 0U) << where << " : aucune instruction en code traduit";
                }
            }
        }
    }
}

// Free-running cores with translated code: same outputs as the reference.
TEST(X86JitTest, ParallelProgramsGiveTheExactOutputWithTranslatedCode) {
    if (const std::string why = jit::unavailableReason(); !why.empty()) GTEST_SKIP() << why;
    for (const Expected& e : kPrograms) {
        for (const Mode& m : {kModes[1], kModes[2]}) {
            SystemConfig cfg;
            cfg.cores = 4;
            cfg.parallel = m.parallel;
            cfg.lockstep = m.lockstep;
            cfg.quantum = 997;
            cfg.jit.enabled = true;
            const std::string name = std::string(e.program) + "-pie";
            auto r = runSystem(load(name), cfg);
            ASSERT_TRUE(r) << name;
            EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << name << " " << m.name << " : " << r.value().stop.message;
            EXPECT_EQ(r.value().output, e.output) << name << " " << m.name;
            EXPECT_GT(r.value().jit.executed, 0U) << name;
        }
    }
}

// ---------------------------------------------------------------------------
// Graphics commands (v0.8): the gpu program writes PVG commands, submits them
// (call 16, also from two threads at once) and prints hashes of the pixels it
// reads back. Expected output computed independently by
// scripts/x86-test-outputs.py gpu (its own rasterizer, written from the format).
// ---------------------------------------------------------------------------
namespace {
const char* const kGpuOutput =
    "soumission 1 : 0\nscene (256x256, 200 triangles) : 7161785752816052715\nsoumission 2 : 0\n"
    "maillage (320x180, 288 triangles) : 16020357195700388380\nsoumission 3 (degrade 128x128) : 0\nthreads : 0\n"
    "surface 3 (thread 1) : 1565031644843447798\nsurface 4 (thread 2) : 10692167902724564921\n"
    "paquet inconnu : -22\nadresse invalide : -14\nsurface deja creee : -22\n";
}  // namespace

TEST(X86GpuTest, CommandsGiveTheExpectedImagesInEveryMode) {
    for (const char* kind : {"static", "pie"}) {
        for (const Mode& m : kModes) {
            for (bool jit : {false, true}) {
                auto processor = gpu::CommandProcessor::create(gpu::Mode::Reference).value();
                SystemConfig cfg;
                cfg.cores = 4;
                cfg.parallel = m.parallel;
                cfg.lockstep = m.lockstep;
                cfg.quantum = 997;
                cfg.jit.enabled = jit;
                cfg.gpu = processor.get();
                auto r = runSystem(load(std::string("gpu-") + kind), cfg);
                ASSERT_TRUE(r);
                EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
                EXPECT_EQ(r.value().output, kGpuOutput) << kind << " " << m.name << " jit " << jit;
                const gpu::GpuReport g = processor->report();
                EXPECT_EQ(g.submissions, 8U);
                EXPECT_EQ(g.rejected, 3U);
                EXPECT_EQ(g.triangles, 610U);
                ASSERT_EQ(g.errors.size(), 3U);
                EXPECT_NE(g.errors[0].find("opcode 0x42 inconnu"), std::string::npos);
                EXPECT_NE(g.errors[2].find("surface 0 deja creee"), std::string::npos);
                EXPECT_EQ(r.value().profile.callsByNumber[sys::GpuSubmit], 8U);
            }
        }
    }
}

// The same commands on Vulkan: every surface compared to the reference after
// every submission, pixel by pixel.
TEST(X86GpuTest, VulkanImagesAreIdenticalToTheReference) {
    if (auto v = gpu::VulkanGpu::create(); !v) GTEST_SKIP() << v.error();
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("gpu-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kGpuOutput) << kind;
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.comparisons, 8U);
        EXPECT_GT(g.comparedPixels, 1000000U);
        EXPECT_EQ(g.differingPixelsExact, 0U) << kind;
        EXPECT_LE(g.maxDifference, 1U) << kind << " (couleurs interpolees)";
        ASSERT_EQ(g.surfaces.size(), 5U);
        for (const auto& c : g.surfaces) {
            if (!c.smooth) {
                EXPECT_EQ(c.differing, 0U) << kind << " surface " << c.id;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Pixel shaders (v0.9): the shaders program writes PVS programs, loads them,
// draws with them (textures, discard, REP), presents 48 frames and prints
// hashes of the pixels read back. Expected output computed independently by
// scripts/x86-test-outputs.py shaders (its own interpreter of the integer
// instructions, written from docs/gpu-shaders.md).
// ---------------------------------------------------------------------------
namespace {
const char* const kShadersOutput =
    "soumission 1 : 0\nmotif entier (128x96) : 17099792280396468523\nsoumission 2 : 0\n"
    "textures (160x120) : 1919332067414831413\nsoumission 3 : 0\ndiscard (160x120) : 2884148224325515498\n"
    "soumission 4 : 0\nmandelbrot (96x64, 20 iterations) : 6370905577767017852\n"
    "soumission 5 (flottant, non relu) : 0\nsoumission 6 : 0\nimages presentees : 48\n"
    "animation (48 images 64x48) : 7315992668122225989\nprogramme non charge : -22\ntexture = destination : -22\n"
    "programme invalide : -22\npresentation sans surface : -22\n";
}  // namespace

TEST(X86ShaderTest, ProgramsGiveTheExpectedImagesInEveryMode) {
    for (const char* kind : {"static", "pie"}) {
        for (const Mode& m : kModes) {
            for (bool jit : {false, true}) {
                auto processor = gpu::CommandProcessor::create(gpu::Mode::Reference).value();
                uint64_t presented = 0;
                processor->setPresentHandler([&](const gpu::PresentedFrame&) { ++presented; }, true);
                SystemConfig cfg;
                cfg.cores = 4;
                cfg.parallel = m.parallel;
                cfg.lockstep = m.lockstep;
                cfg.quantum = 997;
                cfg.jit.enabled = jit;
                cfg.gpu = processor.get();
                auto r = runSystem(load(std::string("shaders-") + kind), cfg);
                ASSERT_TRUE(r);
                EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
                EXPECT_EQ(r.value().output, kShadersOutput) << kind << " " << m.name << " jit " << jit;
                const gpu::GpuReport g = processor->report();
                EXPECT_EQ(g.submissions, 58U);
                EXPECT_EQ(g.rejected, 4U);
                EXPECT_EQ(g.programsLoaded, 6U);
                EXPECT_EQ(g.programDraws, 53U);
                EXPECT_EQ(g.frames, 49U);
                EXPECT_EQ(presented, 49U);
                ASSERT_EQ(g.errors.size(), 4U);
                EXPECT_NE(g.errors[0].find("programme 9 non charge"), std::string::npos);
                EXPECT_NE(g.errors[1].find("serait lue (texture 0) et dessinee"), std::string::npos);
                EXPECT_NE(g.errors[2].find("65 repetitions"), std::string::npos);
                EXPECT_NE(g.errors[3].find("PRESENT : surface 15 inexistante"), std::string::npos);
            }
        }
    }
}

// The same programs translated to SPIR-V and run by Vulkan: every surface
// compared after every submission. Integer programs: identical; the float
// program (surface 4): difference measured.
TEST(X86ShaderTest, VulkanImagesMatchTheReference) {
    if (auto v = gpu::VulkanGpu::create(); !v) GTEST_SKIP() << v.error();
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("shaders-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kShadersOutput) << kind;
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.comparisons, 58U);
        EXPECT_EQ(g.differingPixelsExact, 0U) << kind;
        ASSERT_EQ(g.surfaces.size(), 7U);
        for (const auto& c : g.surfaces) {
            EXPECT_EQ(c.floats, c.id == 4) << kind << " surface " << c.id;
            if (c.exact()) {
                EXPECT_EQ(c.differing, 0U) << kind << " surface " << c.id;
            }
        }
        std::cout << std::format("[ shaders ] {} : {} pixels compares ; surface flottante : {} pixels differents, ecart max {}\n",
                                 kind, g.comparedPixels, g.surfaces[4].differing, g.surfaces[4].maxDifference);
    }
}

// ---------------------------------------------------------------------------
// Branches and loops of PVS programs, and RDNA 2 machine code (v0.10): the rdna
// program loads the project's shaders compiled by LLVM (tests/rdna) and prints
// hashes of the pixels read back. Expected output computed independently by
// scripts/x86-test-outputs.py rdna, from the LLVM IR sources.
// ---------------------------------------------------------------------------
namespace {
const char* const kRdnaOutput =
    "creation : 0\n"
    "PVS mandelbrot (LOOP 64 + BREAK) : 18057413448209593114\n"
    "PVS pgcd (IF / ELSE dans LOOP) : 15699680069926620570\n"
    "chargement RDNA 2 : 0\n"
    "RDNA pattern : 5884710049690210693\n"
    "RDNA branches : 2300865224146891335\n"
    "RDNA mandelbrot_int : 489453077609555927\n"
    "RDNA mandelbrot_float : 14650190841515090638\n"
    "RDNA gcd : 9054164126224761949\n"
    "RDNA blur : 17586325502843840177\n"
    "RDNA shading (non relu) : 0\n"
    "images presentees : 24\n"
    "animation (24 images 64x48) : 15414957656753510966\n"
    "instruction hors du sous-ensemble : -22\n"
    "branchement hors du programme : -22\n"
    "options inconnues : -22\n";
// Output of the x86-64 program compute (v0.11), recomputed by scripts/x86-test-outputs.py compute from the
// LLVM IR sources of tests/rdna/cs_*.ll.
const char* const kComputeOutput =
    "creation et chargement : 0\n"
    "reduction (64 groupes x 64 mots) : 10449311897093741614\n"
    "somme prefixe (32 groupes x 128 mots) : 3842798866503664198\n"
    "transposition 64 x 64 : 10531465222555155537\n"
    "histogramme (256 classes) : 2362222677940100547\n"
    "operations de vague (24 x 32 voies) : 2768889014481436498\n"
    "valeurs impaires tassees : 11501420776556893648\n"
    "chaleur (40 pas, 1024 flottants) : 564963068220644486\n"
    "operations entre voies dans un groupe de 2 vagues : -22\n"
    "groupe de 2048 fils : -22\n"
    "shader de calcul charge comme shader de pixels : -22\n"
    "shader de calcul dessine : -22\n";
// Output of the x86-64 program graphics (v0.12), recomputed by scripts/x86-test-outputs.py graphics from the
// LLVM IR sources of tests/rdna/gfx_*.ll and the fixed functions of docs/gpu-rdna.md.
const char* const kGraphicsOutput =
    "chargement : 0\n"
    "couleur interpolee : 13300212107769252274\n"
    "texture x couleur : 1357923460791837869\n"
    "damier (interpolation lineaire, position) : 2824132203059825202\n"
    "bits de l'interpolation (perspective) : 3721668514408989786\n"
    "perspective libre (5 images) : 10862472529495760441\n"
    "4 sommets (pas un multiple de 3) : -22\n"
    "shader de pixels comme shader de sommets : -22\n"
    "entree PERSP_SAMPLE : -22\n"
    "interpolation dans un shader de sommets : -22\n";
}  // namespace

TEST(X86RdnaTest, ProgramsGiveTheExpectedImagesInEveryMode) {
    for (const char* kind : {"static", "pie"}) {
        // Sequential interpreter alone, and parallel cores with translated code (the GPU part is the same).
        for (const auto& [m, jit] : {std::pair<Mode, bool>{kModes[0], false}, {kModes[2], true}}) {
            {
                auto processor = gpu::CommandProcessor::create(gpu::Mode::Reference).value();
                SystemConfig cfg;
                cfg.cores = 4;
                cfg.parallel = m.parallel;
                cfg.lockstep = m.lockstep;
                cfg.quantum = 997;
                cfg.jit.enabled = jit;
                cfg.gpu = processor.get();
                auto r = runSystem(load(std::string("rdna-") + kind), cfg);
                ASSERT_TRUE(r);
                EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
                EXPECT_EQ(r.value().output, kRdnaOutput) << kind << " " << m.name << " jit " << jit;
                const gpu::GpuReport g = processor->report();
                EXPECT_EQ(g.rdnaProgramsLoaded, 7U);
                EXPECT_EQ(g.rejected, 3U);
                EXPECT_EQ(g.frames, 25U);
                ASSERT_EQ(g.errors.size(), 3U);
                EXPECT_NE(g.errors[0].find("reservees aux shaders de calcul"), std::string::npos);
                EXPECT_NE(g.errors[1].find("branchement hors du programme"), std::string::npos);
                EXPECT_NE(g.errors[2].find("options 0x2 inconnues"), std::string::npos);
            }
        }
    }
}

TEST(X86RdnaTest, VulkanImagesMatchTheReference) {
    if (auto v = gpu::VulkanGpu::create(); !v) GTEST_SKIP() << v.error();
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("rdna-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kRdnaOutput) << kind;
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.differingPixelsExact, 0U) << kind;
        EXPECT_EQ(g.differingPixels, 0U) << kind << " (shaders flottants compris, mesure)";
        std::cout << std::format("[ rdna ] programme rdna-{} : {} pixels compares, {} differents\n", kind, g.comparedPixels,
                                 g.differingPixels);
    }
}

TEST(X86ComputeTest, ComputeShadersGiveTheExpectedBuffersInEveryMode) {
    for (const char* kind : {"static", "pie"}) {
        for (const auto& [m, jit] : {std::pair<Mode, bool>{kModes[0], false}, {kModes[2], true}}) {
            auto processor = gpu::CommandProcessor::create(gpu::Mode::Reference).value();
            SystemConfig cfg;
            cfg.cores = 4;
            cfg.parallel = m.parallel;
            cfg.lockstep = m.lockstep;
            cfg.quantum = 997;
            cfg.jit.enabled = jit;
            cfg.gpu = processor.get();
            auto r = runSystem(load(std::string("compute-") + kind), cfg);
            ASSERT_TRUE(r);
            EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
            EXPECT_EQ(r.value().output, kComputeOutput) << kind << " " << m.name << " jit " << jit;
            const gpu::GpuReport g = processor->report();
            EXPECT_EQ(g.rdnaComputeLoaded, 6U);
            EXPECT_EQ(g.rdnaDispatches, 45U);
            EXPECT_EQ(g.rejected, 4U);
            ASSERT_EQ(g.errors.size(), 4U);
            EXPECT_NE(g.errors[0].find("operations entre voies dans un groupe de 64 fils"), std::string::npos);
            EXPECT_NE(g.errors[1].find("groupe de 2048 fils"), std::string::npos);
            EXPECT_NE(g.errors[2].find("reservees aux shaders de calcul"), std::string::npos);
            EXPECT_NE(g.errors[3].find("est un shader de calcul"), std::string::npos);
        }
    }
}

TEST(X86ComputeTest, VulkanBuffersMatchTheReference) {
    if (auto v = gpu::VulkanGpu::create(); !v) GTEST_SKIP() << v.error();
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("compute-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kComputeOutput) << kind;
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.differingPixels, 0U) << kind;
        std::cout << std::format("[ rdna ] programme compute-{} : {} mots compares (Vulkan / reference), {} differents\n", kind,
                                 g.comparedPixels, g.differingPixels);
    }
}

TEST(X86GraphicsTest, GraphicsShadersGiveTheExpectedImagesInEveryMode) {
    for (const char* kind : {"static", "pie"}) {
        for (const auto& [m, jit] : {std::pair<Mode, bool>{kModes[0], false}, {kModes[2], true}}) {
            auto processor = gpu::CommandProcessor::create(gpu::Mode::Reference).value();
            SystemConfig cfg;
            cfg.cores = 4;
            cfg.parallel = m.parallel;
            cfg.lockstep = m.lockstep;
            cfg.quantum = 997;
            cfg.jit.enabled = jit;
            cfg.gpu = processor.get();
            auto r = runSystem(load(std::string("graphics-") + kind), cfg);
            ASSERT_TRUE(r);
            EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
            EXPECT_EQ(r.value().output, kGraphicsOutput) << kind << " " << m.name << " jit " << jit;
            const gpu::GpuReport g = processor->report();
            EXPECT_EQ(g.rdnaGraphicsLoaded, 6U);
            EXPECT_EQ(g.rdnaDraws, 9U);
            EXPECT_EQ(g.rdnaTriangles, 180U);
            EXPECT_EQ(g.rejected, 4U);
            ASSERT_EQ(g.errors.size(), 4U);
            EXPECT_NE(g.errors[0].find("4 sommets (multiple de 3"), std::string::npos);
            EXPECT_NE(g.errors[1].find("aucun shader de sommets RDNA 2 charge"), std::string::npos);
            EXPECT_NE(g.errors[2].find("entrees de shader de pixels 0x1 non prises en charge"), std::string::npos);
            EXPECT_NE(g.errors[3].find("interpolation reservee aux shaders de pixels"), std::string::npos);
        }
    }
}

// Compare mode: the images of Vulkan (llvmpipe here) compared pixel by pixel with the reference after
// each submission; the differences are measured and printed, render by render.
TEST(X86GraphicsTest, VulkanImagesAreComparedRenderByRender) {
    if (auto v = gpu::VulkanGpu::create(); !v) GTEST_SKIP() << v.error();
    const char* const renders[] = {"couleur (w = 1)", "texture x couleur (w = 1)", "damier (w = 1)",
                                   "bits de l'interpolation (w = 0.5 a 4)", "perspective libre 1 (couleur)",
                                   "perspective libre 2 (texture)", "perspective libre 3 (couleur)",
                                   "perspective libre 4 (texture)", "perspective libre 5 (couleur)"};
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("graphics-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kGraphicsOutput) << kind;
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.differingPixelsExact, 0U) << kind;
        ASSERT_EQ(g.history.size(), 14U);  // load, 9 renders, 4 refusals
        // Bound measured on llvmpipe (the images of other drivers are measured and printed, not judged): the
        // w = 1 scenes identical, the others at most 1 apart per channel (no texel nor pixel taken elsewhere),
        // except the bits of the interpolation, which show its differences on purpose.
        const bool llvmpipe = g.device.find("llvmpipe") != std::string::npos;
        for (unsigned k = 0; k < 9; ++k) {
            const auto& h = g.history[1 + k];
            std::cout << std::format("[ graphics ] {} : {} : {} pixel(s) different(s) sur {}, ecart max {}\n", kind,
                                     renders[k], h.differing, 64 * 48, h.maxDifference);
            if (!llvmpipe || k == 3) continue;
            if (k < 3) {
                EXPECT_EQ(h.differing, 0U) << kind << " " << renders[k];
            }
            EXPECT_LE(h.maxDifference, 1U) << kind << " " << renders[k];
        }
        if (llvmpipe) {
            EXPECT_GT(g.history[4].differing, 0U) << "les bits de l'interpolation devraient differer";
        }
    }
}

TEST(X86GpuTest, WithoutCommandProcessorTheCallIsRefused) {
    SystemConfig cfg;
    cfg.cores = 1;
    auto r = runSystem(load("gpu-static"), cfg);
    ASSERT_TRUE(r);
    EXPECT_EQ(r.value().output.rfind("soumission 1 : -38\n", 0), 0U) << r.value().output;
}
