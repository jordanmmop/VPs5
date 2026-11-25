#include "core/Config.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <fstream>
#include <limits>
#include <sstream>

namespace ps5v {
namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::string toLower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::optional<uint64_t> parseUnsigned(std::string_view text) {
    text = trim(text);
    int base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        text.remove_prefix(2);
    }
    // Allow digit separators: 20_000_000 or 20'000'000.
    std::string digits;
    for (char c : text) {
        if (c != '_' && c != '\'') digits.push_back(c);
    }
    if (digits.empty()) return std::nullopt;
    uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, base);
    if (ec != std::errc() || ptr != digits.data() + digits.size()) return std::nullopt;
    return value;
}

std::optional<bool> parseBool(std::string_view text) {
    const std::string v = toLower(trim(text));
    if (v == "1" || v == "true" || v == "yes" || v == "on" || v == "oui") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off" || v == "non") return false;
    return std::nullopt;
}

template <typename T>
void readUnsigned(const IniDocument& ini, const char* section, const char* key, T& out,
                  std::vector<std::string>& warnings) {
    if (auto raw = ini.get(section, key)) {
        if (auto v = parseUnsigned(*raw); v && *v <= std::numeric_limits<T>::max()) {
            out = static_cast<T>(*v);
        } else {
            warnings.push_back(std::format("[{}] {} : valeur entiere invalide '{}' (defaut conserve)",
                                           section, key, *raw));
        }
    }
}

void readBool(const IniDocument& ini, const char* section, const char* key, bool& out,
              std::vector<std::string>& warnings) {
    if (auto raw = ini.get(section, key)) {
        if (auto v = parseBool(*raw)) {
            out = *v;
        } else {
            warnings.push_back(
                std::format("[{}] {} : booleen invalide '{}' (defaut conserve)", section, key, *raw));
        }
    }
}

template <typename T>
void clampField(T& value, T lo, T hi, const char* name, std::vector<std::string>& messages) {
    if (value < lo || value > hi) {
        const T clamped = std::clamp(value, lo, hi);
        messages.push_back(std::format("{} = {} hors limites [{}..{}], corrige en {}", name, value, lo, hi,
                                       clamped));
        value = clamped;
    }
}

}  // namespace

// --- IniDocument -------------------------------------------------------------
IniDocument IniDocument::parse(std::string_view text, std::vector<std::string>* errors) {
    IniDocument doc;
    std::string current;  // keys before any [section] go to the "" section
    std::size_t lineNo = 0;
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = (nl == std::string_view::npos) ? std::string_view{} : text.substr(nl + 1);
        ++lineNo;
        line = trim(line);
        if (line.empty() || line.front() == ';' || line.front() == '#') continue;
        if (line.front() == '[') {
            if (line.back() != ']' || line.size() < 3) {
                if (errors) errors->push_back(std::format("ligne {} : section mal formee", lineNo));
                continue;
            }
            current = std::string(trim(line.substr(1, line.size() - 2)));
            if (!doc.findSection(current)) doc.sections_.push_back({current, {}});
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos || trim(line.substr(0, eq)).empty()) {
            if (errors) errors->push_back(std::format("ligne {} : 'cle = valeur' attendu", lineNo));
            continue;
        }
        std::string_view value = trim(line.substr(eq + 1));
        // Strip an inline comment introduced by " ;" or " #".
        for (std::size_t i = 1; i < value.size(); ++i) {
            if ((value[i] == ';' || value[i] == '#') && std::isspace(static_cast<unsigned char>(value[i - 1]))) {
                value = trim(value.substr(0, i));
                break;
            }
        }
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
        }
        doc.set(current, std::string(trim(line.substr(0, eq))), std::string(value));
    }
    return doc;
}

IniDocument::Section* IniDocument::findSection(std::string_view name) {
    for (auto& s : sections_) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

const IniDocument::Section* IniDocument::findSection(std::string_view name) const {
    for (const auto& s : sections_) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

std::optional<std::string> IniDocument::get(std::string_view section, std::string_view key) const {
    const Section* s = findSection(section);
    if (!s) return std::nullopt;
    for (const auto& [k, v] : s->entries) {
        if (k == key) return v;
    }
    return std::nullopt;
}

void IniDocument::set(const std::string& section, const std::string& key, const std::string& value) {
    Section* s = findSection(section);
    if (!s) {
        sections_.push_back({section, {}});
        s = &sections_.back();
    }
    for (auto& [k, v] : s->entries) {
        if (k == key) {
            v = value;
            return;
        }
    }
    s->entries.emplace_back(key, value);
}

std::vector<std::string> IniDocument::sections() const {
    std::vector<std::string> out;
    for (const auto& s : sections_) out.push_back(s.name);
    return out;
}

std::vector<std::string> IniDocument::keys(std::string_view section) const {
    std::vector<std::string> out;
    if (const Section* s = findSection(section)) {
        for (const auto& [k, v] : s->entries) out.push_back(k);
    }
    return out;
}

std::string IniDocument::toString() const {
    std::ostringstream os;
    bool first = true;
    for (const auto& s : sections_) {
        if (!first) os << '\n';
        first = false;
        if (!s.name.empty()) os << '[' << s.name << "]\n";
        for (const auto& [k, v] : s.entries) os << k << " = " << v << '\n';
    }
    return os.str();
}

// --- EmulatorConfig ------------------------------------------------------------
std::string_view toString(RenderBackendChoice choice) {
    switch (choice) {
        case RenderBackendChoice::Auto: return "auto";
        case RenderBackendChoice::Vulkan: return "vulkan";
        case RenderBackendChoice::Software: return "software";
    }
    return "auto";
}

std::optional<RenderBackendChoice> parseRenderBackend(std::string_view text) {
    const std::string v = toLower(trim(text));
    if (v == "auto") return RenderBackendChoice::Auto;
    if (v == "vulkan") return RenderBackendChoice::Vulkan;
    if (v == "software" || v == "logiciel") return RenderBackendChoice::Software;
    return std::nullopt;
}

std::vector<std::string> validateConfig(EmulatorConfig& c) {
    std::vector<std::string> m;
    clampField<uint32_t>(c.ramSizeMiB, 1, 1024, "memory.ram_size_mib", m);
    if (c.cpuFrequencyHz != 0) {
        clampField<uint64_t>(c.cpuFrequencyHz, 1'000, 4'000'000'000ULL, "cpu.frequency_hz", m);
    }
    clampField<uint32_t>(c.traceDepth, 16, 65'536, "cpu.trace_depth", m);
    clampField<uint32_t>(c.refreshRateHz, 1, 240, "video.refresh_rate_hz", m);
    clampField<uint32_t>(c.stickDeadzonePercent, 0, 50, "input.stick_deadzone_percent", m);
    clampField<uint32_t>(c.guestCores, 1, 8, "cpu.cores", m);
    clampField<uint32_t>(c.smpQuantum, 1'000, 1'000'000, "cpu.smp_quantum", m);
    if (c.threadPriority != "normal" && c.threadPriority != "above_normal" && c.threadPriority != "high") {
        m.push_back(std::format("host.thread_priority = '{}' inconnu, corrige en above_normal", c.threadPriority));
        c.threadPriority = "above_normal";
    }
    if (c.gpuDevice.empty()) c.gpuDevice = "auto";
    return m;
}

EmulatorConfig configFromIni(const IniDocument& ini, std::vector<std::string>& warnings) {
    EmulatorConfig c;
    readUnsigned(ini, "memory", "ram_size_mib", c.ramSizeMiB, warnings);
    readBool(ini, "memory", "large_pages", c.largePages, warnings);
    readBool(ini, "memory", "lock", c.lockGuestMemory, warnings);
    readUnsigned(ini, "cpu", "cores", c.guestCores, warnings);
    readUnsigned(ini, "cpu", "smp_quantum", c.smpQuantum, warnings);
    if (auto raw = ini.get("host", "thread_priority")) c.threadPriority = toLower(trim(*raw));
    readBool(ini, "host", "disable_power_throttling", c.disablePowerThrottling, warnings);
    readBool(ini, "host", "pin_threads", c.pinThreads, warnings);
    if (auto raw = ini.get("video", "gpu_device")) c.gpuDevice = std::string(trim(*raw));
    readUnsigned(ini, "cpu", "frequency_hz", c.cpuFrequencyHz, warnings);
    readBool(ini, "cpu", "instruction_trace", c.instructionTrace, warnings);
    readUnsigned(ini, "cpu", "trace_depth", c.traceDepth, warnings);
    readUnsigned(ini, "cpu", "random_seed", c.randomSeed, warnings);
    readUnsigned(ini, "video", "refresh_rate_hz", c.refreshRateHz, warnings);
    if (auto raw = ini.get("video", "backend")) {
        if (auto b = parseRenderBackend(*raw)) {
            c.renderBackend = *b;
        } else {
            warnings.push_back(std::format("[video] backend : '{}' inconnu (auto|vulkan|software)", *raw));
        }
    }
    readBool(ini, "input", "keyboard_as_gamepad", c.keyboardAsGamepad, warnings);
    readUnsigned(ini, "input", "stick_deadzone_percent", c.stickDeadzonePercent, warnings);
    if (auto raw = ini.get("logging", "level")) {
        if (auto l = parseLogLevel(*raw)) {
            c.logLevel = *l;
        } else {
            warnings.push_back(std::format("[logging] level : '{}' inconnu", *raw));
        }
    }
    readBool(ini, "logging", "log_to_file", c.logToFile, warnings);
    if (auto raw = ini.get("paths", "homebrew_directory")) c.homebrewDirectory = *raw;

    for (auto& msg : validateConfig(c)) warnings.push_back(std::move(msg));
    return c;
}

IniDocument configToIni(const EmulatorConfig& c) {
    IniDocument ini;
    ini.set("memory", "ram_size_mib", std::to_string(c.ramSizeMiB));
    ini.set("memory", "large_pages", c.largePages ? "true" : "false");
    ini.set("memory", "lock", c.lockGuestMemory ? "true" : "false");
    ini.set("cpu", "frequency_hz", std::to_string(c.cpuFrequencyHz));
    ini.set("cpu", "instruction_trace", c.instructionTrace ? "true" : "false");
    ini.set("cpu", "trace_depth", std::to_string(c.traceDepth));
    ini.set("cpu", "random_seed", std::format("0x{:X}", c.randomSeed));
    ini.set("cpu", "cores", std::to_string(c.guestCores));
    ini.set("cpu", "smp_quantum", std::to_string(c.smpQuantum));
    ini.set("host", "thread_priority", c.threadPriority);
    ini.set("host", "disable_power_throttling", c.disablePowerThrottling ? "true" : "false");
    ini.set("host", "pin_threads", c.pinThreads ? "true" : "false");
    ini.set("video", "refresh_rate_hz", std::to_string(c.refreshRateHz));
    ini.set("video", "backend", std::string(toString(c.renderBackend)));
    ini.set("video", "gpu_device", c.gpuDevice);
    ini.set("input", "keyboard_as_gamepad", c.keyboardAsGamepad ? "true" : "false");
    ini.set("input", "stick_deadzone_percent", std::to_string(c.stickDeadzonePercent));
    ini.set("logging", "level", toLower(toString(c.logLevel)));
    ini.set("logging", "log_to_file", c.logToFile ? "true" : "false");
    ini.set("paths", "homebrew_directory", c.homebrewDirectory);
    return ini;
}

ConfigLoadResult loadConfigFile(const std::filesystem::path& path) {
    ConfigLoadResult result;
    std::ifstream in(path, std::ios::binary);
    if (!in) return result;  // defaults
    result.fileFound = true;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    std::vector<std::string> parseErrors;
    const IniDocument ini = IniDocument::parse(buffer.str(), &parseErrors);
    for (auto& e : parseErrors) result.warnings.push_back(std::move(e));
    result.config = configFromIni(ini, result.warnings);
    return result;
}

bool saveConfigFile(const EmulatorConfig& config, const std::filesystem::path& path, std::string* error) {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (error) *error = std::format("impossible d'ecrire '{}'", path.string());
        return false;
    }
    out << "; PS5 Virtual - configuration (genere automatiquement, modifiable a la main)\n";
    out << configToIni(config).toString();
    if (!out) {
        if (error) *error = std::format("erreur d'ecriture sur '{}'", path.string());
        return false;
    }
    return true;
}

}  // namespace ps5v
