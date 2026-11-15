// Copyright 2020 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <memory>
#include <string>
#include "core/frontend/input.h"

namespace InputCommon {

/**
 * A touch device factory that takes a list of button devices and combines them into a touch device.
 *
 * If the active touch map has a touch button, its entries only touch while the touch button is
 * held. While it is held, presses of inputs bound in the touch map are hidden from all button
 * devices created by factories registered with RegisterMaskableButtonFactory.
 */
class TouchFromButtonFactory final : public Input::Factory<Input::TouchDevice> {
public:
    /**
     * Creates a touch device from a list of button devices
     */
    std::unique_ptr<Input::TouchDevice> Create(const Common::ParamPackage& params) override;
};

/**
 * Registers a button factory whose devices are masked by the touch button. Whether a press is
 * masked is decided when it begins and holds until it is released.
 */
void RegisterMaskableButtonFactory(const std::string& engine,
                                   std::shared_ptr<Input::Factory<Input::ButtonDevice>> factory);

void UnregisterMaskableButtonFactory(const std::string& engine);

} // namespace InputCommon
