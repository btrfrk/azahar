// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <array>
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

struct TouchMapFixture {
    TouchMapFixture(std::string touch_button) {
        physical_buttons = {};
        InputCommon::RegisterMaskableButtonFactory("test", std::make_shared<TestButtonFactory>());
        Input::RegisterFactory<Input::TouchDevice>(
            "touch_from_button", std::make_shared<InputCommon::TouchFromButtonFactory>());
        Settings::values.touch_from_button_maps = {
            {"test", {"engine:test,button:0,x:32,y:48", "engine:test,button:1,x:64,y:96"},
             std::move(touch_button)}};
        Settings::values.current_input_profile.touch_from_button_map_index = 0;
    }
    ~TouchMapFixture() {
        Input::UnregisterFactory<Input::TouchDevice>("touch_from_button");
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
