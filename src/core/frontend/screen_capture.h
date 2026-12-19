// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include "common/common_types.h"

namespace Frontend {

enum class CapturePixelFormat : u8 {
    BGRA8,
    RGBA8,
};

class BottomScreenCaptureSink {
public:
    virtual ~BottomScreenCaptureSink() = default;

    /// Returns true when a consumer is actively connected and wants frames captured.
    [[nodiscard]] virtual bool IsCaptureActive() const noexcept {
        return true;
    }

    /// Called on the render thread with tightly-packed 4-bpp pixels.
    virtual void OnBottomScreenFrame(const u8* data, u32 width, u32 height, u32 stride,
                                     CapturePixelFormat format) = 0;
};

} // namespace Frontend
