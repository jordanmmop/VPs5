#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "emulator/system/QuantumRunner.h"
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

SystemRunResult runOk(const std::string& name, unsigned cores, bool parallel, uint64_t quantum = 20000) {
    SystemConfig cfg;
    cfg.cores = cores;
    cfg.parallel = parallel;
    cfg.quantum = quantum;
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
};
const Configuration kConfigurations[] = {{1, false, 20000}, {4, false, 997}, {2, true, 20000}, {4, true, 100}, {8, true, 5000}};

}  // namespace

TEST(X86SystemTest, ProgramsGiveTheExactOutputOnEveryConfiguration) {
    for (const Expected& e : kPrograms) {
        for (const char* kind : {"static", "pie"}) {
            for (const Configuration& c : kConfigurations) {
                // The heavy measurement program: parallel configurations only (test duration).
                if (std::string(e.program) == "parallel" && (!c.parallel || c.cores < 4)) continue;
                const std::string name = std::string(e.program) + "-" + kind;
                const SystemRunResult r = runOk(name, c.cores, c.parallel, c.quantum);
                EXPECT_EQ(r.stop.reason, StopReason::Exited)
                    << name << " (" << c.cores << " coeurs) : " << r.stop.message;
                EXPECT_EQ(r.stop.exitCode, 0) << name;
                EXPECT_EQ(r.output, e.output) << name << " (" << c.cores << " coeurs, parallele " << c.parallel << ")";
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
    const SystemRunResult r = runOk("parallel-static", 4, true);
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

TEST(X86SystemTest, DeadlockIsDetectedAndExplained) {
    const SystemRunResult r = runOk("deadlock-static", 2, true);
    EXPECT_EQ(r.stop.reason, StopReason::Fault);
    EXPECT_NE(r.stop.message.find("interblocage"), std::string::npos) << r.stop.message;
    EXPECT_NE(r.stop.message.find("le thread 1 attend la fin du thread 2"), std::string::npos) << r.stop.message;
    EXPECT_NE(r.stop.message.find("le thread 2 attend le futex"), std::string::npos) << r.stop.message;
    EXPECT_EQ(r.output, "attente du thread\n");
}

TEST(X86SystemTest, AFaultInASecondaryThreadStopsTheProcess) {
    const SystemRunResult r = runOk("threadfault-pie", 4, true);
    EXPECT_EQ(r.stop.reason, StopReason::Fault);
    EXPECT_EQ(r.stopThread, 2U);
    EXPECT_EQ(r.stop.message.rfind("thread 2 : ", 0), 0U) << r.stop.message;
    EXPECT_NE(r.stop.message.find("a 0x00000020"), std::string::npos) << r.stop.message;
    EXPECT_EQ(r.threads[1].state, "a provoque l'arret");
}

TEST(X86SystemTest, EveryErrorPathOfTheAbiReturnsItsCode) {
    const SystemRunResult r = runOk("syscalls-static", 2, true);
    EXPECT_EQ(r.output,
              "thread_id : 1\ncore_count >= 1 : 1\njoin de soi-meme : 35\njoin d'un thread inexistant : 3\n"
              "futex_wait non aligne : 14\nfutex_wait valeur differente : 11\nfutex_wake sans attente : 0\n"
              "set_fs_base hors espace : 22\nprotect hors region : 22\nmap droits invalides : 22\n"
              "join d'un thread : 42\nsecond join du meme thread : 42\nappel inconnu :\n");
    EXPECT_EQ(r.stop.reason, StopReason::Fault);
    EXPECT_NE(r.stop.message.find("appel systeme 99 inconnu"), std::string::npos) << r.stop.message;
}

TEST(X86SystemTest, InstructionBudgetIsExactWithSeveralCores) {
    SystemConfig cfg;
    cfg.cores = 4;
    cfg.maxInstructions = 123457;
    auto r = runSystem(load("parallel-pie"), cfg);
    ASSERT_TRUE(r);
    EXPECT_EQ(r.value().stop.reason, StopReason::InstructionLimit);
    EXPECT_EQ(r.value().instructions, 123457U);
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
