// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "common/common_types.h"
#include "core/frontend/screen_capture.h"

namespace Frontend {
class EmuWindow;
}

namespace NetworkStreaming {

class ClientSocket;

/// TCP H.264 bottom-screen streamer and normalized remote touch receiver.
class NetworkStreamer final : public Frontend::BottomScreenCaptureSink {
public:
    static constexpr u16 kDefaultPort = 27500;
    static constexpr u32 kBufferFlagKeyFrame = 1;
    static constexpr u32 kBufferFlagCodecConfig = 2;

    using ClientStatusCallback = std::function<void(bool connected)>;

    explicit NetworkStreamer(Frontend::EmuWindow& render_window);
    ~NetworkStreamer() override;

    NetworkStreamer(const NetworkStreamer&) = delete;
    NetworkStreamer& operator=(const NetworkStreamer&) = delete;

    bool Start(u16 port = kDefaultPort);
    void Stop();

    [[nodiscard]] bool IsRunning() const noexcept {
        return running.load(std::memory_order_acquire);
    }

    [[nodiscard]] u16 Port() const noexcept {
        return bound_port.load(std::memory_order_acquire);
    }

    void SetClientStatusCallback(ClientStatusCallback callback);

    /// Clears the pending/cached frame and emits a black frame if a viewer is connected.
    void ClearCachedFrame();

    // Frontend::BottomScreenCaptureSink
    [[nodiscard]] bool IsCaptureActive() const noexcept override {
        return running.load(std::memory_order_acquire) &&
               !stopping.load(std::memory_order_acquire) &&
               has_active_client.load(std::memory_order_acquire);
    }

    void OnBottomScreenFrame(const u8* data, u32 width, u32 height, u32 stride,
                             Frontend::CapturePixelFormat format) override;

private:
    struct RawFrame {
        std::vector<u8> pixels;
        u32 width = 0;
        u32 height = 0;
        Frontend::CapturePixelFormat format = Frontend::CapturePixelFormat::BGRA8;
    };

    void AcceptLoop();
    void TouchLoop(std::shared_ptr<ClientSocket> client, u64 client_id);
    void EncodeLoop();

    bool SendFramedPacket(const std::shared_ptr<ClientSocket>& client, u64 client_id,
                          const u8* data, u32 size, u32 flags);
    void HandleSendError(const std::shared_ptr<ClientSocket>& client, u64 client_id);

    Frontend::EmuWindow& render_window;

    int server_fd = -1;
    int stop_eventfd = -1;
    std::atomic<u16> bound_port{0};
    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};
    std::atomic<bool> has_active_client{false};

    // client_mutex and frame_mutex are never nested.
    std::mutex client_mutex;
    std::shared_ptr<ClientSocket> active_client;
    u64 active_client_id = 0;
    ClientStatusCallback status_callback;

    std::mutex frame_mutex;
    std::condition_variable frame_cv;
    RawFrame pending_frame;
    bool has_pending_frame = false;
    bool clear_requested = false;
    bool client_changed = false;

    std::thread accept_thread;
    std::thread touch_thread; // Solely owned and joined by accept_thread.
    std::thread encode_thread;
};

} // namespace NetworkStreaming
