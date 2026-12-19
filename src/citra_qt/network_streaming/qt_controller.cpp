// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <QFrame>
#include <QLabel>
#include <QMetaObject>
#include <QStatusBar>

#include "citra_qt/bootmanager.h"
#include "citra_qt/citra_qt.h"
#include "citra_qt/network_streaming/network_streamer.h"
#include "citra_qt/network_streaming/qt_controller.h"
#include "common/logging/log.h"
#include "common/settings.h"

namespace NetworkStreaming {

Controller::Controller(GMainWindow& main_window_, GRenderWindow& render_window_)
    : QObject{nullptr}, main_window{main_window_}, render_window{render_window_},
      streamer{std::make_shared<NetworkStreamer>(render_window_)} {
    status_label = new QLabel(&main_window);
    status_label->setFrameStyle(QFrame::NoFrame);
    status_label->setContentsMargins(4, 0, 4, 0);
    status_label->hide();
    if (auto* status_bar = main_window.statusBar()) {
        status_bar->addPermanentWidget(status_label);
    }

    streamer->SetClientStatusCallback([this](bool connected) {
        QMetaObject::invokeMethod(
            this,
            [this, connected] { UpdateStatusLabel(active && connected); },
            Qt::QueuedConnection);
    });

    connect(&main_window, &GMainWindow::EmulationStarting, this, [this](EmuThread*) {
        ++session_generation;
        if (active && Settings::GetWorkingGraphicsAPI() != Settings::GraphicsAPI::Vulkan) {
            LOG_WARNING(Frontend,
                        "Touch Screen network streaming requires the Vulkan graphics backend; "
                        "video capture is inactive for the current session");
        }
    });

    connect(
        &main_window, &GMainWindow::EmulationStopping, this,
        [this] {
            const u64 gen = session_generation;
            QMetaObject::invokeMethod(
                this,
                [this, gen] {
                    if (gen != session_generation) {
                        return;
                    }
                    render_window.TouchReleasedNormalized();
                    if (streamer) {
                        streamer->ClearCachedFrame();
                    }
                },
                Qt::QueuedConnection);
        },
        Qt::DirectConnection);
}

Controller::~Controller() {
    if (streamer) {
        streamer->SetClientStatusCallback(nullptr);
    }
    Stop();
}

void Controller::SetEnabled(bool enabled) {
    if (!enabled) {
        Stop();
        return;
    }
    if (active) {
        return;
    }

    if (!streamer->Start(NetworkStreamer::kDefaultPort)) {
        LOG_WARNING(Frontend,
                    "Failed to start Touch Screen streaming server on TCP port {}",
                    NetworkStreamer::kDefaultPort);
        return;
    }

    render_window.SetBottomScreenCaptureSink(streamer);
    active = true;
    UpdateStatusLabel(false);

    if (!avahi.Start("_azahar._tcp", streamer->Port())) {
        LOG_WARNING(Frontend,
                    "Touch Screen streaming server is listening on TCP port {}, but mDNS "
                    "auto-discovery (Avahi) is unavailable; connect manually by IPv4 address",
                    streamer->Port());
    }
}

void Controller::Stop() {
    const bool was_active = active;
    active = false;
    render_window.SetBottomScreenCaptureSink(nullptr);
    avahi.Stop();
    if (streamer) {
        streamer->Stop();
    }
    if (was_active) {
        render_window.TouchReleasedNormalized();
    }
    UpdateStatusLabel(false);
}

void Controller::UpdateStatusLabel(bool connected) {
    if (!status_label) {
        return;
    }
    if (!connected) {
        status_label->hide();
        return;
    }
    status_label->setText(tr("Touch Screen: connected"));
    status_label->show();
}

} // namespace NetworkStreaming
