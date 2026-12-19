// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

#include "citra_qt/network_streaming/avahi_publisher.h"
#include "common/common_types.h"
#include "core/core.h"

class GMainWindow;
class GRenderWindow;
class QJsonObject;
class QLabel;

namespace NetworkStreaming {

class NetworkStreamer;

/// Owns the status bar indicator, Avahi publisher, control channel, and NetworkStreamer service.
class Controller final : public QObject {
    Q_OBJECT

public:
    Controller(GMainWindow& main_window, GRenderWindow& render_window);
    ~Controller() override;

    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;

    void SetEnabled(bool enabled);
    void Stop();

    bool HandleCoreError(Core::System::ResultStatus result, const std::string& details);
    bool HandleLoadError(Core::System::ResultStatus result);

private:
    struct InFlightSavestate {
        u64 client_id = 0;
        qint64 command_id = 0;
        u64 session_gen = 0;
        u32 initial_counter = 0;
        bool is_load = false;
        bool counter_completed = false;
        int pulses_sent = 0;
        std::chrono::steady_clock::time_point deadline{};
    };

    void UpdateStatusLabel(bool connected);
    void OnTimerTick();
    void AdvanceSavestateOperation();
    void PublishStateIfChanged(bool force = false);
    void RebuildLibrarySnapshot();

    void HandleControlMessage(u64 client_id, std::string json);
    void HandleBootCommand(u64 client_id, qint64 cmd_id, const QJsonObject& obj);
    void HandleSetPausedCommand(u64 client_id, qint64 cmd_id, const QJsonObject& obj);
    void HandleSaveOrLoadCommand(u64 client_id, qint64 cmd_id, bool is_load);
    void SendCommandResult(u64 client_id, qint64 cmd_id, bool ok, const QString& message = {});

    u32 SelectSaveSlot() const;
    std::optional<std::pair<u32, u64>> SelectLoadSlot() const;
    void RefreshNewestSaveTime();
    QString FormatLoadError(Core::System::ResultStatus result) const;

    GMainWindow& main_window;
    GRenderWindow& render_window;

    QPointer<QLabel> status_label;
    QTimer poll_timer;

    std::shared_ptr<NetworkStreamer> streamer;
    AvahiPublisher avahi;

    bool active = false;
    u64 session_generation = 0;
    u64 active_program_id = 0;
    bool active_session_has_video = false;

    bool remote_boot_in_progress = false;
    QString remote_boot_error;

    std::optional<InFlightSavestate> in_flight_savestate;

    bool cached_was_idle = true;
    bool cached_was_paused = false;
    u64 cached_session_gen_for_saves = 0;
    bool need_save_refresh = true;
    u64 cached_newest_save_epoch_sec = 0;

    std::string last_published_state_json;

    bool has_library_snapshot = false;
    u64 library_rev = 0;
    std::vector<QString> library_paths;
    std::vector<QString> library_titles;
    QHash<QString, int> library_id_by_path;
    std::vector<QByteArray> last_library_game_jsons;
    QHash<QString, QString> icon_b64_cache;
};

} // namespace NetworkStreaming
