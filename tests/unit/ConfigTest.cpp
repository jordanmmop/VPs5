#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "core/Config.h"

using namespace ps5v;

TEST(IniDocumentTest, ParsesSectionsCommentsAndQuotes) {
    std::vector<std::string> errors;
    const auto ini = IniDocument::parse(
        "; commentaire\n"
        "global = 1\n"
        "[cpu]\n"
        "  frequency_hz = 1000   ; commentaire en fin de ligne\n"
        "# autre commentaire\n"
        "name = \"avec espaces\"\n"
        "[video]\r\n"
        "backend=vulkan\r\n",
        &errors);
    EXPECT_TRUE(errors.empty());
    EXPECT_EQ(ini.get("", "global"), "1");
    EXPECT_EQ(ini.get("cpu", "frequency_hz"), "1000");
    EXPECT_EQ(ini.get("cpu", "name"), "avec espaces");
    EXPECT_EQ(ini.get("video", "backend"), "vulkan");
    EXPECT_FALSE(ini.get("video", "absent").has_value());
    EXPECT_FALSE(ini.get("absente", "x").has_value());
}

TEST(IniDocumentTest, ReportsMalformedLinesWithLineNumbers) {
    std::vector<std::string> errors;
    const auto ini = IniDocument::parse("[ok]\nsans egal\n[casse\n= valeur\nk = v\n", &errors);
    ASSERT_EQ(errors.size(), 3U);
    EXPECT_NE(errors[0].find("ligne 2"), std::string::npos);
    EXPECT_NE(errors[1].find("ligne 3"), std::string::npos);
    EXPECT_NE(errors[2].find("ligne 4"), std::string::npos);
    EXPECT_EQ(ini.get("ok", "k"), "v");
}

TEST(IniDocumentTest, RoundTripsThroughText) {
    IniDocument a;
    a.set("s1", "k1", "v1");
    a.set("s2", "k2", "v2");
    a.set("s1", "k1", "remplace");
    const auto b = IniDocument::parse(a.toString());
    EXPECT_EQ(b.get("s1", "k1"), "remplace");
    EXPECT_EQ(b.get("s2", "k2"), "v2");
    EXPECT_EQ(b.sections().size(), 2U);
}

TEST(EmulatorConfigTest, DefaultsAreValid) {
    EmulatorConfig c;
    EXPECT_TRUE(validateConfig(c).empty());
}

TEST(EmulatorConfigTest, ReadsTypedValuesAndWarnsOnInvalidOnes) {
    const auto ini = IniDocument::parse(
        "[memory]\nram_size_mib = 64\n"
        "[cpu]\nfrequency_hz = 0x1000\ninstruction_trace = oui\ntrace_depth = abc\n"
        "[video]\nbackend = logiciel\nrefresh_rate_hz = 1000\n"
        "[logging]\nlevel = debug\n");
    std::vector<std::string> warnings;
    const EmulatorConfig c = configFromIni(ini, warnings);
    EXPECT_EQ(c.ramSizeMiB, 64U);
    EXPECT_EQ(c.cpuFrequencyHz, 0x1000U);
    EXPECT_TRUE(c.instructionTrace);
    EXPECT_EQ(c.traceDepth, EmulatorConfig{}.traceDepth);  // invalid -> default kept
    EXPECT_EQ(c.renderBackend, RenderBackendChoice::Software);
    EXPECT_EQ(c.refreshRateHz, 240U);  // clamped
    EXPECT_EQ(c.logLevel, LogLevel::Debug);
    EXPECT_EQ(warnings.size(), 2U);  // trace_depth parse error + refresh clamp
}

TEST(EmulatorConfigTest, ZeroFrequencyMeansUnthrottledAndIsAccepted) {
    EmulatorConfig c;
    c.cpuFrequencyHz = 0;
    EXPECT_TRUE(validateConfig(c).empty());
    c.cpuFrequencyHz = 10;  // below 1 kHz
    EXPECT_EQ(validateConfig(c).size(), 1U);
    EXPECT_EQ(c.cpuFrequencyHz, 1000U);
}

TEST(EmulatorConfigTest, SavesAndLoadsFile) {
    const auto dir = std::filesystem::temp_directory_path() / "ps5v_config_test";
    const auto path = dir / "ps5virtual.ini";
    EmulatorConfig c;
    c.ramSizeMiB = 32;
    c.cpuFrequencyHz = 5'000'000;
    c.renderBackend = RenderBackendChoice::Vulkan;
    c.homebrewDirectory = "C:/chemin avec espaces/homebrew";
    std::string error;
    ASSERT_TRUE(saveConfigFile(c, path, &error)) << error;

    const ConfigLoadResult r = loadConfigFile(path);
    EXPECT_TRUE(r.fileFound);
    EXPECT_TRUE(r.warnings.empty());
    EXPECT_EQ(r.config.ramSizeMiB, 32U);
    EXPECT_EQ(r.config.cpuFrequencyHz, 5'000'000U);
    EXPECT_EQ(r.config.renderBackend, RenderBackendChoice::Vulkan);
    EXPECT_EQ(r.config.homebrewDirectory, c.homebrewDirectory);
    std::filesystem::remove_all(dir);
}

TEST(EmulatorConfigTest, MissingFileGivesDefaults) {
    const ConfigLoadResult r = loadConfigFile("/chemin/qui/n/existe/pas.ini");
    EXPECT_FALSE(r.fileFound);
    EXPECT_EQ(r.config.ramSizeMiB, EmulatorConfig{}.ramSizeMiB);
}

TEST(EmulatorConfigTest, HardwareFieldsRoundTripAndAreValidated) {
    EmulatorConfig c;
    c.guestCores = 6;
    c.threadPriority = "high";
    c.pinThreads = true;
    c.largePages = false;
    c.lockGuestMemory = true;
    c.gpuDevice = "NVIDIA GeForce RTX 4070";
    std::vector<std::string> warnings;
    const EmulatorConfig back = configFromIni(configToIni(c), warnings);
    EXPECT_TRUE(warnings.empty());
    EXPECT_EQ(back.guestCores, 6U);
    EXPECT_EQ(back.threadPriority, "high");
    EXPECT_TRUE(back.pinThreads);
    EXPECT_FALSE(back.largePages);
    EXPECT_TRUE(back.lockGuestMemory);
    EXPECT_EQ(back.gpuDevice, "NVIDIA GeForce RTX 4070");

    EmulatorConfig bad;
    bad.guestCores = 64;
    bad.threadPriority = "realtime";
    bad.smpQuantum = 10;
    EXPECT_EQ(validateConfig(bad).size(), 3U);
    EXPECT_EQ(bad.guestCores, 8U);
    EXPECT_EQ(bad.threadPriority, "above_normal");
    EXPECT_EQ(bad.smpQuantum, 1000U);
}
