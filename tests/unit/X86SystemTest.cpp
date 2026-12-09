#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <format>
#include <set>
#include <fstream>
#include <iostream>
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
                          {"rdna", 0},     {"compute", 0},   {"graphics", 0},    {"scene3d", 0},
                          {"gbuffer", 0},  {"sampling", 0}, {"mipmaps", 0}, {"derivatives", 0}};
    // Programs whose blocks run often enough to be translated (simd: vector
    // code, left to the interpreter; the others run most blocks only once).
    const std::set<std::string> translatedAtThreshold2 = {"fibonacci", "heap", "tls",       "threads",
                                                          "syscalls",  "spin", "benchmark", "parallel",
                                                          "vector",    "calls",  "gpu",       "shaders", "rdna",
                                                          "compute", "graphics", "scene3d", "gbuffer",
                                                          "sampling", "mipmaps", "derivatives"};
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
// LLVM IR sources of tests/rdna/gfx_*.ll and the fixed functions of docs/gpu-rdna.md. v0.14: the free
// perspective triangles that reach beyond the guard band are clipped there (5 images).
const char* const kGraphicsOutput =
    "chargement : 0\n"
    "couleur interpolee : 13300212107769252274\n"
    "texture x couleur : 1357923460791837869\n"
    "damier (interpolation lineaire, position) : 2824132203059825202\n"
    "bits de l'interpolation (perspective) : 3721668514408989786\n"
    "perspective libre (5 images) : 2878697690721822754\n"
    "4 sommets (pas un multiple de 3) : -22\n"
    "shader de pixels comme shader de sommets : -22\n"
    "entree PERSP_SAMPLE : -22\n"
    "interpolation dans un shader de sommets : -22\n";
// Output of the x86-64 program scene3d (v0.13), recomputed by scripts/x86-test-outputs.py scene3d: clipping
// (v0.14: rejection, near and far planes, guard band without depth surface, planes of the view volume with it),
// 16- and 32-bit indices, depth test and blending (docs/gpu-rdna.md sections 11 and 12).
const char* const kScene3dOutput =
    "chargement : 0\n"
    "images (couleur, profondeur ; 3 cameras) : 9758983152459539741\n"
    "DRAW_RDNA sans profondeur (decoupe) : 5091086799043099275\n"
    "profondeur d'une autre taille : -22\n"
    "surface de profondeur sans test : -22\n"
    "test sans surface de profondeur : -22\n"
    "indices 32 bits non alignes : -22\n"
    "indices au-dela de la surface : -22\n"
    "etat inconnu : -22\n";
// Its clipping counts, printed by the same script: 304 triangles, 137 inside, 99 clipped into 161, 68 rejected.
constexpr gpu::ClipStats kScene3dClip{304, 137, 99, 161, 68, 0};
// Output of the x86-64 program gbuffer (v0.14), recomputed by scripts/x86-test-outputs.py gbuffer: DRAW_RDNA_MRT
// with 1, 2, 3 and 8 colour targets, the depth exported by the pixel shader (mrtz, test after the shader), face
// culling (back faces, clockwise front faces) and the guard band only without depth and with one target
// (docs/gpu-rdna.md section 12); gfx_ps_gbuffer exports depths outside [0, 1] and NaN (boxes of alpha 0.5).
const char* const kGbufferOutput =
    "chargement : 0\n"
    "G-buffer (3 cibles et mrtz, faces arriere eliminees) : 3264669066503710864\n"
    "8 cibles (profondeur, faces arriere eliminees) : 13834866674914387185\n"
    "une cible sans profondeur, faces arriere eliminees : 6509199511214842208\n"
    "une cible sans profondeur, faces avant horaires eliminees : 6509199511214842208\n"
    "G-buffer sans mrt2 ni elimination : 3171027539634167286\n"
    "cible non exportee : -22\n"
    "meme surface pour deux cibles : -22\n"
    "cibles de tailles differentes : -22\n"
    "aucune cible : -22\n"
    "etat inconnu : -22\n";
// Its counts, printed by the same script: 720 triangles, 188 inside, 191 clipped into 341, 341 rejected, 298 culled.
constexpr gpu::ClipStats kGbufferClip{720, 188, 191, 341, 341, 0, 298};
// Output of the x86-64 program sampling (v0.15), recomputed by scripts/x86-test-outputs.py sampling: image_sample
// (s_wqm_b32 before it) for the 18 sampler states on 5 sets of coordinates (magnified, minified, exact texel edges,
// beyond 2^30 texels and infinite, NaN), image_sample_l and image_sample_lz (NSA) of two textures with interpolated
// coordinates, the sampler of each slot in its texture word (docs/gpu-rdna.md section 13).
const char* const kSamplingOutput =
    "chargement : 0\n"
    "plus proche (9 adressages x 5 jeux de coordonnees) : 8766550205347727050\n"
    "bilineaire (9 adressages x 5 jeux de coordonnees) : 11316351916360305687\n"
    "image_sample_l et image_sample_lz (perspective, 3 paires d'etats) : 8350763227117443232\n"
    "adressage 3 : -22\n"
    "bits 31 a 18 : -22\n"
    "echantillonnage dans un shader de sommets : -22\n"
    "echantillonneur ecrit par le programme : -22\n";
// Output of the x86-64 program mipmaps (v0.16), recomputed by scripts/x86-test-outputs.py mipmaps: textures of 6 and
// 5 levels stacked in their surfaces, image_sample with the implicit level of detail of the quads 2 x 2 (helper lanes
// included) at 4 constant levels of detail x 8 states and in perspective, image_sample_b (bias), image_sample_l and
// image_sample_lz, the square at the exact thresholds of the nearest level (image_sample_b at a level of detail 0
// exactly, biases 0.5 to 3.5), then 3 refusals (docs/gpu-rdna.md section 15).
const char* const kMipmapsOutput =
    "chargement : 0\n"
    "niveau le plus proche (4 niveaux de detail x 4 etats) : 8518146696036495869\n"
    "lineaire entre niveaux (4 niveaux de detail x 4 etats) : 8539029564537896558\n"
    "image_sample, LOD implicite (perspective, 2 echelles x 4 etats) : 13173114043660930835\n"
    "image_sample_b (biais -1.5, 0.75, 2.25 x 2 etats) : 8186227002741384626\n"
    "image_sample_l et image_sample_lz (LOD 0.6 et 2.4) : 11826214852419010444\n"
    "seuils du niveau le plus proche (biais 0.5 a 3.5 x 2 etats) : 10546388640039932062\n"
    "3 niveaux dans les 47 lignes de la surface : -22\n"
    "5 niveaux pour un niveau 0 de 4 x 4 : -22\n"
    "bits 31 a 18 : -22\n";
// Output of the x86-64 program derivatives (v0.17), recomputed by scripts/x86-test-outputs.py derivatives: exchanges
// between the lanes of the quads 2 x 2 (DPP quad_perm in whole quad mode: fine and coarse derivatives on 4 targets,
// clipped at the view volume; ds_swizzle_b32 and DPP in exact mode), image_sample_d (constant derivatives, then the
// fine ones), then 3 refusals (docs/gpu-rdna.md section 16).
const char* const kDerivativesOutput =
    "chargement : 0\n"
    "derivees fines et grossieres, carre (4 cibles) : 16097338062730862629\n"
    "derivees fines et grossieres, perspective (4 cibles, decoupage) : 2475713575754500226\n"
    "ds_swizzle et DPP en mode exact (perspective) : 5004776439359634776\n"
    "image_sample_d, derivees constantes (3 niveaux de detail x 4 etats) : 195476999409301884\n"
    "image_sample_d, derivees fines (4 etats) : 11233590209905782886\n"
    "DPP row_shl dans un shader de pixels : -22\n"
    "branchement et echange dans un quad : -22\n"
    "DPP quad_perm sur une partie des rangees : -22\n";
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

TEST(X86Scene3dTest, ScenesGiveTheExpectedImagesInEveryMode) {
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
            auto r = runSystem(load(std::string("scene3d-") + kind), cfg);
            ASSERT_TRUE(r);
            EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
            EXPECT_EQ(r.value().output, kScene3dOutput) << kind << " " << m.name << " jit " << jit;
            const gpu::GpuReport g = processor->report();
            EXPECT_EQ(g.rdnaGraphicsLoaded, 2U);
            EXPECT_EQ(g.rdnaDraws, 7U);
            EXPECT_EQ(g.rdnaDraws3d, 6U);
            EXPECT_EQ(g.rdnaIndexedDraws, 6U);
            EXPECT_EQ(g.rdnaTriangles, 304U);
            EXPECT_EQ(g.frames, 3U);
            const gpu::ClipStats& c = g.clipReference;
            EXPECT_EQ(c.triangles, kScene3dClip.triangles);
            EXPECT_EQ(c.inside, kScene3dClip.inside);
            EXPECT_EQ(c.clipped, kScene3dClip.clipped);
            EXPECT_EQ(c.produced, kScene3dClip.produced);
            EXPECT_EQ(c.rejected, kScene3dClip.rejected);
            EXPECT_EQ(c.dropped, kScene3dClip.dropped);
            EXPECT_EQ(g.rejected, 6U);
            ASSERT_EQ(g.errors.size(), 6U);
            EXPECT_NE(g.errors[0].find("profondeur 16x1 pour une cible 64x48"), std::string::npos);
            EXPECT_NE(g.errors[1].find("surface de profondeur sans test de profondeur"), std::string::npos);
            EXPECT_NE(g.errors[2].find("test ou ecriture de profondeur sans surface de profondeur"), std::string::npos);
            EXPECT_NE(g.errors[3].find("decalage des indices 554 non aligne sur 4 octets"), std::string::npos);
            EXPECT_NE(g.errors[4].find("au-dela des 768 octets de la surface 5"), std::string::npos);
            EXPECT_NE(g.errors[5].find("etat 0x1000 inconnu"), std::string::npos);
        }
    }
}

// Compare mode: colour and depth of Vulkan (llvmpipe here) against the reference after each submission (every
// surface each time: the depth of the third camera is still there after the DRAW_RDNA without depth). The
// colour differences, the depth gap (in ulp and in absolute value) and the clipping counts are measured and
// printed; the bounds are those measured on llvmpipe (other drivers are measured, not judged).
TEST(X86Scene3dTest, VulkanColourAndDepthAreMeasured) {
    if (auto v = gpu::VulkanGpu::create(); !v) GTEST_SKIP() << v.error();
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("scene3d-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kScene3dOutput) << kind;  // the guest reads the reference images
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.differingPixelsExact, 0U) << kind;
        ASSERT_EQ(g.history.size(), 11U);  // load, 3 cameras, DRAW_RDNA, 6 refusals
        const char* const steps[] = {"camera 0", "camera 1.5", "camera -1", "DRAW_RDNA (decoupe)"};
        for (unsigned k = 0; k < 4; ++k) {
            const auto& h = g.history[1 + k];
            std::cout << std::format("[ scene3d ] {} : {} : couleur {} pixel(s) different(s), ecart max {} ; profondeur "
                                     "{} pixel(s) different(s), {} ulp au plus\n",
                                     kind, steps[k], h.differing, h.maxDifference, h.depthDiffering, h.depthMaxUlp);
        }
        std::cout << std::format("[ scene3d ] {} : profondeur : {} pixel(s) different(s) (comptes a part), {} ulp et {:.3g} en "
                                 "valeur absolue au plus\n",
                                 kind, g.depthDifferingPixels, g.depthMaxUlp, g.depthMaxAbsolute);
        // The reference counts its own clipping; Vulkan's statistics count every primitive that reached the
        // clipping stage (all of them) and the primitives that left it: on llvmpipe the same as the reference
        // (v0.14, no culling here).
        EXPECT_EQ(g.clipReference.triangles, kScene3dClip.triangles) << kind;
        EXPECT_EQ(g.clipReference.produced, kScene3dClip.produced) << kind;
        if (g.vulkanStatistics) {
            EXPECT_EQ(g.vulkanClippingInvocations, kScene3dClip.triangles) << kind;
            std::cout << std::format("[ scene3d ] {} : statistiques Vulkan : {} primitive(s) entree(s), {} sortie(s) ; "
                                     "reference : {} entier(s) + {} issu(s) du decoupage\n",
                                     kind, g.vulkanClippingInvocations, g.vulkanClippingPrimitives, kScene3dClip.inside,
                                     kScene3dClip.produced);
        }
        if (g.device.find("llvmpipe") == std::string::npos) continue;
        if (g.vulkanStatistics) {
            EXPECT_EQ(g.vulkanClippingPrimitives, kScene3dClip.inside + kScene3dClip.produced) << kind;
        }
        for (unsigned k = 0; k < 4; ++k) {
            EXPECT_LE(g.history[1 + k].maxDifference, 1U) << kind << " " << steps[k];
            EXPECT_LE(g.history[1 + k].differing, 64U * 48U / 8U) << kind << " " << steps[k];
        }
        EXPECT_GT(g.depthDifferingPixels, 0U) << "llvmpipe interpole la profondeur sans l'arrondi au 1/256 de pixel";
        EXPECT_LE(g.depthMaxAbsolute, 1e-3) << kind;
    }
}

TEST(X86GbufferTest, TargetsDepthAndCullingGiveTheExpectedImagesInEveryMode) {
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
            auto r = runSystem(load(std::string("gbuffer-") + kind), cfg);
            ASSERT_TRUE(r);
            EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
            EXPECT_EQ(r.value().output, kGbufferOutput) << kind << " " << m.name << " jit " << jit;
            const gpu::GpuReport g = processor->report();
            EXPECT_EQ(g.rdnaGraphicsLoaded, 4U);
            EXPECT_EQ(g.rdnaDraws, 5U);
            EXPECT_EQ(g.rdnaDrawsMrt, 5U);
            EXPECT_EQ(g.rdnaCulledDraws, 4U);
            EXPECT_EQ(g.rdnaIndexedDraws, 5U);
            EXPECT_EQ(g.rdnaTriangles, 720U);
            const gpu::ClipStats& c = g.clipReference;
            EXPECT_EQ(c.triangles, kGbufferClip.triangles);
            EXPECT_EQ(c.inside, kGbufferClip.inside);
            EXPECT_EQ(c.clipped, kGbufferClip.clipped);
            EXPECT_EQ(c.produced, kGbufferClip.produced);
            EXPECT_EQ(c.rejected, kGbufferClip.rejected);
            EXPECT_EQ(c.dropped, kGbufferClip.dropped);
            EXPECT_EQ(c.culled, kGbufferClip.culled);
            EXPECT_EQ(g.rejected, 5U);
            ASSERT_EQ(g.errors.size(), 5U);
            EXPECT_NE(g.errors[0].find("cible 1 liee, le shader de pixels 3 n'exporte pas mrt1"), std::string::npos);
            EXPECT_NE(g.errors[1].find("la surface 0 serait les cibles 0 et 3"), std::string::npos);
            EXPECT_NE(g.errors[2].find("cible 3 de 32x32, la premiere cible fait 64x48"), std::string::npos);
            EXPECT_NE(g.errors[3].find("aucune cible de couleur"), std::string::npos);
            EXPECT_NE(g.errors[4].find("etat 0x1000 inconnu"), std::string::npos);
        }
    }
}

// Compare mode: every bound target and the depth of Vulkan (llvmpipe here) against the reference after each
// draw. The bounds are those measured on llvmpipe; the primitive counts are compared exactly there: every culled
// draw of gbuffer has vertices outside the view volume, so llvmpipe leaves its culled triangles out of its count.
TEST(X86GbufferTest, VulkanTargetsAndDepthAreMeasured) {
    if (auto v = gpu::VulkanGpu::create(); !v) GTEST_SKIP() << v.error();
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("gbuffer-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kGbufferOutput) << kind;  // the guest reads the reference images
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.differingPixelsExact, 0U) << kind;
        ASSERT_EQ(g.history.size(), 11U);  // load, 5 scenes, 5 refusals
        const char* const steps[] = {"G-buffer", "8 cibles", "faces arriere", "faces avant horaires", "sans mrt2"};
        for (unsigned k = 0; k < 5; ++k) {
            const auto& h = g.history[1 + k];
            std::cout << std::format("[ gbuffer ] {} : {} : couleur {} pixel(s) different(s), ecart max {} ; profondeur "
                                     "{} pixel(s) different(s), {} ulp au plus\n",
                                     kind, steps[k], h.differing, h.maxDifference, h.depthDiffering, h.depthMaxUlp);
        }
        std::cout << std::format("[ gbuffer ] {} : profondeur : {} pixel(s) different(s), {:.3g} en valeur absolue au plus\n",
                                 kind, g.depthDifferingPixels, g.depthMaxAbsolute);
        EXPECT_EQ(g.clipReference.triangles, kGbufferClip.triangles) << kind;
        EXPECT_EQ(g.clipReference.culled, kGbufferClip.culled) << kind;
        if (g.vulkanStatistics) {
            EXPECT_EQ(g.vulkanClippingInvocations, kGbufferClip.triangles) << kind;
            std::cout << std::format("[ gbuffer ] {} : statistiques Vulkan : {} primitive(s) entree(s), {} sortie(s) ; "
                                     "reference : {} entier(s) + {} issu(s) du decoupage - {} elimine(s)\n",
                                     kind, g.vulkanClippingInvocations, g.vulkanClippingPrimitives, kGbufferClip.inside,
                                     kGbufferClip.produced, kGbufferClip.culled);
        }
        if (g.device.find("llvmpipe") == std::string::npos) continue;
        if (g.vulkanStatistics) {
            EXPECT_EQ(g.vulkanClippingPrimitives, kGbufferClip.inside + kGbufferClip.produced - kGbufferClip.culled) << kind;
        }
        for (unsigned k = 0; k < 5; ++k) {
            EXPECT_LE(g.history[1 + k].maxDifference, 3U) << kind << " " << steps[k];
            EXPECT_LE(g.history[1 + k].differing, 64U * 48U * 8U / 50U) << kind << " " << steps[k];
        }
        EXPECT_LE(g.depthMaxAbsolute, 8e-3) << kind;  // mrtz = 1.5 u - 0.25: 1.5 times the gap of the interpolated u
    }
}

TEST(X86GpuTest, WithoutCommandProcessorTheCallIsRefused) {
    SystemConfig cfg;
    cfg.cores = 1;
    auto r = runSystem(load("gpu-static"), cfg);
    ASSERT_TRUE(r);
    EXPECT_EQ(r.value().output.rfind("soumission 1 : -38\n", 0), 0U) << r.value().output;
}

TEST(X86SamplingTest, SamplersGiveTheExpectedImagesInEveryMode) {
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
            auto r = runSystem(load(std::string("sampling-") + kind), cfg);
            ASSERT_TRUE(r);
            EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
            EXPECT_EQ(r.value().output, kSamplingOutput) << kind << " " << m.name << " jit " << jit;
            const gpu::GpuReport g = processor->report();
            EXPECT_EQ(g.rdnaGraphicsLoaded, 3U);
            EXPECT_EQ(g.rdnaDraws, 93U);  // 90 squares, 3 scenes of 20 triangles
            EXPECT_EQ(g.rdnaTriangles, 240U);
            EXPECT_EQ(g.rejected, 4U);
            ASSERT_EQ(g.errors.size(), 4U);
            EXPECT_NE(g.errors[0].find("texture 0 : adressage 3 inconnu"), std::string::npos);
            EXPECT_NE(g.errors[1].find("texture 0 : bits 31 a 18 non nuls (0x00040003)"), std::string::npos);
            EXPECT_NE(g.errors[2].find("echantillonnage et mode quad entier reserves aux shaders de pixels a export"), std::string::npos);
            EXPECT_NE(g.errors[3].find("descripteur ou echantillonneur ecrit par le programme (s5)"), std::string::npos);
        }
    }
}

// Compare mode: Vulkan's sampler (llvmpipe here) against the reference after each draw. Measured on llvmpipe
// (docs/gpu-rdna.md section 13): the nearest filter gives the reference's texels except exactly on the texel edges
// with the mirrored repeat (llvmpipe mirrors the coordinate, not the texel index); the bilinear filter differs by
// 1 at most; beyond 2^30 texels, infinite or NaN coordinates are not defined by Vulkan (measured, not bounded).
TEST(X86SamplingTest, VulkanSamplerIsMeasured) {
    if (auto v = gpu::VulkanGpu::create(); !v) GTEST_SKIP() << v.error();
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("sampling-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kSamplingOutput) << kind;  // the guest reads the reference images
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.differingPixelsExact, 0U) << kind;
        ASSERT_EQ(g.history.size(), 1U + 93U + 4U);  // load, 93 draws, 4 refusals
        const char* const sets[] = {"agrandie", "reduite", "bords des texels", "au-dela de 2^30, infinies", "NaN"};
        for (unsigned filter = 0; filter < 2; ++filter) {
            for (unsigned set = 0; set < 5; ++set) {
                uint64_t differing = 0, mirrorDiffering = 0;
                unsigned maxDifference = 0, maxMirror = 0;
                for (unsigned a = 0; a < 9; ++a) {
                    const auto& h = g.history[1 + 45 * filter + 9 * set + a];
                    const bool mirror = a / 3 == 2 || a % 3 == 2;  // addressing of u = a / 3, of v = a % 3
                    if (mirror && set == 2 && filter == 0) {
                        mirrorDiffering += h.differing;
                        maxMirror = std::max(maxMirror, h.maxDifference);
                    } else {
                        differing += h.differing;
                        maxDifference = std::max(maxDifference, h.maxDifference);
                    }
                }
                std::cout << std::format("[ sampling ] {} : {} , {} : {} pixel(s) different(s), ecart max {}{}\n", kind,
                                         filter ? "bilineaire" : "plus proche", sets[set], differing + mirrorDiffering,
                                         std::max(maxDifference, maxMirror),
                                         mirrorDiffering ? std::format(" (dont {} en repetition miroir, ecart max {})", mirrorDiffering, maxMirror)
                                                         : std::string{});
                if (g.device.find("llvmpipe") == std::string::npos || set >= 3) continue;
                if (filter == 0) {
                    EXPECT_EQ(differing, 0U) << kind << " " << sets[set];
                } else {
                    EXPECT_LE(maxDifference, 1U) << kind << " " << sets[set];
                }
            }
        }
        uint64_t uv = 0;
        unsigned uvMax = 0;
        for (unsigned k = 0; k < 3; ++k) {
            uv += g.history[91 + k].differing;
            uvMax = std::max(uvMax, g.history[91 + k].maxDifference);
        }
        std::cout << std::format("[ sampling ] {} : image_sample_l / _lz (perspective) : {} pixel(s) different(s), ecart max {}\n", kind, uv,
                                 uvMax);
    }
}

TEST(X86MipmapsTest, LevelsGiveTheExpectedImagesInEveryMode) {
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
            auto r = runSystem(load(std::string("mipmaps-") + kind), cfg);
            ASSERT_TRUE(r);
            EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
            EXPECT_EQ(r.value().output, kMipmapsOutput) << kind << " " << m.name << " jit " << jit;
            const gpu::GpuReport g = processor->report();
            EXPECT_EQ(g.rdnaGraphicsLoaded, 5U);
            EXPECT_EQ(g.rdnaDraws, 56U);  // 32 squares, 16 scenes of 20 triangles, 8 squares at the thresholds
            EXPECT_EQ(g.rdnaTriangles, 400U);
            EXPECT_EQ(g.rejected, 3U);
            ASSERT_EQ(g.errors.size(), 3U);
            EXPECT_NE(g.errors[0].find("texture 0 : 3 niveaux empiles ne remplissent pas exactement la surface 3 (32 x 47)"), std::string::npos);
            EXPECT_NE(g.errors[1].find("texture 0 : 5 niveaux pour un niveau 0 de 4 x 4 (au plus 3)"), std::string::npos);
            EXPECT_NE(g.errors[2].find("texture 0 : bits 31 a 18 non nuls (0x00054003)"), std::string::npos);
        }
    }
}

// Compare mode: Vulkan's levels of detail (llvmpipe here) against the reference after each draw, measured
// (docs/gpu-rdna.md section 15): a given level of detail (image_sample_l, _lz) differs by the filters alone (1 at
// most on llvmpipe); the implicit one by the level of detail llvmpipe computes (approximate between levels).
TEST(X86MipmapsTest, VulkanLevelsOfDetailAreMeasured) {
    if (auto v = gpu::VulkanGpu::create(); !v) GTEST_SKIP() << v.error();
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("mipmaps-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kMipmapsOutput) << kind;  // the guest reads the reference images
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.differingPixelsExact, 0U) << kind;
        ASSERT_EQ(g.history.size(), 1U + 56U + 3U);  // load, 56 draws, 3 refusals
        struct Group {
            const char* what;
            unsigned first, count;
        };
        const Group groups[] = {{"carre, niveau le plus proche (4 LOD x 4 etats)", 1, 16},
                                {"carre, lineaire entre niveaux (4 LOD x 4 etats)", 17, 16},
                                {"image_sample, LOD implicite (perspective, 8 dessins)", 33, 8},
                                {"image_sample_b (6 dessins)", 41, 6},
                                {"image_sample_l / _lz (2 dessins)", 47, 2},
                                {"carre aux seuils du niveau le plus proche (8 dessins)", 49, 8}};
        if (std::getenv("PS5V_MIP_DETAIL")) {
            for (unsigned k = 1; k < 57; ++k) std::cout << std::format("[ mipmaps ] dessin {} : {} pixel(s) different(s), ecart max {}\n", k, g.history[k].differing, g.history[k].maxDifference);
        }
        for (const Group& gr : groups) {
            uint64_t differing = 0;
            unsigned maxDifference = 0;
            for (unsigned k = 0; k < gr.count; ++k) {
                differing += g.history[gr.first + k].differing;
                maxDifference = std::max(maxDifference, g.history[gr.first + k].maxDifference);
            }
            std::cout << std::format("[ mipmaps ] {} : {} : {} pixel(s) different(s), ecart max {}\n", kind, gr.what, differing, maxDifference);
            if (g.device.find("llvmpipe") != std::string::npos && gr.first == 47) {
                EXPECT_LE(maxDifference, 1U) << kind;
            }
        }
    }
}

TEST(X86DerivativesTest, QuadExchangesGiveTheExpectedImagesInEveryMode) {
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
            auto r = runSystem(load(std::string("derivatives-") + kind), cfg);
            ASSERT_TRUE(r);
            EXPECT_EQ(r.value().stop.reason, StopReason::Exited) << r.value().stop.message;
            EXPECT_EQ(r.value().output, kDerivativesOutput) << kind << " " << m.name << " jit " << jit;
            const gpu::GpuReport g = processor->report();
            EXPECT_EQ(g.rdnaGraphicsLoaded, 4U);
            EXPECT_EQ(g.rdnaDraws, 19U);  // 2 with DRAW_RDNA_MRT, 1 ds_swizzle, 16 image_sample_d
            EXPECT_EQ(g.rdnaDrawsMrt, 2U);
            EXPECT_EQ(g.rdnaTriangles, 434U);
            EXPECT_EQ(g.clipReference.clipped, 19U);  // the draws on 4 targets: no guard band
            EXPECT_EQ(g.rejected, 3U);
            ASSERT_EQ(g.errors.size(), 3U);
            EXPECT_NE(g.errors[0].find("n'echange des valeurs qu'entre les voies d'un quad"), std::string::npos);
            EXPECT_NE(g.errors[1].find("branchement dans un shader de pixels qui echange des valeurs"), std::string::npos);
            EXPECT_NE(g.errors[2].find("row_mask ou bank_mask partiel"), std::string::npos);
        }
    }
}

// Compare mode: the quad operations of Vulkan (llvmpipe here) against the reference after each submission
// (docs/gpu-rdna.md section 16): the square's derivatives and the exchanges in exact mode identical; the coarse
// derivatives of u interpolated in perspective and image_sample_d (llvmpipe's level of detail) measured.
TEST(X86DerivativesTest, VulkanQuadOperationsAreCompared) {
    auto v = gpu::VulkanGpu::create();
    if (!v) {
        GTEST_SKIP() << v.error();
    }
    if (!v.value()->quadOperations()) {
        GTEST_SKIP() << "Vulkan sans operations de quad en fragment";
    }
    for (const char* kind : {"static", "pie"}) {
        auto processor = gpu::CommandProcessor::create(gpu::Mode::Compare).value();
        SystemConfig cfg;
        cfg.cores = 2;
        cfg.gpu = processor.get();
        auto r = runSystem(load(std::string("derivatives-") + kind), cfg);
        ASSERT_TRUE(r);
        EXPECT_EQ(r.value().output, kDerivativesOutput) << kind;  // the guest reads the reference images
        const gpu::GpuReport g = processor->report();
        EXPECT_EQ(g.differingPixelsExact, 0U) << kind;
        // Load, 2 x (draw on 4 targets + 3 read backs), ds_swizzle, 12 + 4 image_sample_d, 3 refusals.
        ASSERT_EQ(g.history.size(), 29U);
        struct Group {
            const char* what;
            unsigned first, count;
            bool identical;
        };
        const Group groups[] = {{"carre, derivees de f et de u (4 cibles)", 1, 1, true},
                                {"perspective, derivees de f et de u (4 cibles)", 5, 1, false},
                                {"ds_swizzle et DPP en mode exact", 9, 1, true},
                                {"image_sample_d, derivees constantes (12 dessins)", 10, 12, false},
                                {"image_sample_d, derivees fines (4 dessins)", 22, 4, false}};
        for (const Group& gr : groups) {
            uint64_t differing = 0;
            unsigned maxDifference = 0;
            for (unsigned k = 0; k < gr.count; ++k) {
                differing += g.history[gr.first + k].differing;
                maxDifference = std::max(maxDifference, g.history[gr.first + k].maxDifference);
            }
            std::cout << std::format("[ derivatives ] {} : {} : {} pixel(s) different(s), ecart max {}\n", kind, gr.what, differing, maxDifference);
            if (gr.identical) {
                EXPECT_EQ(differing, 0U) << kind << " : " << gr.what;
            } else if (gr.first >= 10) {
                // image_sample_d: at most 2 measured on llvmpipe (filters, position between levels); a wrong level of
                // detail gives colours of another level (243 measured with the derivatives of another axis).
                EXPECT_LE(maxDifference, 16U) << kind << " : " << gr.what;
            }
        }
    }
}
