#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Logger.h"

namespace ps5v {

// Small INI reader/writer: [section], key = value, ';' or '#' comments.
// Keys and sections are case-sensitive; insertion order is preserved on save.
class IniDocument {
public:
    // Parses text. Malformed lines are reported in `errors` (with line numbers) and skipped.
    static IniDocument parse(std::string_view text, std::vector<std::string>* errors = nullptr);

    [[nodiscard]] std::optional<std::string> get(std::string_view section, std::string_view key) const;
    void set(const std::string& section, const std::string& key, const std::string& value);
    [[nodiscard]] std::vector<std::string> sections() const;
    [[nodiscard]] std::vector<std::string> keys(std::string_view section) const;
    [[nodiscard]] std::string toString() const;

private:
    struct Section {
        std::string name;
        std::vector<std::pair<std::string, std::string>> entries;
    };
    Section* findSection(std::string_view name);
    [[nodiscard]] const Section* findSection(std::string_view name) const;

    std::vector<Section> sections_;
};

enum class RenderBackendChoice : uint8_t { Auto, Vulkan, Software };
std::string_view toString(RenderBackendChoice choice);
std::optional<RenderBackendChoice> parseRenderBackend(std::string_view text);

// Every user-tunable setting with its default value. Ranges are enforced by
// validateConfig(); see docs/architecture.md for the meaning of each field.
struct EmulatorConfig {
    // [memory]
    uint32_t ramSizeMiB = 16;  // guest RAM, 1..1024 MiB
    bool largePages = true;    // try large host pages for guest RAM (falls back silently)
    bool lockGuestMemory = false;  // keep guest RAM resident (may need OS rights / quotas)
    // [cpu]
    uint64_t cpuFrequencyHz = 20'000'000;  // guest clock target; 0 = unthrottled
    bool instructionTrace = false;          // keep a ring buffer of executed instructions
    uint32_t traceDepth = 256;              // entries kept by the trace buffer, 16..65536
    uint64_t randomSeed = 0x5EED;           // seed of the deterministic RANDOM syscall
    uint32_t guestCores = 1;                // guest cores 1..8 (each runs on its own host thread)
    uint32_t smpQuantum = 10'000;           // cycles between core synchronisations, 1000..1000000
    // [host]
    std::string threadPriority = "above_normal";  // normal | above_normal | high
    bool disablePowerThrottling = true;           // keep emulation threads off "eco" scheduling
    bool pinThreads = false;                      // hard affinity instead of a scheduler hint
    // [video]
    uint32_t refreshRateHz = 60;  // guest VSync rate, 1..240
    RenderBackendChoice renderBackend = RenderBackendChoice::Auto;
    std::string gpuDevice = "auto";  // Vulkan device name, or "auto" (best discrete GPU)
    // [input]
    bool keyboardAsGamepad = true;
    uint32_t stickDeadzonePercent = 10;  // 0..50
    // [logging]
    LogLevel logLevel = LogLevel::Info;
    bool logToFile = true;
    // [paths]
    std::string homebrewDirectory;  // empty = <executable dir>/homebrew
};

// Clamps out-of-range values and returns one message per correction.
std::vector<std::string> validateConfig(EmulatorConfig& config);

EmulatorConfig configFromIni(const IniDocument& ini, std::vector<std::string>& warnings);
IniDocument configToIni(const EmulatorConfig& config);

struct ConfigLoadResult {
    EmulatorConfig config;
    std::vector<std::string> warnings;
    bool fileFound = false;
};

// Missing file -> defaults (fileFound=false). Parse problems -> warnings, never exceptions.
ConfigLoadResult loadConfigFile(const std::filesystem::path& path);
bool saveConfigFile(const EmulatorConfig& config, const std::filesystem::path& path, std::string* error);

}  // namespace ps5v
