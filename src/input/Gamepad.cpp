#include "input/Gamepad.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>

#include "core/Logger.h"

#if PS5V_HAS_SDL3
#include <SDL3/SDL.h>
#endif

namespace ps5v::input {

std::string_view buttonLabel(Button button, PadFamily family) {
    static constexpr std::array<std::string_view, kButtonCount> kXbox = {
        "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "View", "Menu", "LS", "RS", "Xbox", "-",
        "Haut", "Bas", "Gauche", "Droite"};
    static constexpr std::array<std::string_view, kButtonCount> kPlayStation = {
        "Croix", "Rond", "Carre", "Triangle", "L1", "R1", "L2", "R2", "Create", "Options", "L3", "R3", "PS",
        "Pave tactile", "Haut", "Bas", "Gauche", "Droite"};
    static constexpr std::array<std::string_view, kButtonCount> kKeyboard = {
        "Z", "X", "A", "S", "Q", "W", "1", "3", "Retour", "Entree", "-", "-", "Echap", "-",
        "Haut", "Bas", "Gauche", "Droite"};
    const auto i = static_cast<std::size_t>(button);
    if (i >= kButtonCount) return "?";
    switch (family) {
        case PadFamily::PlayStation: return kPlayStation[i];
        case PadFamily::Keyboard: return kKeyboard[i];
        default: return kXbox[i];
    }
}

void applyRadialDeadzone(int16_t& x, int16_t& y, double deadzone) {
    deadzone = std::clamp(deadzone, 0.0, 0.5);
    const double fx = x / 32767.0;
    const double fy = y / 32767.0;
    const double mag = std::sqrt(fx * fx + fy * fy);
    if (mag <= deadzone || mag == 0.0) {
        x = y = 0;
        return;
    }
    const double scaled = std::min(1.0, (mag - deadzone) / (1.0 - deadzone));
    const double k = scaled / mag;
    x = static_cast<int16_t>(std::clamp(fx * k * 32767.0, -32768.0, 32767.0));
    y = static_cast<int16_t>(std::clamp(fy * k * 32767.0, -32768.0, 32767.0));
}

namespace {

class NullGamepadManager final : public GamepadManager {
public:
    [[nodiscard]] std::string backendName() const override { return "aucun"; }
    [[nodiscard]] bool available() const override { return false; }
    [[nodiscard]] std::string statusMessage() const override {
        return "Compile sans SDL3 : seules les entrees clavier sont disponibles.";
    }
    void poll() override {}
    [[nodiscard]] std::vector<GamepadInfo> devices() const override { return {}; }
    [[nodiscard]] std::optional<GamepadState> state(uint32_t) const override { return std::nullopt; }
    bool rumble(uint32_t, uint16_t, uint16_t, uint32_t) override { return false; }
    bool setLed(uint32_t, uint8_t, uint8_t, uint8_t) override { return false; }
};

#if PS5V_HAS_SDL3
class SdlGamepadManager final : public GamepadManager {
public:
    SdlGamepadManager() {
        // We have no SDL window: keep receiving input while the Qt window has focus.
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_Init(SDL_INIT_GAMEPAD)) {
            status_ = std::format("Echec de SDL_Init(SDL_INIT_GAMEPAD) : {}", SDL_GetError());
            logError("Input", "{}", status_);
            return;
        }
        ok_ = true;
        const int v = SDL_GetVersion();
        status_ = std::format("SDL {}.{}.{} initialise", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v),
                              SDL_VERSIONNUM_MICRO(v));
        logInfo("Input", "{}", status_);
        poll();
    }
    ~SdlGamepadManager() override {
        for (auto& [id, pad] : pads_) SDL_CloseGamepad(pad.handle);
        pads_.clear();
        if (ok_) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    }

    [[nodiscard]] std::string backendName() const override { return "SDL3"; }
    [[nodiscard]] bool available() const override { return ok_; }
    [[nodiscard]] std::string statusMessage() const override { return status_; }

    void poll() override {
        if (!ok_) return;
        SDL_PumpEvents();
        SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);  // we read state directly; avoid queue growth
        SDL_UpdateGamepads();

        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        std::map<uint32_t, bool> present;
        for (int i = 0; ids && i < count; ++i) {
            const uint32_t id = ids[i];
            present[id] = true;
            if (!pads_.count(id)) open(id);
        }
        SDL_free(ids);
        for (auto it = pads_.begin(); it != pads_.end();) {
            if (!present.count(it->first)) {
                logInfo("Input", "manette deconnectee : {}", it->second.info.name);
                SDL_CloseGamepad(it->second.handle);
                it = pads_.erase(it);
            } else {
                ++it;
            }
        }
    }

    [[nodiscard]] std::vector<GamepadInfo> devices() const override {
        std::vector<GamepadInfo> out;
        for (const auto& [id, pad] : pads_) out.push_back(pad.info);
        return out;
    }

    [[nodiscard]] std::optional<GamepadState> state(uint32_t id) const override {
        const auto it = pads_.find(id);
        if (it == pads_.end()) return std::nullopt;
        SDL_Gamepad* g = it->second.handle;
        GamepadState s;
        static constexpr std::array<std::pair<SDL_GamepadButton, Button>, 16> kMap = {{
            {SDL_GAMEPAD_BUTTON_SOUTH, Button::South},
            {SDL_GAMEPAD_BUTTON_EAST, Button::East},
            {SDL_GAMEPAD_BUTTON_WEST, Button::West},
            {SDL_GAMEPAD_BUTTON_NORTH, Button::North},
            {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, Button::L1},
            {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, Button::R1},
            {SDL_GAMEPAD_BUTTON_BACK, Button::Back},
            {SDL_GAMEPAD_BUTTON_START, Button::Start},
            {SDL_GAMEPAD_BUTTON_LEFT_STICK, Button::L3},
            {SDL_GAMEPAD_BUTTON_RIGHT_STICK, Button::R3},
            {SDL_GAMEPAD_BUTTON_GUIDE, Button::Guide},
            {SDL_GAMEPAD_BUTTON_TOUCHPAD, Button::Touchpad},
            {SDL_GAMEPAD_BUTTON_DPAD_UP, Button::DpadUp},
            {SDL_GAMEPAD_BUTTON_DPAD_DOWN, Button::DpadDown},
            {SDL_GAMEPAD_BUTTON_DPAD_LEFT, Button::DpadLeft},
            {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, Button::DpadRight},
        }};
        for (const auto& [sdlButton, button] : kMap) {
            if (SDL_GetGamepadButton(g, sdlButton)) s.buttons |= bit(button);
        }
        s.leftX = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX);
        s.leftY = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY);
        s.rightX = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX);
        s.rightY = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY);
        s.leftTrigger = static_cast<uint16_t>(std::max<int16_t>(0, SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)));
        s.rightTrigger = static_cast<uint16_t>(std::max<int16_t>(0, SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)));
        // Digital L2/R2 from the analog triggers (half travel).
        if (s.leftTrigger > 16384) s.buttons |= bit(Button::L2);
        if (s.rightTrigger > 16384) s.buttons |= bit(Button::R2);
        return s;
    }

    bool rumble(uint32_t id, uint16_t low, uint16_t high, uint32_t durationMs) override {
        const auto it = pads_.find(id);
        return it != pads_.end() && SDL_RumbleGamepad(it->second.handle, low, high, durationMs);
    }

    bool setLed(uint32_t id, uint8_t r, uint8_t g, uint8_t b) override {
        const auto it = pads_.find(id);
        return it != pads_.end() && SDL_SetGamepadLED(it->second.handle, r, g, b);
    }

private:
    struct Pad {
        SDL_Gamepad* handle = nullptr;
        GamepadInfo info;
    };

    void open(uint32_t id) {
        SDL_Gamepad* g = SDL_OpenGamepad(id);
        if (!g) {
            logWarning("Input", "SDL_OpenGamepad({}) a echoue : {}", id, SDL_GetError());
            return;
        }
        Pad pad;
        pad.handle = g;
        pad.info.id = id;
        const char* name = SDL_GetGamepadName(g);
        pad.info.name = name ? name : "Manette inconnue";
        const SDL_GamepadType type = SDL_GetGamepadType(g);
        const char* typeName = SDL_GetGamepadStringForType(type);
        pad.info.typeName = typeName ? typeName : "unknown";
        switch (type) {
            case SDL_GAMEPAD_TYPE_XBOX360:
            case SDL_GAMEPAD_TYPE_XBOXONE: pad.info.family = PadFamily::Xbox; break;
            case SDL_GAMEPAD_TYPE_PS3:
            case SDL_GAMEPAD_TYPE_PS4:
            case SDL_GAMEPAD_TYPE_PS5: pad.info.family = PadFamily::PlayStation; break;
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: pad.info.family = PadFamily::Nintendo; break;
            default: pad.info.family = PadFamily::Generic; break;
        }
        const SDL_PropertiesID props = SDL_GetGamepadProperties(g);
        pad.info.hasRumble = SDL_GetBooleanProperty(props, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
        pad.info.hasLed = SDL_GetBooleanProperty(props, SDL_PROP_GAMEPAD_CAP_RGB_LED_BOOLEAN, false);
        logInfo("Input", "manette connectee : {} ({}, vibration={}, LED={})", pad.info.name, pad.info.typeName,
                pad.info.hasRumble, pad.info.hasLed);
        pads_.emplace(id, std::move(pad));
    }

    bool ok_ = false;
    std::string status_;
    std::map<uint32_t, Pad> pads_;
};
#endif

}  // namespace

std::unique_ptr<GamepadManager> createGamepadManager() {
#if PS5V_HAS_SDL3
    return std::make_unique<SdlGamepadManager>();
#else
    return std::make_unique<NullGamepadManager>();
#endif
}

}  // namespace ps5v::input
