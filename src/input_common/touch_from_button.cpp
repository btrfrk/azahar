// Copyright 2020 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "common/settings.h"
#include "core/3ds.h"
#include "input_common/touch_from_button.h"

namespace InputCommon {

namespace {

using ButtonFactory = Input::Factory<Input::ButtonDevice>;

/// Identifies the physical input a button binding reads, ignoring parameters that differ between
/// bindings of the same input, such as "name", "maptype", "threshold" or touch coordinates.
std::string InputId(const Common::ParamPackage& params) {
    Common::ParamPackage id;
    for (const char* key : {"engine", "code", "button", "hat", "axis", "direction"}) {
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
    std::unique_ptr<Input::ButtonDevice> touch_button;
    std::unordered_set<std::string> masked_inputs;
};

std::mutex state_mutex;
std::unordered_map<std::string, std::shared_ptr<ButtonFactory>> maskable_factories;
std::shared_ptr<const TouchLayer> active_layer;

std::unique_ptr<Input::ButtonDevice> CreateUnmaskedButton(const std::string& params) {
    const Common::ParamPackage package{params};
    std::shared_ptr<ButtonFactory> factory;
    {
        std::lock_guard lock{state_mutex};
        const auto it = maskable_factories.find(package.Get("engine", ""));
        if (it != maskable_factories.end()) {
            factory = it->second;
        }
    }
    if (!factory) {
        return Input::CreateDevice<Input::ButtonDevice>(params);
    }
    return factory->Create(package);
}

bool IsMaskedByTouchButton(const std::string& input_id) {
    std::shared_ptr<const TouchLayer> layer;
    {
        std::lock_guard lock{state_mutex};
        layer = active_layer;
    }
    return layer && layer->masked_inputs.contains(input_id) && layer->touch_button->GetStatus();
}

class MaskedButton final : public Input::ButtonDevice {
public:
    MaskedButton(std::unique_ptr<Input::ButtonDevice> device_, std::string input_id_)
        : device(std::move(device_)), input_id(std::move(input_id_)) {}

    bool GetStatus() const override {
        const bool pressed = device->GetStatus();
        if (pressed && !was_pressed) {
            masked = IsMaskedByTouchButton(input_id);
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

        if (config.touch_button.empty()) {
            return;
        }
        auto new_layer = std::make_shared<TouchLayer>();
        new_layer->touch_button = CreateUnmaskedButton(config.touch_button);
        new_layer->masked_inputs.insert(InputId(Common::ParamPackage{config.touch_button}));
        for (const auto& config_entry : config.buttons) {
            new_layer->masked_inputs.insert(InputId(Common::ParamPackage{config_entry}));
        }
        layer = new_layer;
        std::lock_guard lock{state_mutex};
        active_layer = std::move(new_layer);
    }

    ~TouchFromButtonDevice() override {
        std::lock_guard lock{state_mutex};
        if (layer && active_layer == layer) {
            active_layer.reset();
        }
    }

    std::tuple<float, float, bool> GetStatus() const override {
        const bool touch_held = !layer || layer->touch_button->GetStatus();
        std::tuple<float, float, bool> status{};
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

    std::vector<Entry> entries;
    std::shared_ptr<const TouchLayer> layer;
};

std::unique_ptr<Input::TouchDevice> TouchFromButtonFactory::Create(
    const Common::ParamPackage& params) {
    return std::make_unique<TouchFromButtonDevice>();
}

void RegisterMaskableButtonFactory(const std::string& engine,
                                   std::shared_ptr<Input::Factory<Input::ButtonDevice>> factory) {
    {
        std::lock_guard lock{state_mutex};
        maskable_factories.insert_or_assign(engine, factory);
    }
    Input::RegisterFactory<Input::ButtonDevice>(
        engine, std::make_shared<MaskedButtonFactory>(std::move(factory)));
}

void UnregisterMaskableButtonFactory(const std::string& engine) {
    Input::UnregisterFactory<Input::ButtonDevice>(engine);
    std::lock_guard lock{state_mutex};
    maskable_factories.erase(engine);
}

} // namespace InputCommon
