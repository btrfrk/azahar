// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <memory>
#include <QObject>
#include <QPointer>

#include "citra_qt/network_streaming/avahi_publisher.h"
#include "common/common_types.h"

class GMainWindow;
class GRenderWindow;
class QLabel;

namespace NetworkStreaming {

class NetworkStreamer;

/// Owns the status bar indicator, Avahi publisher, and always-on NetworkStreamer service.
class Controller final : public QObject {
    Q_OBJECT

public:
    Controller(GMainWindow& main_window, GRenderWindow& render_window);
    ~Controller() override;

    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;

    void SetEnabled(bool enabled);
    void Stop();

private:
    void UpdateStatusLabel(bool connected);

    GMainWindow& main_window;
    GRenderWindow& render_window;

    QPointer<QLabel> status_label;

    std::shared_ptr<NetworkStreamer> streamer;
    AvahiPublisher avahi;

    bool active = false;
    u64 session_generation = 0;
};

} // namespace NetworkStreaming
