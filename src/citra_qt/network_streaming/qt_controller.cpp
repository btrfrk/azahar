// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
#include <QAction>
#include <QApplication>
#include <QBuffer>
#include <QFileInfo>
#include <QFrame>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLabel>
#include <QMetaObject>
#include <QSet>
#include <QSignalBlocker>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QStatusBar>
#include <QWindow>

#include "citra_qt/bootmanager.h"
#include "citra_qt/citra_qt.h"
#include "citra_qt/game_list.h"
#include "citra_qt/game_list_p.h"
#include "citra_qt/network_streaming/network_streamer.h"
#include "citra_qt/network_streaming/qt_controller.h"
#include "citra_qt/uisettings.h"
#include "common/logging/log.h"
#include "common/play_time_manager.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/loader/loader.h"
#include "core/movie.h"
#include "core/savestate.h"
#include "core/hle/service/fs/archive.h"
#ifdef ENABLE_FFMPEG
#include "video_core/video_dumper/video_dumper.h"
#endif

namespace NetworkStreaming {

namespace {

constexpr int kPollIntervalMs = 100;
constexpr auto kSavestateDeadline = std::chrono::seconds(8);
constexpr std::size_t kMaxLibraryChunkBytes = 256 * 1024;
constexpr std::size_t kChunkEnvelopeReserve = 256;
constexpr std::size_t kMaxGamesBytesPerChunk = kMaxLibraryChunkBytes - kChunkEnvelopeReserve;

bool TryGetJsonInt(const QJsonObject& obj, const QString& key, qint64& out) {
    const QJsonValue val = obj.value(key);
    if (!val.isDouble()) {
        return false;
    }
    const double d = val.toDouble();
    if (!std::isfinite(d) || d < -9007199254740991.0 || d > 9007199254740991.0 ||
        std::trunc(d) != d) {
        return false;
    }
    out = static_cast<qint64>(d);
    return true;
}

QString BasenameWithoutExtension(const QString& full_path) {
    std::string dir;
    std::string filename;
    std::string ext;
    Common::SplitPath(full_path.toStdString(), &dir, &filename, &ext);
    if (!filename.empty()) {
        return QString::fromStdString(filename);
    }
    const QFileInfo info(full_path);
    const QString base = info.completeBaseName();
    if (!base.isEmpty()) {
        return base;
    }
    const QString name = info.fileName();
    if (!name.isEmpty()) {
        return name;
    }
    return QStringLiteral("Unknown");
}

} // namespace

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

    poll_timer.setInterval(kPollIntervalMs);
    connect(&poll_timer, &QTimer::timeout, this, &Controller::OnTimerTick);

    if (main_window.game_list) {
        connect(main_window.game_list, &GameList::PopulatingCompleted, this,
                &Controller::RebuildLibrarySnapshot);
    }

    streamer->SetClientStatusCallback([this](bool connected) {
        QMetaObject::invokeMethod(
            this,
            [this, connected] { UpdateStatusLabel(active && connected); },
            Qt::QueuedConnection);
    });

    streamer->SetControlCallback([this](u64 client_id, std::string json) {
        QMetaObject::invokeMethod(
            this,
            [this, client_id, json = std::move(json)]() mutable {
                HandleControlMessage(client_id, std::move(json));
            },
            Qt::QueuedConnection);
    });

    connect(&main_window, &GMainWindow::EmulationStarting, this, [this](EmuThread*) {
        ++session_generation;
        u64 pid = 0;
        if (main_window.system.GetAppLoader().ReadProgramId(pid) != Loader::ResultStatus::Success) {
            pid = 0;
        }
        active_program_id = pid;
        active_session_has_video =
            (Settings::GetWorkingGraphicsAPI() == Settings::GraphicsAPI::Vulkan);
        need_save_refresh = true;
        if (active && !active_session_has_video) {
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
        streamer->SetControlCallback(nullptr);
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

    last_published_state_json.clear();
    need_save_refresh = true;
    PublishStateIfChanged(true);

    if (!streamer->Start(NetworkStreamer::kDefaultPort)) {
        LOG_WARNING(Frontend,
                    "Failed to start Touch Screen streaming server on TCP port {}",
                    NetworkStreamer::kDefaultPort);
        return;
    }

    render_window.SetBottomScreenCaptureSink(streamer);
    active = true;
    UpdateStatusLabel(false);
    OnTimerTick();
    poll_timer.start();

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
    poll_timer.stop();
    in_flight_savestate.reset();
    last_published_state_json.clear();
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

void Controller::OnTimerTick() {
    if (!active) {
        return;
    }
    AdvanceSavestateOperation();
    PublishStateIfChanged();
}

void Controller::AdvanceSavestateOperation() {
    if (!in_flight_savestate.has_value()) {
        return;
    }

    InFlightSavestate& op = *in_flight_savestate;
    if (!main_window.emu_thread || op.session_gen != session_generation) {
        const auto finished = op;
        in_flight_savestate.reset();
        SendCommandResult(finished.client_id, finished.command_id, false, tr("Game stopped"));
        return;
    }

    const bool is_paused = !main_window.emu_thread->IsRunning() ||
                           main_window.system.frame_limiter.IsFrameAdvancing();
    const auto now = std::chrono::steady_clock::now();

    if (!op.counter_completed &&
        main_window.system.GetSaveStateCompletionCount() != op.initial_counter) {
        op.counter_completed = true;
    }

    if (op.counter_completed) {
        if (!op.is_load || !is_paused) {
            const auto finished = op;
            in_flight_savestate.reset();
            need_save_refresh = true;
            if (!finished.is_load && main_window.system.IsPoweredOn()) {
                main_window.UpdateSaveStates();
            }
            SendCommandResult(finished.client_id, finished.command_id, true,
                              finished.is_load ? tr("Loaded") : tr("Saved"));
            return;
        }

        if (main_window.system.frame_limiter.IsWaitingForFrameAdvance()) {
            main_window.system.frame_limiter.AdvanceFrame();
            ++op.pulses_sent;
            if (op.pulses_sent >= 2) {
                const auto finished = op;
                in_flight_savestate.reset();
                need_save_refresh = true;
                SendCommandResult(finished.client_id, finished.command_id, true, tr("Loaded"));
            }
            return;
        }

        if (now >= op.deadline) {
            const auto finished = op;
            in_flight_savestate.reset();
            need_save_refresh = true;
            SendCommandResult(finished.client_id, finished.command_id, true, tr("Loaded"));
        }
        return;
    }

    if (now >= op.deadline) {
        const auto finished = op;
        in_flight_savestate.reset();
        SendCommandResult(finished.client_id, finished.command_id, false, tr("Timed out"));
        return;
    }

    if (is_paused && main_window.system.frame_limiter.IsWaitingForFrameAdvance()) {
        main_window.system.frame_limiter.AdvanceFrame();
    }
}

void Controller::PublishStateIfChanged(bool force) {
    if ((!active && !force) || !streamer) {
        return;
    }

    const bool is_idle = (main_window.emu_thread == nullptr);
    const bool is_paused =
        !is_idle && (!main_window.emu_thread->IsRunning() ||
                     main_window.system.frame_limiter.IsFrameAdvancing());

    if (is_idle) {
        cached_was_idle = true;
        cached_newest_save_epoch_sec = 0;
    } else if (cached_was_idle || cached_session_gen_for_saves != session_generation ||
               cached_was_paused != is_paused || need_save_refresh) {
        RefreshNewestSaveTime();
        cached_was_idle = false;
        cached_session_gen_for_saves = session_generation;
        cached_was_paused = is_paused;
        need_save_refresh = false;
    }

    int game_id = -1;
    if (!is_idle && has_library_snapshot && !main_window.game_path.isEmpty()) {
        const auto it = library_id_by_path.constFind(main_window.game_path);
        if (it != library_id_by_path.cend()) {
            game_id = it.value();
        }
    }

    QString title;
    if (!is_idle) {
        title = main_window.game_title.simplified();
        if (title.isEmpty()) {
            if (game_id >= 0 && static_cast<std::size_t>(game_id) < library_titles.size()) {
                title = library_titles[static_cast<std::size_t>(game_id)];
            } else if (!main_window.game_path.isEmpty()) {
                title = BasenameWithoutExtension(main_window.game_path);
            }
        }
    }

    const QString state_str = is_idle     ? QStringLiteral("idle")
                              : is_paused ? QStringLiteral("paused")
                                          : QStringLiteral("running");
    const bool video = is_idle || active_session_has_video;

    QJsonObject obj;
    obj.insert(QStringLiteral("type"), QStringLiteral("state"));
    obj.insert(QStringLiteral("capabilities"),
               QJsonArray{QStringLiteral("library"), QStringLiteral("pause"),
                          QStringLiteral("savestates")});
    obj.insert(QStringLiteral("state"), state_str);
    obj.insert(QStringLiteral("title"), title);
    obj.insert(QStringLiteral("libraryRev"), static_cast<qint64>(library_rev));
    obj.insert(QStringLiteral("gameId"), game_id);
    obj.insert(QStringLiteral("newestSaveEpochSec"),
               static_cast<qint64>(cached_newest_save_epoch_sec));
    obj.insert(QStringLiteral("video"), video);

    std::string serialized = QJsonDocument(obj).toJson(QJsonDocument::Compact).toStdString();
    if (serialized == last_published_state_json) {
        return;
    }
    last_published_state_json = serialized;
    streamer->PublishState(std::move(serialized));
}

void Controller::RebuildLibrarySnapshot() {
    if (!main_window.game_list) {
        return;
    }
    QStandardItemModel* model = main_window.game_list->GetModel();
    if (!model) {
        return;
    }

    struct RawEntry {
        QString full_path;
        QString title;
        bool favorite = false;
        u64 play_time_sec = 0;
        QString icon_b64;
    };

    std::vector<RawEntry> entries;
    QSet<QString> seen_paths;

    QStandardItem* root = model->invisibleRootItem();
    const int folder_count = root ? root->rowCount() : 0;
    for (int r = 0; r < folder_count; ++r) {
        QStandardItem* folder = root->child(r, 0);
        if (!folder) {
            continue;
        }
        const auto folder_type = static_cast<GameListItemType>(folder->type());
        if (folder_type != GameListItemType::CustomDir &&
            folder_type != GameListItemType::InstalledDir) {
            continue;
        }

        const int child_count = folder->rowCount();
        for (int c = 0; c < child_count; ++c) {
            QStandardItem* child = folder->child(c, 0);
            if (!child || static_cast<GameListItemType>(child->type()) != GameListItemType::Game) {
                continue;
            }

            const QString full_path = child->data(GameListItemPath::FullPathRole).toString();
            if (full_path.isEmpty() || seen_paths.contains(full_path)) {
                continue;
            }
            seen_paths.insert(full_path);

            QString title = child->data(GameListItemPath::TitleRole).toString().simplified();
            if (title.isEmpty()) {
                title = BasenameWithoutExtension(full_path);
            }

            const u64 program_id = child->data(GameListItemPath::ProgramIdRole).toULongLong();
            const bool favorite =
                program_id != 0 && UISettings::values.favorited_ids.contains(program_id);
            const u64 play_time_sec =
                (program_id != 0 && main_window.play_time_manager)
                    ? main_window.play_time_manager->GetPlayTime(program_id)
                    : 0;

            QString icon_b64;
            const QImage icon = child->data(GameListItemPath::LargeIconRole).value<QImage>();
            if (!icon.isNull()) {
                const auto cached = icon_b64_cache.constFind(full_path);
                if (cached != icon_b64_cache.cend()) {
                    icon_b64 = cached.value();
                } else {
                    QByteArray png_bytes;
                    QBuffer buffer(&png_bytes);
                    buffer.open(QIODevice::WriteOnly);
                    if (icon.save(&buffer, "PNG") && !png_bytes.isEmpty()) {
                        icon_b64 = QString::fromLatin1(png_bytes.toBase64());
                        icon_b64_cache.insert(full_path, icon_b64);
                    }
                }
            } else {
                icon_b64_cache.remove(full_path);
            }

            entries.push_back(RawEntry{
                .full_path = full_path,
                .title = std::move(title),
                .favorite = favorite,
                .play_time_sec = play_time_sec,
                .icon_b64 = std::move(icon_b64),
            });
        }
    }

    for (auto it = icon_b64_cache.begin(); it != icon_b64_cache.end();) {
        if (!seen_paths.contains(it.key())) {
            it = icon_b64_cache.erase(it);
        } else {
            ++it;
        }
    }

    std::sort(entries.begin(), entries.end(), [](const RawEntry& a, const RawEntry& b) {
        if (a.favorite != b.favorite) {
            return a.favorite > b.favorite;
        }
        if (a.play_time_sec != b.play_time_sec) {
            return a.play_time_sec > b.play_time_sec;
        }
        const int cmp = QString::compare(a.title, b.title, Qt::CaseInsensitive);
        if (cmp != 0) {
            return cmp < 0;
        }
        if (a.title != b.title) {
            return a.title < b.title;
        }
        return a.full_path < b.full_path;
    });

    std::vector<QJsonObject> game_objects;
    std::vector<QByteArray> game_jsons;
    game_objects.reserve(entries.size());
    game_jsons.reserve(entries.size());

    for (std::size_t i = 0; i < entries.size(); ++i) {
        const RawEntry& entry = entries[i];
        QJsonObject game_obj;
        game_obj.insert(QStringLiteral("id"), static_cast<int>(i));
        game_obj.insert(QStringLiteral("title"), entry.title);
        game_obj.insert(QStringLiteral("favorite"), entry.favorite);
        game_obj.insert(QStringLiteral("playTimeSec"), static_cast<qint64>(entry.play_time_sec));
        if (!entry.icon_b64.isEmpty()) {
            game_obj.insert(QStringLiteral("iconPngB64"), entry.icon_b64);
        }
        QByteArray bytes = QJsonDocument(game_obj).toJson(QJsonDocument::Compact);
        game_objects.push_back(std::move(game_obj));
        game_jsons.push_back(std::move(bytes));
    }

    library_paths.clear();
    library_titles.clear();
    library_id_by_path.clear();
    library_paths.reserve(entries.size());
    library_titles.reserve(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        library_paths.push_back(entries[i].full_path);
        library_titles.push_back(entries[i].title);
        library_id_by_path.insert(entries[i].full_path, static_cast<int>(i));
    }

    if (has_library_snapshot && game_jsons == last_library_game_jsons) {
        if (active) {
            PublishStateIfChanged();
        }
        return;
    }

    std::vector<QJsonArray> batches;
    if (game_objects.empty()) {
        batches.emplace_back();
    } else {
        QJsonArray current_batch;
        std::size_t current_bytes = 0;
        for (std::size_t i = 0; i < game_objects.size(); ++i) {
            const std::size_t item_bytes = static_cast<std::size_t>(game_jsons[i].size());
            const std::size_t added_bytes = (current_batch.isEmpty() ? 0 : 1) + item_bytes;
            if (!current_batch.isEmpty() && current_bytes + added_bytes > kMaxGamesBytesPerChunk) {
                batches.push_back(std::move(current_batch));
                current_batch = QJsonArray{};
                current_bytes = 0;
            }
            if (!current_batch.isEmpty()) {
                current_bytes += 1;
            }
            current_batch.append(game_objects[i]);
            current_bytes += item_bytes;
        }
        if (!current_batch.isEmpty()) {
            batches.push_back(std::move(current_batch));
        }
    }

    const u64 new_rev = library_rev + 1;
    const int chunk_count = static_cast<int>(batches.size());
    std::vector<std::string> chunks;
    chunks.reserve(batches.size());
    for (int idx = 0; idx < chunk_count; ++idx) {
        QJsonObject chunk_obj;
        chunk_obj.insert(QStringLiteral("type"), QStringLiteral("library"));
        chunk_obj.insert(QStringLiteral("rev"), static_cast<qint64>(new_rev));
        chunk_obj.insert(QStringLiteral("index"), idx);
        chunk_obj.insert(QStringLiteral("count"), chunk_count);
        chunk_obj.insert(QStringLiteral("games"), batches[static_cast<std::size_t>(idx)]);
        chunks.push_back(QJsonDocument(chunk_obj).toJson(QJsonDocument::Compact).toStdString());
    }

    has_library_snapshot = true;
    library_rev = new_rev;
    last_library_game_jsons = std::move(game_jsons);

    if (active) {
        PublishStateIfChanged();
    }
    if (streamer) {
        streamer->PublishLibrary(std::make_shared<const std::vector<std::string>>(std::move(chunks)));
    }
}

void Controller::HandleControlMessage(u64 client_id, std::string json) {
    if (!active) {
        return;
    }

    QJsonParseError parse_error{};
    const QJsonDocument doc =
        QJsonDocument::fromJson(QByteArray::fromStdString(json), &parse_error);
    if (parse_error.error != QJsonParseError::NoError || !doc.isObject()) {
        LOG_WARNING(Frontend, "NetworkStreaming: ignoring malformed control JSON: {}",
                    parse_error.errorString().toStdString());
        return;
    }

    const QJsonObject obj = doc.object();
    qint64 cmd_id = 0;
    if (!TryGetJsonInt(obj, QStringLiteral("id"), cmd_id)) {
        LOG_WARNING(Frontend, "NetworkStreaming: ignoring control JSON without integer id");
        return;
    }

    if (QApplication::activeModalWidget() != nullptr ||
        QApplication::activePopupWidget() != nullptr ||
        QGuiApplication::modalWindow() != nullptr) {
        SendCommandResult(client_id, cmd_id, false, tr("Close the dialog on the desktop first"));
        OnTimerTick();
        return;
    }

    const QJsonValue cmd_val = obj.value(QStringLiteral("cmd"));
    if (!cmd_val.isString()) {
        SendCommandResult(client_id, cmd_id, false, tr("Unknown command"));
        OnTimerTick();
        return;
    }
    const QString cmd = cmd_val.toString();

    if (in_flight_savestate.has_value() && cmd != QStringLiteral("set_paused")) {
        SendCommandResult(client_id, cmd_id, false, tr("Busy"));
        OnTimerTick();
        return;
    }

    if (cmd == QStringLiteral("boot")) {
        HandleBootCommand(client_id, cmd_id, obj);
    } else if (cmd == QStringLiteral("set_paused")) {
        HandleSetPausedCommand(client_id, cmd_id, obj);
    } else if (cmd == QStringLiteral("save_state")) {
        HandleSaveOrLoadCommand(client_id, cmd_id, false);
    } else if (cmd == QStringLiteral("load_state")) {
        HandleSaveOrLoadCommand(client_id, cmd_id, true);
    } else {
        SendCommandResult(client_id, cmd_id, false, tr("Unknown command"));
    }

    OnTimerTick();
}

void Controller::HandleBootCommand(u64 client_id, qint64 cmd_id, const QJsonObject& obj) {
    qint64 req_rev = -1;
    qint64 req_game = -1;
    if (!has_library_snapshot || !TryGetJsonInt(obj, QStringLiteral("rev"), req_rev) ||
        !TryGetJsonInt(obj, QStringLiteral("game"), req_game) ||
        req_rev != static_cast<qint64>(library_rev) || req_game < 0 ||
        static_cast<std::size_t>(req_game) >= library_paths.size()) {
        SendCommandResult(client_id, cmd_id, false, tr("Game list changed"));
        return;
    }

#ifdef ENABLE_FFMPEG
    if (const auto video_dumper = main_window.system.GetVideoDumper();
        (video_dumper && video_dumper->IsDumping()) || main_window.game_shutdown_delayed ||
        main_window.video_dumping_on_start) {
        SendCommandResult(client_id, cmd_id, false, tr("Video dumping is active"));
        return;
    }
#else
    if (main_window.game_shutdown_delayed || main_window.video_dumping_on_start) {
        SendCommandResult(client_id, cmd_id, false, tr("Video dumping is active"));
        return;
    }
#endif

    if (main_window.movie.GetPlayMode() == Core::Movie::PlayMode::Recording ||
        main_window.movie.GetPlayMode() == Core::Movie::PlayMode::Playing ||
        main_window.movie_record_on_start || main_window.movie_playback_on_start) {
        SendCommandResult(client_id, cmd_id, false, tr("Movie is active"));
        return;
    }

    const QString target_path = library_paths[static_cast<std::size_t>(req_game)];
    if (target_path.endsWith(QStringLiteral(".cia"), Qt::CaseInsensitive)) {
        SendCommandResult(client_id, cmd_id, false, tr("CIA must be installed first"));
        return;
    }

    const auto is_widget_fullscreen = [](const QWidget* widget) {
        if (!widget) {
            return false;
        }
        if (widget->isFullScreen()) {
            return true;
        }
        if (const QWindow* wh = widget->windowHandle()) {
            return (wh->windowStates() & Qt::WindowFullScreen) != 0;
        }
        return false;
    };

    auto* const action_single_window =
        main_window.findChild<QAction*>(QStringLiteral("action_Single_Window_Mode"));
    auto* const action_fullscreen =
        main_window.findChild<QAction*>(QStringLiteral("action_Fullscreen"));

    const bool was_running = (main_window.emu_thread != nullptr || main_window.emulation_running);
    const bool single_window = action_single_window != nullptr
                                   ? action_single_window->isChecked()
                                   : UISettings::values.single_window_mode.GetValue();
    const bool action_was_fullscreen =
        action_fullscreen != nullptr && action_fullscreen->isChecked();
    const bool main_was_fullscreen = is_widget_fullscreen(&main_window);
    const bool render_was_fullscreen = !single_window && is_widget_fullscreen(&render_window);
    const bool render_was_maximized =
        !single_window && !render_was_fullscreen && render_window.isMaximized();
    const bool secondary_was_fullscreen =
        main_window.secondary_window != nullptr && main_window.secondary_window->isVisible() &&
        is_widget_fullscreen(main_window.secondary_window);
    const QByteArray saved_main_geom = UISettings::values.geometry;
    const QByteArray saved_render_geom = UISettings::values.renderwindow_geometry;
    const QByteArray saved_secondary_geom = UISettings::values.secondarywindow_geometry;

    if (was_running) {
        // Suppress HideFullscreen() inside ShutdownGame() so switching games never sends an
        // unfullscreen/restoreGeometry transition to the window manager or Wayland compositor.
        if (action_was_fullscreen && action_fullscreen != nullptr) {
            const QSignalBlocker blocker(action_fullscreen);
            action_fullscreen->setChecked(false);
        }
        main_window.OnStopGame();
        if (action_was_fullscreen && action_fullscreen != nullptr) {
            const QSignalBlocker blocker(action_fullscreen);
            action_fullscreen->setChecked(true);
        }
        render_window.TouchReleasedNormalized();
        if (streamer) {
            streamer->ClearCachedFrame();
        }
    }

    remote_boot_error.clear();
    remote_boot_in_progress = true;
    {
        SCOPE_EXIT({ remote_boot_in_progress = false; });
        main_window.BootGame(target_path);
    }

    if (action_was_fullscreen || main_was_fullscreen) {
        UISettings::values.geometry = saved_main_geom;
    }
    if (action_was_fullscreen || render_was_fullscreen) {
        UISettings::values.renderwindow_geometry = saved_render_geom;
    }
    if (secondary_was_fullscreen) {
        UISettings::values.secondarywindow_geometry = saved_secondary_geom;
    }

    if (main_window.emu_thread != nullptr) {
        const auto enforce_fullscreen = [](QWidget& widget) {
            widget.setWindowState((widget.windowState() & ~(Qt::WindowMinimized | Qt::WindowMaximized)) |
                                  Qt::WindowFullScreen);
            if (QWindow* wh = widget.windowHandle()) {
                wh->setWindowStates((wh->windowStates() & ~(Qt::WindowMinimized | Qt::WindowMaximized)) |
                                    Qt::WindowFullScreen);
            }
            widget.showFullScreen();
        };

        if (single_window) {
            if (action_was_fullscreen || main_was_fullscreen) {
                if (!is_widget_fullscreen(&main_window)) {
                    enforce_fullscreen(main_window);
                }
                const u64 expected_gen = session_generation;
                QMetaObject::invokeMethod(
                    this,
                    [this, expected_gen, action_single_window, is_widget_fullscreen,
                     enforce_fullscreen] {
                        const bool cur_single =
                            action_single_window != nullptr
                                ? action_single_window->isChecked()
                                : UISettings::values.single_window_mode.GetValue();
                        if (session_generation == expected_gen &&
                            main_window.emu_thread != nullptr && cur_single &&
                            !is_widget_fullscreen(&main_window)) {
                            enforce_fullscreen(main_window);
                        }
                    },
                    Qt::QueuedConnection);
            }
        } else if (action_was_fullscreen || render_was_fullscreen) {
            enforce_fullscreen(render_window);
            const u64 expected_gen = session_generation;
            QMetaObject::invokeMethod(
                this,
                [this, expected_gen, action_single_window, enforce_fullscreen] {
                    const bool cur_single = action_single_window != nullptr
                                                ? action_single_window->isChecked()
                                                : UISettings::values.single_window_mode.GetValue();
                    if (session_generation == expected_gen && main_window.emu_thread != nullptr &&
                        !cur_single) {
                        enforce_fullscreen(render_window);
                    }
                },
                Qt::QueuedConnection);
        } else if (render_was_maximized && !render_window.isMaximized()) {
            render_window.showMaximized();
        }

        if (secondary_was_fullscreen && main_window.secondary_window != nullptr) {
            const u64 expected_gen = session_generation;
            connect(
                &render_window, &GRenderWindow::FirstFrameDisplayed, this,
                [this, expected_gen, saved_secondary_geom, enforce_fullscreen] {
                    if (session_generation != expected_gen || !main_window.emulation_running ||
                        !main_window.secondary_window) {
                        return;
                    }
                    if (main_window.secondary_window->isVisible()) {
                        UISettings::values.secondarywindow_geometry = saved_secondary_geom;
                        enforce_fullscreen(*main_window.secondary_window);
                    }
                },
                static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::SingleShotConnection));
        }

        SendCommandResult(client_id, cmd_id, true);
    } else {
        if (was_running && action_was_fullscreen) {
            main_window.HideFullscreen();
        }
        Settings::RestoreGlobalState(false);
        main_window.UpdateStatusButtons();
        const QString err =
            remote_boot_error.isEmpty() ? tr("Could not start game") : remote_boot_error;
        SendCommandResult(client_id, cmd_id, false, err);
    }
}

void Controller::HandleSetPausedCommand(u64 client_id, qint64 cmd_id, const QJsonObject& obj) {
    const QJsonValue paused_val = obj.value(QStringLiteral("paused"));
    if (!paused_val.isBool()) {
        SendCommandResult(client_id, cmd_id, false, tr("Invalid command"));
        return;
    }

    if (!main_window.emu_thread || !main_window.emulation_running) {
        SendCommandResult(client_id, cmd_id, false, tr("No game running"));
        return;
    }

    const bool currently_paused = !main_window.emu_thread->IsRunning() ||
                                  main_window.system.frame_limiter.IsFrameAdvancing();
    const bool want_paused = paused_val.toBool();
    if (want_paused && !currently_paused) {
        main_window.OnPauseGame();
    } else if (!want_paused && currently_paused) {
        main_window.OnResumeGame(false);
    }

    SendCommandResult(client_id, cmd_id, true);
}

void Controller::HandleSaveOrLoadCommand(u64 client_id, qint64 cmd_id, bool is_load) {
    if (!main_window.emu_thread || !main_window.system.IsPoweredOn()) {
        SendCommandResult(client_id, cmd_id, false, tr("No game running"));
        return;
    }

    u32 slot = 1;
    if (is_load) {
        const auto load_slot = SelectLoadSlot();
        if (!load_slot.has_value()) {
            SendCommandResult(client_id, cmd_id, false, tr("No savestate"));
            return;
        }
        slot = load_slot->first;
    } else {
        slot = SelectSaveSlot();
    }

    const u32 initial_counter = main_window.system.GetSaveStateCompletionCount();
    const auto signal =
        is_load ? Core::System::Signal::Load : Core::System::Signal::Save;
    if (!main_window.system.SendSignal(signal, slot)) {
        SendCommandResult(client_id, cmd_id, false, tr("Busy"));
        return;
    }

    in_flight_savestate = InFlightSavestate{
        .client_id = client_id,
        .command_id = cmd_id,
        .session_gen = session_generation,
        .initial_counter = initial_counter,
        .is_load = is_load,
        .counter_completed = false,
        .pulses_sent = 0,
        .deadline = std::chrono::steady_clock::now() + kSavestateDeadline,
    };
}

void Controller::SendCommandResult(u64 client_id, qint64 cmd_id, bool ok, const QString& message) {
    if (!streamer) {
        return;
    }
    QJsonObject obj;
    obj.insert(QStringLiteral("type"), QStringLiteral("result"));
    obj.insert(QStringLiteral("id"), cmd_id);
    obj.insert(QStringLiteral("ok"), ok);
    obj.insert(QStringLiteral("message"), message);
    streamer->SendResult(client_id,
                         QJsonDocument(obj).toJson(QJsonDocument::Compact).toStdString());
}

u32 Controller::SelectSaveSlot() const {
    const auto savestates =
        Core::ListSaveStates(active_program_id, main_window.movie.GetCurrentMovieID());
    std::array<bool, Core::SaveStateSlotCount> occupied{};
    u32 oldest_slot = 1;
    u64 oldest_time = std::numeric_limits<u64>::max();

    for (const auto& state : savestates) {
        if (state.slot == 0 || state.slot >= Core::SaveStateSlotCount) {
            continue;
        }
        occupied[state.slot] = true;
        if (state.time < oldest_time) {
            oldest_time = state.time;
            oldest_slot = state.slot;
        }
    }

    for (u32 slot = 1; slot < Core::SaveStateSlotCount; ++slot) {
        if (!occupied[slot]) {
            return slot;
        }
    }
    return oldest_slot;
}

std::optional<std::pair<u32, u64>> Controller::SelectLoadSlot() const {
    const auto savestates =
        Core::ListSaveStates(active_program_id, main_window.movie.GetCurrentMovieID());
    std::optional<std::pair<u32, u64>> best;
    for (const auto& state : savestates) {
        if (state.slot == 0 || state.slot >= Core::SaveStateSlotCount) {
            continue;
        }
        if (state.status == Core::SaveStateInfo::ValidationStatus::BuildMismatch) {
            continue;
        }
        if (!best.has_value() || state.time > best->second) {
            best = std::make_pair(state.slot, std::max<u64>(1, state.time));
        }
    }
    return best;
}

void Controller::RefreshNewestSaveTime() {
    const auto best = SelectLoadSlot();
    cached_newest_save_epoch_sec = best.has_value() ? best->second : 0;
}

bool Controller::HandleCoreError(Core::System::ResultStatus result, const std::string& details) {
    if (!in_flight_savestate.has_value() || in_flight_savestate->counter_completed) {
        return false;
    }
    if (result != Core::System::ResultStatus::ErrorSavestate &&
        result != Core::System::ResultStatus::ErrorSavestateBuildMismatch) {
        return false;
    }

    const InFlightSavestate finished = *in_flight_savestate;
    in_flight_savestate.reset();

    QString msg;
    if (result == Core::System::ResultStatus::ErrorSavestateBuildMismatch) {
        msg = tr("Savestate is from a different Azahar build");
    } else {
        msg = QString::fromStdString(details).trimmed();
        if (msg.isEmpty()) {
            msg = finished.is_load ? tr("Failed to load savestate") : tr("Failed to save state");
        }
    }

    if (main_window.emu_thread) {
        main_window.emu_thread->SetRunning(true);
    }

    need_save_refresh = true;
    SendCommandResult(finished.client_id, finished.command_id, false, msg);
    OnTimerTick();
    return true;
}

bool Controller::HandleLoadError(Core::System::ResultStatus result) {
    if (!remote_boot_in_progress) {
        return false;
    }
    remote_boot_error = FormatLoadError(result);
    return true;
}

QString Controller::FormatLoadError(Core::System::ResultStatus result) const {
    switch (result) {
    case Core::System::ResultStatus::ErrorLoader_ErrorEncrypted:
        return tr("Encrypted application");
    case Core::System::ResultStatus::ErrorGetLoader:
    case Core::System::ResultStatus::ErrorSystemMode:
    case Core::System::ResultStatus::ErrorLoader_ErrorInvalidFormat:
        return tr("Invalid application format");
    case Core::System::ResultStatus::ErrorLoader_ErrorGbaTitle:
        return tr("GBA Virtual Console is not supported");
    case Core::System::ResultStatus::ErrorArticDisconnected:
        return tr("Artic Server error");
    case Core::System::ResultStatus::ErrorN3DSApplication:
        return tr("Requires New 3DS mode");
    case Core::System::ResultStatus::ErrorLoader_ErrorPatches:
        return tr("Error applying patches");
    case Core::System::ResultStatus::ErrorLoader_ErrorPatchesInvalidTitle:
        return tr("Patch is for a different application");
    case Core::System::ResultStatus::ErrorLoader:
        return tr("Could not load application");
    default:
        return tr("Could not start game");
    }
}

} // namespace NetworkStreaming
