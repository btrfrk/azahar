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
 *
 * If the active touch map has a cursor button, a cursor stick and a cursor touch button, the cursor
 * button toggles cursor mode. In cursor mode, the cursor stick moves a cursor on the bottom screen
 * and the cursor touch button touches at the cursor. Both are hidden from the game while cursor
 * mode is on; the cursor button is always hidden.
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

/// Registers an analog factory whose devices read as centered while they drive the touch cursor.
void RegisterMaskableAnalogFactory(const std::string& engine,
                                   std::shared_ptr<Input::Factory<Input::AnalogDevice>> factory);

void UnregisterMaskableAnalogFactory(const std::string& engine);

struct TouchCursor {
    bool visible = false;
    /// Position on the bottom screen, normalized to [0, 1].
    float x = 0;
    float y = 0;
};

/// Returns the touch cursor state. Safe to call from any thread.
TouchCursor GetTouchCursor();

} // namespace InputCommon
