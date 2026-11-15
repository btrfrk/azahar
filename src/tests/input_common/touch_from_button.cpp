// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <array>
#include <chrono>
#include <thread>
#include <catch2/catch_test_macros.hpp>
#include "common/settings.h"
#include "core/3ds.h"
#include "core/frontend/input.h"
#include "input_common/touch_from_button.h"

namespace {

std::array<bool, 16> physical_buttons{};

class TestButton final : public Input::ButtonDevice {
public:
    explicit TestButton(int button_) : button(button_) {}
    bool GetStatus() const override {
        return physical_buttons[button];
    }

private:
    int button;
};

class TestButtonFactory final : public Input::Factory<Input::ButtonDevice> {
public:
    std::unique_ptr<Input::ButtonDevice> Create(const Common::ParamPackage& params) override {
        return std::make_unique<TestButton>(params.Get("button", 0));
    }
};

std::array<std::tuple<float, float>, 2> physical_sticks{};

class TestAnalog final : public Input::AnalogDevice {
public:
    explicit TestAnalog(int stick_) : stick(stick_) {}
    std::tuple<float, float> GetStatus() const override {
        return physical_sticks[stick];
    }

private:
    int stick;
};

class TestAnalogFactory final : public Input::Factory<Input::AnalogDevice> {
public:
    std::unique_ptr<Input::AnalogDevice> Create(const Common::ParamPackage& params) override {
        return std::make_unique<TestAnalog>(params.Get("axis_x", 0) / 2);
    }
};

struct TouchMapFixture {
    explicit TouchMapFixture(std::string touch_button)
        : TouchMapFixture(Settings::TouchFromButtonMap{
              .name = "test",
              .buttons = {"engine:test,button:0,x:32,y:48", "engine:test,button:1,x:64,y:96"},
              .touch_button = std::move(touch_button),
          }) {}
    explicit TouchMapFixture(Settings::TouchFromButtonMap map) {
        physical_buttons = {};
        physical_sticks = {};
        InputCommon::RegisterMaskableButtonFactory("test", std::make_shared<TestButtonFactory>());
        InputCommon::RegisterMaskableAnalogFactory("test", std::make_shared<TestAnalogFactory>());
        Input::RegisterFactory<Input::TouchDevice>(
            "touch_from_button", std::make_shared<InputCommon::TouchFromButtonFactory>());
        Settings::values.touch_from_button_maps = {std::move(map)};
        Settings::values.current_input_profile.touch_from_button_map_index = 0;
    }
    ~TouchMapFixture() {
        Input::UnregisterFactory<Input::TouchDevice>("touch_from_button");
        InputCommon::UnregisterMaskableAnalogFactory("test");
        InputCommon::UnregisterMaskableButtonFactory("test");
    }
};

bool Touching(const Input::TouchDevice& touch) {
    return std::get<2>(touch.GetStatus());
}

} // namespace

TEST_CASE("TouchFromButton masks mapped buttons while the touch button is held", "[input_common]") {
    TouchMapFixture fixture{"engine:test,button:9"};
    auto touch = Input::CreateDevice<Input::TouchDevice>("engine:touch_from_button");
    // Game bindings carry params the touch map entries do not.
    auto mapped = Input::CreateDevice<Input::ButtonDevice>("engine:test,button:0,maptype:all");
    auto unmapped = Input::CreateDevice<Input::ButtonDevice>("engine:test,button:2");
    auto touch_key = Input::CreateDevice<Input::ButtonDevice>("engine:test,button:9");

    SECTION("without the touch button, presses reach the game and do not touch") {
        physical_buttons[0] = true;
        REQUIRE(mapped->GetStatus());
        REQUIRE_FALSE(Touching(*touch));
    }

    SECTION("with the touch button, presses touch and are masked") {
        physical_buttons[9] = true;
        REQUIRE_FALSE(touch_key->GetStatus());
        REQUIRE_FALSE(Touching(*touch));

        physical_buttons[0] = true;
        REQUIRE_FALSE(mapped->GetStatus());
        const auto [x, y, pressed] = touch->GetStatus();
        REQUIRE(pressed);
        REQUIRE(x == 32.0f / Core::kScreenBottomWidth);
        REQUIRE(y == 48.0f / Core::kScreenBottomHeight);

        physical_buttons[2] = true;
        REQUIRE(unmapped->GetStatus());
    }

    SECTION("a press keeps its role until released") {
        physical_buttons[9] = true;
        physical_buttons[0] = true;
        REQUIRE_FALSE(mapped->GetStatus());
        REQUIRE(Touching(*touch));

        physical_buttons[9] = false;
        REQUIRE_FALSE(mapped->GetStatus());
        REQUIRE(Touching(*touch));

        physical_buttons[0] = false;
        REQUIRE_FALSE(mapped->GetStatus());
        REQUIRE_FALSE(Touching(*touch));

        physical_buttons[0] = true;
        REQUIRE(mapped->GetStatus());
        REQUIRE_FALSE(Touching(*touch));

        physical_buttons[9] = true;
        REQUIRE(mapped->GetStatus());
        REQUIRE_FALSE(Touching(*touch));
    }

    SECTION("a second entry pressed while the first is held still touches") {
        physical_buttons[9] = true;
        physical_buttons[0] = true;
        REQUIRE(Touching(*touch));
        physical_buttons[1] = true;
        REQUIRE(Touching(*touch));
        physical_buttons[0] = false;
        const auto [x, y, pressed] = touch->GetStatus();
        REQUIRE(pressed);
        REQUIRE(x == 64.0f / Core::kScreenBottomWidth);
    }

    SECTION("masking ends with the touch device") {
        touch.reset();
        physical_buttons[9] = true;
        physical_buttons[0] = true;
        REQUIRE(mapped->GetStatus());
        REQUIRE(touch_key->GetStatus());
    }
}

TEST_CASE("TouchFromButton without a touch button always touches", "[input_common]") {
    TouchMapFixture fixture{""};
    auto touch = Input::CreateDevice<Input::TouchDevice>("engine:touch_from_button");
    auto mapped = Input::CreateDevice<Input::ButtonDevice>("engine:test,button:0");

    physical_buttons[0] = true;
    REQUIRE(mapped->GetStatus());
    REQUIRE(Touching(*touch));
}

namespace {

// Button 10 toggles cursor mode, stick 0 moves the cursor, button 0 touches at it. Button 0 is
// also bound to a point, which must not touch since the map has a touch button (button 9).
Settings::TouchFromButtonMap CursorMap() {
    return {
        .name = "test",
        .buttons = {"engine:test,button:0,x:32,y:48"},
        .touch_button = "engine:test,button:9",
        .cursor_button = "engine:test,button:10",
        .cursor_stick = "engine:test,axis_x:0,axis_y:1",
        .cursor_touch_button = "engine:test,button:0",
    };
}

void Toggle(const Input::TouchDevice& touch) {
    physical_buttons[10] = true;
    touch.GetStatus();
    physical_buttons[10] = false;
    touch.GetStatus();
}

} // namespace

TEST_CASE("TouchFromButton cursor mode", "[input_common]") {
    TouchMapFixture fixture{CursorMap()};
    auto touch = Input::CreateDevice<Input::TouchDevice>("engine:touch_from_button");
    // Game bindings carry params the touch map entries do not.
    auto touch_key = Input::CreateDevice<Input::ButtonDevice>("engine:test,button:0,maptype:all");
    auto toggle_key = Input::CreateDevice<Input::ButtonDevice>("engine:test,button:10");
    auto stick =
        Input::CreateDevice<Input::AnalogDevice>("engine:test,axis_x:0,axis_y:1,deadzone:0.1");
    auto other_stick = Input::CreateDevice<Input::AnalogDevice>("engine:test,axis_x:2,axis_y:3");

    SECTION("the toggle button is always hidden from the game") {
        physical_buttons[10] = true;
        REQUIRE_FALSE(toggle_key->GetStatus());
        touch->GetStatus();
        REQUIRE_FALSE(toggle_key->GetStatus());
    }

    SECTION("outside cursor mode, the stick and touch button reach the game") {
        physical_sticks[0] = {0.5f, 0.25f};
        physical_buttons[0] = true;
        REQUIRE(stick->GetStatus() == std::tuple{0.5f, 0.25f});
        REQUIRE(touch_key->GetStatus());
        REQUIRE_FALSE(Touching(*touch));
        REQUIRE_FALSE(InputCommon::GetTouchCursor().visible);
    }

    SECTION("in cursor mode, the touch button touches at the cursor and is hidden") {
        Toggle(*touch);
        REQUIRE(InputCommon::GetTouchCursor().visible);

        physical_buttons[0] = true;
        REQUIRE_FALSE(touch_key->GetStatus());
        const auto [x, y, pressed] = touch->GetStatus();
        REQUIRE(pressed);
        REQUIRE(x == 0.5f);
        REQUIRE(y == 0.5f);
    }

    SECTION("in cursor mode, the stick moves the cursor and reads as centered") {
        Toggle(*touch);
        physical_sticks[0] = {1.0f, 1.0f};
        physical_sticks[1] = {0.5f, 0.5f};
        REQUIRE(stick->GetStatus() == std::tuple{0.0f, 0.0f});
        REQUIRE(other_stick->GetStatus() == std::tuple{0.5f, 0.5f});

        touch->GetStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        touch->GetStatus();
        const auto cursor = InputCommon::GetTouchCursor();
        // Stick up moves the cursor up the screen.
        REQUIRE(cursor.x > 0.5f);
        REQUIRE(cursor.y < 0.5f);

        for (int i = 0; i < 100; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
            touch->GetStatus();
        }
        physical_buttons[0] = true;
        const auto [x, y, pressed] = touch->GetStatus();
        REQUIRE(pressed);
        REQUIRE(x == InputCommon::GetTouchCursor().x);
        REQUIRE(x < 1.0f);
        REQUIRE(y >= 0.0f);
    }

    SECTION("leaving cursor mode ends the touch, and the press stays hidden until released") {
        Toggle(*touch);
        physical_buttons[0] = true;
        REQUIRE(Touching(*touch));
        REQUIRE_FALSE(touch_key->GetStatus());

        Toggle(*touch);
        REQUIRE_FALSE(InputCommon::GetTouchCursor().visible);
        REQUIRE_FALSE(Touching(*touch));
        REQUIRE_FALSE(touch_key->GetStatus());

        physical_buttons[0] = false;
        touch->GetStatus();
        REQUIRE_FALSE(touch_key->GetStatus());
        physical_buttons[0] = true;
        REQUIRE(touch_key->GetStatus());
        REQUIRE_FALSE(Touching(*touch));
    }

    SECTION("a press that began before cursor mode stays a game press") {
        physical_buttons[0] = true;
        REQUIRE(touch_key->GetStatus());
        Toggle(*touch);
        REQUIRE(touch_key->GetStatus());
        REQUIRE_FALSE(Touching(*touch));
    }

    SECTION("the cursor hides when the touch device goes away") {
        Toggle(*touch);
        touch.reset();
        REQUIRE_FALSE(InputCommon::GetTouchCursor().visible);
        physical_sticks[0] = {0.5f, 0.5f};
        REQUIRE(stick->GetStatus() == std::tuple{0.5f, 0.5f});
    }
}
