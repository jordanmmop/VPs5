#include <gtest/gtest.h>

#include <cmath>

#include "emulator/system/Abi.h"
#include "input/Gamepad.h"

using namespace ps5v;
using namespace ps5v::input;

TEST(GamepadTest, ButtonBitsMatchTheGuestAbi) {
    EXPECT_EQ(bit(Button::South), 1U << emu::abi::BTN_SOUTH);
    EXPECT_EQ(bit(Button::Touchpad), 1U << emu::abi::BTN_TOUCHPAD);
    EXPECT_EQ(bit(Button::DpadRight), 1U << emu::abi::BTN_DPAD_RIGHT);
    EXPECT_EQ(kButtonCount, static_cast<unsigned>(emu::abi::BTN_COUNT));
}

TEST(GamepadTest, LabelsDependOnControllerFamily) {
    EXPECT_EQ(buttonLabel(Button::South, PadFamily::Xbox), "A");
    EXPECT_EQ(buttonLabel(Button::South, PadFamily::PlayStation), "Croix");
    EXPECT_EQ(buttonLabel(Button::Start, PadFamily::PlayStation), "Options");
    EXPECT_EQ(buttonLabel(Button::Count, PadFamily::Xbox), "?");
}

TEST(GamepadTest, RadialDeadzoneZeroesSmallInputsAndRescales) {
    int16_t x = 2000, y = 1000;  // ~6.8% < 10%
    applyRadialDeadzone(x, y, 0.10);
    EXPECT_EQ(x, 0);
    EXPECT_EQ(y, 0);

    x = 32767;
    y = 0;
    applyRadialDeadzone(x, y, 0.10);
    EXPECT_EQ(x, 32767);  // full deflection stays full
    EXPECT_EQ(y, 0);

    x = static_cast<int16_t>(0.55 * 32767);  // halfway between dead zone and max
    y = 0;
    applyRadialDeadzone(x, y, 0.10);
    EXPECT_NEAR(x / 32767.0, 0.5, 0.01);
}

TEST(GamepadTest, ManagerReportsItsStatus) {
    auto manager = createGamepadManager();
    ASSERT_NE(manager, nullptr);
    EXPECT_FALSE(manager->backendName().empty());
    EXPECT_FALSE(manager->statusMessage().empty());
    manager->poll();
    // No physical controller is assumed: only check that queries are safe.
    for (const auto& d : manager->devices()) EXPECT_FALSE(d.name.empty());
    EXPECT_FALSE(manager->state(0xFFFFFFFF).has_value());
    EXPECT_FALSE(manager->rumble(0xFFFFFFFF, 1, 1, 10));
}
