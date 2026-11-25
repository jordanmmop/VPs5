// Runs every tests/homebrew/*.pvxasm program and checks it against the
// expectations written in its header comments:
//   ; @expect-exit: N         program must call SYS_EXIT with code N
//   ; @expect-output: TEXT    expected console output (\n escapes; lines are concatenated)
//   ; @expect-fault: VECTOR   program must stop on an unhandled exception with this vector
//   ; @expect-frames: N       at least N frames presented, no fault (endless graphics demos)
//   ; @max-cycles: N          guest cycle budget (default 50 000 000)

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "emulator/system/Machine.h"
#include "storage/ProgramLibrary.h"

namespace fs = std::filesystem;
using namespace ps5v;
using namespace ps5v::emu;

namespace {

struct Expectations {
    std::optional<int64_t> exitCode;
    std::optional<std::string> output;
    std::optional<unsigned> faultVector;
    std::optional<uint64_t> minFrames;
    uint64_t maxCycles = 50'000'000;
};

std::string unescape(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char n = s[++i];
            out.push_back(n == 'n' ? '\n' : n == 't' ? '\t' : n);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

Expectations parseExpectations(const fs::path& file) {
    Expectations e;
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto value = [&](const std::string& key) -> std::optional<std::string> {
            const std::string tag = "; @" + key + ": ";
            if (line.rfind(tag, 0) != 0) return std::nullopt;
            return line.substr(tag.size());
        };
        if (auto v = value("expect-exit")) e.exitCode = std::stoll(*v);
        if (auto v = value("expect-output")) e.output = e.output.value_or("") + unescape(*v);
        if (auto v = value("expect-fault")) e.faultVector = static_cast<unsigned>(std::stoul(*v));
        if (auto v = value("expect-frames")) e.minFrames = std::stoull(*v);
        if (auto v = value("max-cycles")) e.maxCycles = std::stoull(*v);
    }
    return e;
}

struct HomebrewCase {
    std::string file;
    unsigned cores;  // every program must also work on a multi-core machine
};

std::vector<HomebrewCase> homebrewCases() {
    std::vector<std::string> names;
    for (const auto& entry : fs::directory_iterator(PS5V_HOMEBREW_DIR)) {
        if (entry.path().extension() == ".pvxasm") names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    std::vector<HomebrewCase> cases;
    for (const auto& n : names) {
        cases.push_back({n, 1});
        cases.push_back({n, 4});
    }
    return cases;
}

class HomebrewTest : public ::testing::TestWithParam<HomebrewCase> {};

}  // namespace

TEST_P(HomebrewTest, MeetsItsExpectations) {
    const fs::path file = fs::path(PS5V_HOMEBREW_DIR) / GetParam().file;
    const Expectations expect = parseExpectations(file);
    ASSERT_TRUE(expect.exitCode || expect.faultVector || expect.minFrames)
        << GetParam().file << " ne declare aucune attente (@expect-exit / @expect-fault / @expect-frames)";

    auto image = storage::loadProgramFile(file);
    ASSERT_TRUE(image) << image.error();
    EXPECT_FALSE(image.value().title.empty()) << "chaque programme de test doit avoir un .title";

    MachineConfig config;
    config.cores = GetParam().cores;
    config.parallel = config.cores > 1;
    Machine machine(config);
    ASSERT_EQ(machine.load(image.value()), "");
    const RunResult result = machine.run(expect.maxCycles);

    if (expect.exitCode) {
        ASSERT_EQ(result.reason, StopReason::Exited) << machine.cpu().fault().description;
        EXPECT_EQ(machine.cpu().exitCode(), *expect.exitCode);
    }
    if (expect.faultVector) {
        ASSERT_EQ(result.reason, StopReason::Faulted);
        EXPECT_EQ(machine.cpu().fault().vector, *expect.faultVector);
    }
    if (expect.minFrames) {
        EXPECT_NE(result.reason, StopReason::Faulted) << machine.cpu().fault().description;
        EXPECT_GE(machine.video().presentedCount(), *expect.minFrames);
    }
    if (expect.output) {
        EXPECT_EQ(machine.console().output(), *expect.output);
    }
}

INSTANTIATE_TEST_SUITE_P(Programs, HomebrewTest, ::testing::ValuesIn(homebrewCases()),
                         [](const ::testing::TestParamInfo<HomebrewCase>& param) {
                             std::string name = fs::path(param.param.file).stem().string() + "_" +
                                                std::to_string(param.param.cores) + "coeurs";
                             for (char& c : name) {
                                 if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
                             }
                             return name;
                         });
