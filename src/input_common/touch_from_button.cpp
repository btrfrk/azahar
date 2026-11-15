// Copyright 2020 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "common/settings.h"
#include "core/3ds.h"
#include "input_common/touch_from_button.h"

namespace InputCommon {

namespace {

using ButtonFactory = Input::Factory<Input::ButtonDevice>;
using AnalogFactory = Input::Factory<Input::AnalogDevice>;

/// Cursor speed at full stick deflection, in bottom screen pixels per second. Speed grows with the
/// square of the deflection, for precise movement near the center.
constexpr float CursorSpeed = 320.0f;
/// Longest time step applied to the cursor, so it does not jump after the emulator was paused.
constexpr float MaxCursorStep = 0.05f;

/// Identifies the physical input a binding reads, ignoring parameters that differ between
/// bindings of the same input, such as "name", "maptype", "threshold", "deadzone" or touch
/// coordinates.
std::string InputId(const Common::ParamPackage& params) {
    Common::ParamPackage id;
    for (const char* key :
         {"engine", "code", "button", "hat", "axis", "direction", "axis_x", "axis_y"}) {
        if (params.Has(key)) {
            id.Set(key, params.Get(key, ""));
        }
    }
    if (params.Get("engine", "") == "sdl") {
        id.Set("api", params.Get("api", "joystick"));
    }
    return id.Serialize();
}

struct TouchLayer {
    /// Null if the map has no touch button.
    std::unique_ptr<Input::ButtonDevice> touch_button;
    std::unordered_set<std::string> masked_inputs;

    bool has_cursor = false;
    std::string cursor_button_id;
    std::string cursor_touch_id;
    std::string cursor_stick_id;
    std::atomic<bool> cursor_active = false;
};

std::mutex state_mutex;
std::unordered_map<std::string, std::shared_ptr<ButtonFactory>> maskable_button_factories;
std::unordered_map<std::string, std::shared_ptr<AnalogFactory>> maskable_analog_factories;
std::shared_ptr<const TouchLayer> active_layer;

std::atomic<bool> cursor_visible = false;
std::atomic<float> cursor_x = 0;
std::atomic<float> cursor_y = 0;

std::shared_ptr<const TouchLayer> ActiveLayer() {
    std::lock_guard lock{state_mutex};
    return active_layer;
}

template <typename Device>
std::unique_ptr<Device> CreateUnmasked(
    const std::string& params,
    const std::unordered_map<std::string, std::shared_ptr<Input::Factory<Device>>>& factories) {
    const Common::ParamPackage package{params};
    std::shared_ptr<Input::Factory<Device>> factory;
    {
        std::lock_guard lock{state_mutex};
        const auto it = factories.find(package.Get("engine", ""));
        if (it != factories.end()) {
            factory = it->second;
        }
    }
    if (!factory) {
        return Input::CreateDevice<Device>(params);
    }
    return factory->Create(package);
}

std::unique_ptr<Input::ButtonDevice> CreateUnmaskedButton(const std::string& params) {
    return CreateUnmasked(params, maskable_button_factories);
}

std::unique_ptr<Input::AnalogDevice> CreateUnmaskedAnalog(const std::string& params) {
    return CreateUnmasked(params, maskable_analog_factories);
}

bool IsButtonMasked(const std::string& input_id) {
    const auto layer = ActiveLayer();
    if (!layer) {
        return false;
    }
    if (layer->has_cursor) {
        if (input_id == layer->cursor_button_id) {
            return true;
        }
        if (input_id == layer->cursor_touch_id && layer->cursor_active) {
            return true;
        }
    }
    return layer->touch_button && layer->masked_inputs.contains(input_id) &&
           layer->touch_button->GetStatus();
}

bool IsAnalogMasked(const std::string& input_id) {
    const auto layer = ActiveLayer();
    return layer && layer->has_cursor && input_id == layer->cursor_stick_id && layer->cursor_active;
}

class MaskedButton final : public Input::ButtonDevice {
public:
    MaskedButton(std::unique_ptr<Input::ButtonDevice> device_, std::string input_id_)
        : device(std::move(device_)), input_id(std::move(input_id_)) {}

    bool GetStatus() const override {
        const bool pressed = device->GetStatus();
        if (pressed && !was_pressed) {
            masked = IsButtonMasked(input_id);
        }
        was_pressed = pressed;
        return pressed && !masked;
    }

private:
    std::unique_ptr<Input::ButtonDevice> device;
    std::string input_id;
    mutable bool was_pressed = false;
    mutable bool masked = false;
};

class MaskedButtonFactory final : public ButtonFactory {
public:
    explicit MaskedButtonFactory(std::shared_ptr<ButtonFactory> factory_)
        : factory(std::move(factory_)) {}

    std::unique_ptr<Input::ButtonDevice> Create(const Common::ParamPackage& params) override {
        return std::make_unique<MaskedButton>(factory->Create(params), InputId(params));
    }

private:
    std::shared_ptr<ButtonFactory> factory;
};

class MaskedAnalog final : public Input::AnalogDevice {
public:
    MaskedAnalog(std::unique_ptr<Input::AnalogDevice> device_, std::string input_id_)
        : device(std::move(device_)), input_id(std::move(input_id_)) {}

    std::tuple<float, float> GetStatus() const override {
        if (IsAnalogMasked(input_id)) {
            return {0.0f, 0.0f};
        }
        return device->GetStatus();
    }

private:
    std::unique_ptr<Input::AnalogDevice> device;
    std::string input_id;
};

class MaskedAnalogFactory final : public AnalogFactory {
public:
    explicit MaskedAnalogFactory(std::shared_ptr<AnalogFactory> factory_)
        : factory(std::move(factory_)) {}

    std::unique_ptr<Input::AnalogDevice> Create(const Common::ParamPackage& params) override {
        return std::make_unique<MaskedAnalog>(factory->Create(params), InputId(params));
    }

private:
    std::shared_ptr<AnalogFactory> factory;
};

} // namespace

class TouchFromButtonDevice final : public Input::TouchDevice {
public:
    TouchFromButtonDevice() {
        const auto& config =
            Settings::values.touch_from_button_maps[Settings::values.current_input_profile
                                                        .touch_from_button_map_index];
        for (const auto& config_entry : config.buttons) {
            const Common::ParamPackage package{config_entry};
            entries.push_back({
                .button = CreateUnmaskedButton(config_entry),
                .x = std::clamp(package.Get("x", 0), 0, Core::kScreenBottomWidth),
                .y = std::clamp(package.Get("y", 0), 0, Core::kScreenBottomHeight),
            });
        }

        const bool has_cursor = !config.cursor_button.empty() && !config.cursor_stick.empty() &&
                                !config.cursor_touch_button.empty();
        if (config.touch_button.empty() && !has_cursor) {
            return;
        }
        auto new_layer = std::make_shared<TouchLayer>();
        if (!config.touch_button.empty()) {
            new_layer->touch_button = CreateUnmaskedButton(config.touch_button);
            new_layer->masked_inputs.insert(InputId(Common::ParamPackage{config.touch_button}));
            for (const auto& config_entry : config.buttons) {
                new_layer->masked_inputs.insert(InputId(Common::ParamPackage{config_entry}));
            }
        }
        if (has_cursor) {
            cursor.emplace(Cursor{
                .button = CreateUnmaskedButton(config.cursor_button),
                .stick = CreateUnmaskedAnalog(config.cursor_stick),
                .touch_button = CreateUnmaskedButton(config.cursor_touch_button),
            });
            new_layer->has_cursor = true;
            new_layer->cursor_button_id = InputId(Common::ParamPackage{config.cursor_button});
            new_layer->cursor_stick_id = InputId(Common::ParamPackage{config.cursor_stick});
            new_layer->cursor_touch_id = InputId(Common::ParamPackage{config.cursor_touch_button});
        }
        layer = new_layer;
        std::lock_guard lock{state_mutex};
        active_layer = std::move(new_layer);
        cursor_visible = false;
    }

    ~TouchFromButtonDevice() override {
        std::lock_guard lock{state_mutex};
        if (layer && active_layer == layer) {
            active_layer.reset();
            cursor_visible = false;
        }
    }

    std::tuple<float, float, bool> GetStatus() const override {
        std::tuple<float, float, bool> status{};
        if (cursor) {
            status = UpdateCursor();
        }

        const bool touch_held = !layer || !layer->touch_button || layer->touch_button->GetStatus();
        // Every entry is polled so that press edges are not missed while another one is held.
        for (auto& entry : entries) {
            const bool pressed = entry.button->GetStatus();
            if (pressed && !entry.was_pressed) {
                entry.active = touch_held;
            }
            entry.was_pressed = pressed;
            if (pressed && entry.active && !std::get<2>(status)) {
                status = {static_cast<float>(entry.x) / Core::kScreenBottomWidth,
                          static_cast<float>(entry.y) / Core::kScreenBottomHeight, true};
            }
        }
        return status;
    }

private:
    struct Entry {
        std::unique_ptr<Input::ButtonDevice> button;
        int x;
        int y;
        mutable bool was_pressed = false;
        // Whether the current press began while the touch button was held.
        mutable bool active = false;
    };

    struct Cursor {
        std::unique_ptr<Input::ButtonDevice> button;
        std::unique_ptr<Input::AnalogDevice> stick;
        std::unique_ptr<Input::ButtonDevice> touch_button;
        bool button_was_pressed = false;
        bool touch_was_pressed = false;
        // Whether the current press of the touch button began in cursor mode.
        bool touching = false;
        float x = Core::kScreenBottomWidth / 2.0f;
        float y = Core::kScreenBottomHeight / 2.0f;
        std::optional<std::chrono::steady_clock::time_point> last_update;
    };

    std::tuple<float, float, bool> UpdateCursor() const {
        const auto now = std::chrono::steady_clock::now();
        const float dt =
            cursor->last_update
                ? std::min(std::chrono::duration<float>(now - *cursor->last_update).count(),
                           MaxCursorStep)
                : 0.0f;
        cursor->last_update = now;

        bool active = layer->cursor_active;
        // Press edges are judged by the mode before this update's toggle, as MaskedButton does.
        const bool touch_pressed = cursor->touch_button->GetStatus();
        if (touch_pressed && !cursor->touch_was_pressed) {
            cursor->touching = active;
        }
        cursor->touch_was_pressed = touch_pressed;

        const bool button_pressed = cursor->button->GetStatus();
        if (button_pressed && !cursor->button_was_pressed) {
            active = !active;
            layer->cursor_active = active;
            cursor_visible = active;
        }
        cursor->button_was_pressed = button_pressed;

        if (active) {
            auto [stick_x, stick_y] = cursor->stick->GetStatus();
            const float deflection = std::hypot(stick_x, stick_y);
            if (deflection > 1.0f) {
                stick_x /= deflection;
                stick_y /= deflection;
            }
            const float step = CursorSpeed * std::min(deflection, 1.0f) * dt;
            cursor->x = std::clamp(cursor->x + stick_x * step, 0.0f,
                                   static_cast<float>(Core::kScreenBottomWidth - 1));
            cursor->y = std::clamp(cursor->y - stick_y * step, 0.0f,
                                   static_cast<float>(Core::kScreenBottomHeight - 1));
            cursor_x = cursor->x / Core::kScreenBottomWidth;
            cursor_y = cursor->y / Core::kScreenBottomHeight;
        }

        if (!active) {
            cursor->touching = false;
        }

        if (touch_pressed && cursor->touching) {
            return {cursor->x / Core::kScreenBottomWidth, cursor->y / Core::kScreenBottomHeight,
                    true};
        }
        return {};
    }

    std::vector<Entry> entries;
    mutable std::optional<Cursor> cursor;
    std::shared_ptr<TouchLayer> layer;
};

std::unique_ptr<Input::TouchDevice> TouchFromButtonFactory::Create(
    const Common::ParamPackage& params) {
    return std::make_unique<TouchFromButtonDevice>();
}

void RegisterMaskableButtonFactory(const std::string& engine,
                                   std::shared_ptr<Input::Factory<Input::ButtonDevice>> factory) {
    {
        std::lock_guard lock{state_mutex};
        maskable_button_factories.insert_or_assign(engine, factory);
    }
    Input::RegisterFactory<Input::ButtonDevice>(
        engine, std::make_shared<MaskedButtonFactory>(std::move(factory)));
}

void UnregisterMaskableButtonFactory(const std::string& engine) {
    Input::UnregisterFactory<Input::ButtonDevice>(engine);
    std::lock_guard lock{state_mutex};
    maskable_button_factories.erase(engine);
}

void RegisterMaskableAnalogFactory(const std::string& engine,
                                   std::shared_ptr<Input::Factory<Input::AnalogDevice>> factory) {
    {
        std::lock_guard lock{state_mutex};
        maskable_analog_factories.insert_or_assign(engine, factory);
    }
    Input::RegisterFactory<Input::AnalogDevice>(
        engine, std::make_shared<MaskedAnalogFactory>(std::move(factory)));
}

void UnregisterMaskableAnalogFactory(const std::string& engine) {
    Input::UnregisterFactory<Input::AnalogDevice>(engine);
    std::lock_guard lock{state_mutex};
    maskable_analog_factories.erase(engine);
}

TouchCursor GetTouchCursor() {
    return {cursor_visible, cursor_x, cursor_y};
}

} // namespace InputCommon
