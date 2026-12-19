// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <memory>

namespace Vulkan {

class Instance;
class PresentWindow;
class RendererVulkan;
class Scheduler;

class ScreenCapture {
public:
    ScreenCapture(const Instance& instance, Scheduler& scheduler, PresentWindow& present_window);
    ~ScreenCapture();

    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;

    /// Retires completed async captures and submits a new bottom-screen capture if a sink is set.
    void Capture(RendererVulkan& renderer);

    /// Waits for any in-flight captures and destroys all allocated Vulkan/VMA resources.
    void Release();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
