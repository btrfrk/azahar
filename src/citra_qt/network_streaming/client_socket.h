// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <atomic>
#include <sys/socket.h>
#include <unistd.h>

namespace NetworkStreaming {

/// Thread-safe RAII wrapper around a connected client TCP file descriptor.
/// Held via std::shared_ptr across accept, encode, and touch threads so ::close(fd)
/// only occurs once all threads have released their references.
class ClientSocket {
public:
    explicit ClientSocket(int fd_) noexcept : fd{fd_} {}

    ~ClientSocket() {
        if (fd >= 0) {
            ::close(fd);
        }
    }

    ClientSocket(const ClientSocket&) = delete;
    ClientSocket& operator=(const ClientSocket&) = delete;

    [[nodiscard]] int Fd() const noexcept {
        return fd;
    }

    /// Idempotently shuts down both read and write halves to unblock concurrent recv/sendmsg.
    void Shutdown() noexcept {
        if (fd >= 0 && !shutdown_called.exchange(true, std::memory_order_acq_rel)) {
            ::shutdown(fd, SHUT_RDWR);
        }
    }

    [[nodiscard]] bool IsShutdown() const noexcept {
        return shutdown_called.load(std::memory_order_acquire);
    }

private:
    int fd = -1;
    std::atomic<bool> shutdown_called{false};
};

} // namespace NetworkStreaming
