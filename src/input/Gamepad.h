#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ps5v::input {

// Logical buttons. The bit order matches the guest ABI (emulator/system/Abi.h).
enum class Button : uint8_t {
    South, East, West, North, L1, R1, L2, R2, Back, Start, L3, R3, Guide, Touchpad,
    DpadUp, DpadDown, DpadLeft, DpadRight,
    Count
};
inline constexpr unsigned kButtonCount = static_cast<unsigned>(Button::Count);
constexpr uint32_t bit(Button b) { return 1U << static_cast<unsigned>(b); }

enum class PadFamily : uint8_t { Xbox, PlayStation, Nintendo, Generic, Keyboard };

// Display label of a button for a controller family ("A" vs "Croix").
std::string_view buttonLabel(Button button, PadFamily family);

struct GamepadState {
    uint32_t buttons = 0;
    int16_t leftX = 0, leftY = 0, rightX = 0, rightY = 0;  // -32768..32767
    uint16_t leftTrigger = 0, rightTrigger = 0;            // 0..32767
};

struct GamepadInfo {
    uint32_t id = 0;            // backend-specific instance id
    std::string name;
    std::string typeName;       // "Xbox One", "PS5", ...
    PadFamily family = PadFamily::Generic;
    bool hasRumble = false;
    bool hasLed = false;
};

// Applies a radial dead zone (fraction of full scale, 0..0.5) and rescales.
void applyRadialDeadzone(int16_t& x, int16_t& y, double deadzone);

// Host gamepad backend. All methods must be called from one thread.
class GamepadManager {
public:
    virtual ~GamepadManager() = default;
    [[nodiscard]] virtual std::string backendName() const = 0;
    [[nodiscard]] virtual bool available() const = 0;
    [[nodiscard]] virtual std::string statusMessage() const = 0;
    // Refreshes devices (hot-plug) and states.
    virtual void poll() = 0;
    [[nodiscard]] virtual std::vector<GamepadInfo> devices() const = 0;
    [[nodiscard]] virtual std::optional<GamepadState> state(uint32_t id) const = 0;
    virtual bool rumble(uint32_t id, uint16_t lowFrequency, uint16_t highFrequency, uint32_t durationMs) = 0;
    virtual bool setLed(uint32_t id, uint8_t r, uint8_t g, uint8_t b) = 0;
};

// SDL3 backend when compiled with it, otherwise a backend reporting "no gamepad support".
std::unique_ptr<GamepadManager> createGamepadManager();

}  // namespace ps5v::input
