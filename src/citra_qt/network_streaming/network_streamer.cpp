// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstring>
#include <optional>
#include <utility>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <fmt/format.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
}

#include "citra_qt/network_streaming/client_socket.h"
#include "citra_qt/network_streaming/network_streamer.h"
#include "common/logging/log.h"
#include "common/scope_exit.h"
#include "core/frontend/emu_window.h"

namespace NetworkStreaming {

namespace {

constexpr int kSendBufferSize = 131072;
constexpr int kSendTimeoutSec = 2;
constexpr auto kHeartbeatInterval = std::chrono::seconds(5);

class H264Encoder {
public:
    H264Encoder() = default;
    ~H264Encoder() {
        Reset();
    }

    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    [[nodiscard]] bool IsInitialized() const noexcept {
        return codec_ctx != nullptr && filter_graph != nullptr && !codec_config.empty();
    }

    [[nodiscard]] u32 Width() const noexcept {
        return width;
    }

    [[nodiscard]] u32 Height() const noexcept {
        return height;
    }

    [[nodiscard]] Frontend::CapturePixelFormat Format() const noexcept {
        return format;
    }

    [[nodiscard]] const std::vector<u8>& CodecConfig() const noexcept {
        return codec_config;
    }

    void Reset() {
        if (pkt) {
            av_packet_free(&pkt);
        }
        if (filt_frame) {
            av_frame_free(&filt_frame);
        }
        if (src_frame) {
            av_frame_free(&src_frame);
        }
        if (filter_graph) {
            avfilter_graph_free(&filter_graph);
        }
        buffer_src = nullptr;
        buffer_sink = nullptr;
        if (codec_ctx) {
            avcodec_free_context(&codec_ctx);
        }
        codec_config.clear();
        width = 0;
        height = 0;
        next_pts = 0;
    }

    bool Init(u32 new_width, u32 new_height, Frontend::CapturePixelFormat new_format) {
        Reset();

        const AVCodec* codec = avcodec_find_encoder_by_name("libx264");
        if (!codec) {
            LOG_ERROR(Frontend, "NetworkStreamer: libx264 encoder not found");
            return false;
        }

        codec_ctx = avcodec_alloc_context3(codec);
        if (!codec_ctx) {
            LOG_ERROR(Frontend, "NetworkStreamer: failed to allocate AVCodecContext");
            return false;
        }

        const s64 bit_rate = (new_width > 320 || new_height > 240) ? 4'000'000 : 2'000'000;
        codec_ctx->width = static_cast<int>(new_width);
        codec_ctx->height = static_cast<int>(new_height);
        codec_ctx->pix_fmt = AV_PIX_FMT_YUV420P;
        codec_ctx->time_base = AVRational{1, 60};
        codec_ctx->framerate = AVRational{60, 1};
        codec_ctx->gop_size = 60;
        codec_ctx->max_b_frames = 0;
        codec_ctx->bit_rate = bit_rate;
        codec_ctx->rc_max_rate = bit_rate;
        codec_ctx->rc_buffer_size = static_cast<int>(bit_rate / 5);
        codec_ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

        AVDictionary* opts = nullptr;
        SCOPE_EXIT({ av_dict_free(&opts); });
        av_dict_set(&opts, "preset", "ultrafast", 0);
        av_dict_set(&opts, "tune", "zerolatency", 0);
        av_dict_set(&opts, "profile", "baseline", 0);
        av_dict_set(&opts, "x264-params", "ref=1:bframes=0", 0);
        av_dict_set(&opts, "forced-idr", "1", 0);

        if (avcodec_open2(codec_ctx, codec, &opts) < 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: avcodec_open2(libx264) failed for {}x{}",
                      new_width, new_height);
            Reset();
            return false;
        }

        if (!codec_ctx->extradata || codec_ctx->extradata_size <= 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: libx264 produced empty extradata");
            Reset();
            return false;
        }
        codec_config.assign(codec_ctx->extradata,
                            codec_ctx->extradata + codec_ctx->extradata_size);

        const AVPixelFormat src_pix_fmt = new_format == Frontend::CapturePixelFormat::RGBA8
                                              ? AV_PIX_FMT_RGBA
                                              : AV_PIX_FMT_BGRA;

        filter_graph = avfilter_graph_alloc();
        const AVFilter* src_filter = avfilter_get_by_name("buffer");
        const AVFilter* sink_filter = avfilter_get_by_name("buffersink");
        if (!filter_graph || !src_filter || !sink_filter) {
            LOG_ERROR(Frontend, "NetworkStreamer: failed to allocate libavfilter graph");
            Reset();
            return false;
        }

        const std::string in_args =
            fmt::format("video_size={}x{}:pix_fmt={}:time_base=1/60:pixel_aspect=1/1", new_width,
                        new_height, static_cast<int>(src_pix_fmt));
        if (avfilter_graph_create_filter(&buffer_src, src_filter, "in", in_args.c_str(), nullptr,
                                         filter_graph) < 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: failed to create buffer source filter");
            Reset();
            return false;
        }
        if (avfilter_graph_create_filter(&buffer_sink, sink_filter, "out", nullptr, nullptr,
                                         filter_graph) < 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: failed to create buffer sink filter");
            Reset();
            return false;
        }

        AVFilterInOut* outputs = avfilter_inout_alloc();
        AVFilterInOut* inputs = avfilter_inout_alloc();
        SCOPE_EXIT({
            avfilter_inout_free(&outputs);
            avfilter_inout_free(&inputs);
        });
        if (!outputs || !inputs) {
            Reset();
            return false;
        }

        outputs->name = av_strdup("in");
        outputs->filter_ctx = buffer_src;
        outputs->pad_idx = 0;
        outputs->next = nullptr;

        inputs->name = av_strdup("out");
        inputs->filter_ctx = buffer_sink;
        inputs->pad_idx = 0;
        inputs->next = nullptr;

        if (avfilter_graph_parse_ptr(filter_graph, "format=pix_fmts=yuv420p", &inputs, &outputs,
                                     nullptr) < 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: failed to parse filter graph");
            Reset();
            return false;
        }
        if (avfilter_graph_config(filter_graph, nullptr) < 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: failed to configure filter graph");
            Reset();
            return false;
        }

        src_frame = av_frame_alloc();
        filt_frame = av_frame_alloc();
        pkt = av_packet_alloc();
        if (!src_frame || !filt_frame || !pkt) {
            Reset();
            return false;
        }

        src_frame->width = static_cast<int>(new_width);
        src_frame->height = static_cast<int>(new_height);
        src_frame->format = src_pix_fmt;
        if (av_frame_get_buffer(src_frame, 32) < 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: failed to allocate source AVFrame buffer");
            Reset();
            return false;
        }

        width = new_width;
        height = new_height;
        format = new_format;
        next_pts = 0;
        return true;
    }

    template <typename PacketCallback>
    bool Encode(const u8* rgba_or_bgra, bool force_idr, PacketCallback&& on_packet) {
        if (!IsInitialized()) {
            return false;
        }
        if (av_frame_make_writable(src_frame) < 0) {
            return false;
        }

        const std::size_t row_bytes = static_cast<std::size_t>(width) * 4;
        if (rgba_or_bgra) {
            if (static_cast<std::size_t>(src_frame->linesize[0]) == row_bytes) {
                std::memcpy(src_frame->data[0], rgba_or_bgra, row_bytes * height);
            } else {
                for (u32 y = 0; y < height; ++y) {
                    std::memcpy(src_frame->data[0] + static_cast<std::size_t>(y) *
                                                         static_cast<std::size_t>(src_frame->linesize[0]),
                                rgba_or_bgra + static_cast<std::size_t>(y) * row_bytes, row_bytes);
                }
            }
        } else {
            // Black frame (0x00, 0x00, 0x00, 0xFF)
            for (u32 y = 0; y < height; ++y) {
                u8* row = src_frame->data[0] +
                          static_cast<std::size_t>(y) *
                              static_cast<std::size_t>(src_frame->linesize[0]);
                std::memset(row, 0, row_bytes);
                for (u32 x = 0; x < width; ++x) {
                    row[x * 4 + 3] = 0xFF;
                }
            }
        }

        src_frame->pts = next_pts++;
        if (av_buffersrc_add_frame_flags(buffer_src, src_frame, AV_BUFFERSRC_FLAG_KEEP_REF) < 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: av_buffersrc_add_frame_flags failed");
            return false;
        }

        int ret = av_buffersink_get_frame(buffer_sink, filt_frame);
        if (ret < 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: av_buffersink_get_frame failed");
            return false;
        }
        SCOPE_EXIT({
            filt_frame->pict_type = AV_PICTURE_TYPE_NONE;
            av_frame_unref(filt_frame);
        });

        filt_frame->pict_type = force_idr ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        ret = avcodec_send_frame(codec_ctx, filt_frame);
        filt_frame->pict_type = AV_PICTURE_TYPE_NONE;
        if (ret < 0) {
            LOG_ERROR(Frontend, "NetworkStreamer: avcodec_send_frame failed");
            return false;
        }

        while (true) {
            ret = avcodec_receive_packet(codec_ctx, pkt);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                break;
            }
            if (ret < 0) {
                LOG_ERROR(Frontend, "NetworkStreamer: avcodec_receive_packet failed");
                return false;
            }
            const bool keep_going = on_packet(pkt);
            av_packet_unref(pkt);
            if (!keep_going) {
                return false;
            }
        }
        return true;
    }

private:
    AVCodecContext* codec_ctx = nullptr;
    AVFilterGraph* filter_graph = nullptr;
    AVFilterContext* buffer_src = nullptr;
    AVFilterContext* buffer_sink = nullptr;
    AVFrame* src_frame = nullptr;
    AVFrame* filt_frame = nullptr;
    AVPacket* pkt = nullptr;
    std::vector<u8> codec_config;
    u32 width = 0;
    u32 height = 0;
    Frontend::CapturePixelFormat format = Frontend::CapturePixelFormat::BGRA8;
    s64 next_pts = 0;
};

} // namespace

NetworkStreamer::NetworkStreamer(Frontend::EmuWindow& render_window_)
    : render_window{render_window_} {}

NetworkStreamer::~NetworkStreamer() {
    Stop();
}

void NetworkStreamer::SetClientStatusCallback(ClientStatusCallback callback) {
    std::scoped_lock lock{client_mutex};
    status_callback = std::move(callback);
}

void NetworkStreamer::SetControlCallback(ControlCallback callback) {
    std::scoped_lock lock{client_mutex};
    control_callback = std::move(callback);
}

void NetworkStreamer::PublishState(std::string json) {
    if (json.empty()) {
        return;
    }
    {
        std::scoped_lock lock{frame_mutex};
        published_state = std::move(json);
        ++state_generation;
    }
    frame_cv.notify_one();
}

void NetworkStreamer::PublishLibrary(std::shared_ptr<const std::vector<std::string>> chunks) {
    {
        std::scoped_lock lock{frame_mutex};
        published_library = std::move(chunks);
        ++library_generation;
    }
    frame_cv.notify_one();
}

void NetworkStreamer::SendResult(u64 client_id, std::string json) {
    if (json.empty()) {
        return;
    }
    {
        std::scoped_lock lock{frame_mutex};
        if (!has_active_client.load(std::memory_order_acquire)) {
            result_queue.clear();
            return;
        }
        if (result_queue.size() >= kMaxResultQueueSize) {
            result_queue.pop_front();
        }
        result_queue.push_back(QueuedResult{.client_id = client_id, .json = std::move(json)});
    }
    frame_cv.notify_one();
}

bool NetworkStreamer::Start(u16 port) {
    if (running.load(std::memory_order_acquire)) {
        return true;
    }

    int evfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (evfd < 0) {
        LOG_ERROR(Frontend, "NetworkStreamer: eventfd() failed: {}", std::strerror(errno));
        return false;
    }

    int sock = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sock < 0) {
        LOG_ERROR(Frontend, "NetworkStreamer: socket() failed: {}", std::strerror(errno));
        ::close(evfd);
        return false;
    }

    const int reuse = 1;
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        LOG_ERROR(Frontend, "NetworkStreamer: bind(port={}) failed: {}", port,
                  std::strerror(errno));
        ::close(sock);
        ::close(evfd);
        return false;
    }

    if (::listen(sock, 4) < 0) {
        LOG_ERROR(Frontend, "NetworkStreamer: listen() failed: {}", std::strerror(errno));
        ::close(sock);
        ::close(evfd);
        return false;
    }

    sockaddr_in bound_addr{};
    socklen_t bound_len = sizeof(bound_addr);
    u16 actual_port = port;
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound_addr), &bound_len) == 0) {
        actual_port = ntohs(bound_addr.sin_port);
    }

    server_fd = sock;
    stop_eventfd = evfd;
    bound_port.store(actual_port, std::memory_order_release);
    stopping.store(false, std::memory_order_release);

    {
        std::scoped_lock lock{frame_mutex};
        pending_frame.pixels.clear();
        pending_frame.width = 0;
        pending_frame.height = 0;
        has_pending_frame = false;
        clear_requested = false;
        client_changed = false;
        result_queue.clear();
    }
    {
        std::scoped_lock lock{client_mutex};
        active_client.reset();
        active_client_id = 0;
        has_active_client.store(false, std::memory_order_release);
    }

    running.store(true, std::memory_order_release);
    encode_thread = std::thread(&NetworkStreamer::EncodeLoop, this);
    accept_thread = std::thread(&NetworkStreamer::AcceptLoop, this);

    LOG_INFO(Frontend, "NetworkStreamer: listening on TCP port {}", actual_port);
    return true;
}

void NetworkStreamer::Stop() {
    if (!running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    // 1. Signal stopping and shut down any active client under client_mutex.
    {
        std::scoped_lock lock{client_mutex};
        stopping.store(true, std::memory_order_release);
        if (active_client) {
            active_client->Shutdown();
        }
    }

    // 2. Wake accept_thread via eventfd and join it first (accept_thread joins touch_thread).
    if (stop_eventfd >= 0) {
        const u64 one = 1;
        [[maybe_unused]] const ssize_t ignored = ::write(stop_eventfd, &one, sizeof(one));
    }
    if (accept_thread.joinable()) {
        accept_thread.join();
    }

    // 3. Wake encode_thread under frame_mutex and join it.
    {
        std::scoped_lock lock{frame_mutex};
        frame_cv.notify_all();
    }
    if (encode_thread.joinable()) {
        encode_thread.join();
    }

    // 4. Close server_fd and stop_eventfd and release any stuck remote touch.
    if (server_fd >= 0) {
        ::close(server_fd);
        server_fd = -1;
    }
    if (stop_eventfd >= 0) {
        ::close(stop_eventfd);
        stop_eventfd = -1;
    }
    bound_port.store(0, std::memory_order_release);
    render_window.TouchReleasedNormalized();
    LOG_INFO(Frontend, "NetworkStreamer: stopped");
}

void NetworkStreamer::ClearCachedFrame() {
    {
        std::scoped_lock lock{frame_mutex};
        pending_frame.pixels.clear();
        pending_frame.width = 0;
        pending_frame.height = 0;
        has_pending_frame = false;
        clear_requested = true;
    }
    frame_cv.notify_one();
}

void NetworkStreamer::OnBottomScreenFrame(const u8* data, u32 width, u32 height, u32 stride,
                                          Frontend::CapturePixelFormat format) {
    if (!IsCaptureActive() || !data || width == 0 || height == 0) {
        return;
    }

    const std::size_t row_bytes = static_cast<std::size_t>(width) * 4;
    const std::size_t total_bytes = row_bytes * height;
    if (stride < row_bytes) {
        return;
    }

    {
        std::scoped_lock lock{frame_mutex};
        pending_frame.pixels.resize(total_bytes);
        if (stride == row_bytes) {
            std::memcpy(pending_frame.pixels.data(), data, total_bytes);
        } else {
            for (u32 y = 0; y < height; ++y) {
                std::memcpy(pending_frame.pixels.data() + static_cast<std::size_t>(y) * row_bytes,
                            data + static_cast<std::size_t>(y) * stride, row_bytes);
            }
        }
        pending_frame.width = width;
        pending_frame.height = height;
        pending_frame.format = format;
        has_pending_frame = true;
    }
    frame_cv.notify_one();
}

void NetworkStreamer::AcceptLoop() {
    std::array<pollfd, 2> pfds{{
        {.fd = server_fd, .events = POLLIN, .revents = 0},
        {.fd = stop_eventfd, .events = POLLIN, .revents = 0},
    }};

    while (!stopping.load(std::memory_order_acquire)) {
        pfds[0].revents = 0;
        pfds[1].revents = 0;
        const int ret = ::poll(pfds.data(), pfds.size(), -1);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            LOG_ERROR(Frontend, "NetworkStreamer: poll() failed: {}", std::strerror(errno));
            break;
        }
        if (pfds[1].revents & POLLIN) {
            break;
        }
        if (!(pfds[0].revents & POLLIN)) {
            continue;
        }

        sockaddr_in client_addr{};
        socklen_t addr_len = sizeof(client_addr);
        const int client_fd = ::accept4(server_fd, reinterpret_cast<sockaddr*>(&client_addr),
                                        &addr_len, SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            if (!stopping.load(std::memory_order_acquire)) {
                LOG_ERROR(Frontend, "NetworkStreamer: accept4() failed: {}", std::strerror(errno));
            }
            continue;
        }

        const int nodelay = 1;
        ::setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        const int sndbuf = kSendBufferSize;
        ::setsockopt(client_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        timeval snd_timeout{};
        snd_timeout.tv_sec = kSendTimeoutSec;
        snd_timeout.tv_usec = 0;
        ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &snd_timeout, sizeof(snd_timeout));

        auto new_client = std::make_shared<ClientSocket>(client_fd);

        // Step 1: Under client_mutex, check stopping and shut down/detach any prior client.
        {
            std::scoped_lock lock{client_mutex};
            if (stopping.load(std::memory_order_acquire)) {
                break;
            }
            if (active_client) {
                active_client->Shutdown();
                active_client.reset();
                has_active_client.store(false, std::memory_order_release);
            }
        }

        // Step 2: Join previous touch_thread WITHOUT holding client_mutex.
        if (touch_thread.joinable()) {
            touch_thread.join();
        }

        // Step 3: Re-acquire client_mutex, publish new client, and spawn new touch_thread.
        ClientStatusCallback cb;
        {
            std::scoped_lock lock{client_mutex};
            if (stopping.load(std::memory_order_acquire)) {
                break;
            }
            active_client = new_client;
            has_active_client.store(true, std::memory_order_release);
            const u64 client_id = ++active_client_id;
            cb = status_callback;
            touch_thread = std::thread(&NetworkStreamer::TouchLoop, this, new_client, client_id);
        }
        if (cb) {
            cb(true);
        }

        // Step 4: Notify encode_thread under frame_mutex (never nested with client_mutex).
        {
            std::scoped_lock lock{frame_mutex};
            client_changed = true;
        }
        frame_cv.notify_one();

        LOG_INFO(Frontend, "NetworkStreamer: viewer connected");
    }

    // Teardown before accept_thread exits: shut down/detach remaining client, then join touch_thread.
    {
        std::scoped_lock lock{client_mutex};
        if (active_client) {
            active_client->Shutdown();
            active_client.reset();
            has_active_client.store(false, std::memory_order_release);
        }
    }
    if (touch_thread.joinable()) {
        touch_thread.join();
    }
}

bool NetworkStreamer::RecvExact(const std::shared_ptr<ClientSocket>& client, u8* dst,
                                std::size_t len) {
    std::size_t received = 0;
    while (received < len) {
        const ssize_t n = ::recv(client->Fd(), dst + received, len - received, 0);
        if (n > 0) {
            received += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            if (stopping.load(std::memory_order_acquire) || client->IsShutdown()) {
                return false;
            }
            continue;
        } else {
            return false;
        }
    }
    return true;
}

void NetworkStreamer::TouchLoop(std::shared_ptr<ClientSocket> client, u64 client_id) {
    while (!stopping.load(std::memory_order_acquire)) {
        u8 action = 0;
        if (!RecvExact(client, &action, 1)) {
            break;
        }

        if (action <= kActionMaxTouchPacket) {
            u8 coords[8];
            if (!RecvExact(client, coords, sizeof(coords))) {
                break;
            }

            u32 raw_x_be = 0;
            u32 raw_y_be = 0;
            std::memcpy(&raw_x_be, coords, sizeof(u32));
            std::memcpy(&raw_y_be, coords + 4, sizeof(u32));
            const u32 raw_x = ntohl(raw_x_be);
            const u32 raw_y = ntohl(raw_y_be);
            float norm_x = 0.0f;
            float norm_y = 0.0f;
            std::memcpy(&norm_x, &raw_x, sizeof(float));
            std::memcpy(&norm_y, &raw_y, sizeof(float));

            switch (action) {
            case 0:
                render_window.TouchPressedNormalized(norm_x, norm_y);
                break;
            case 1:
                render_window.TouchMovedNormalized(norm_x, norm_y);
                break;
            case 2:
                render_window.TouchReleasedNormalized();
                break;
            default:
                break;
            }
        } else if (action == kActionControl) {
            u8 size_buf[4];
            if (!RecvExact(client, size_buf, sizeof(size_buf))) {
                break;
            }
            u32 size_be = 0;
            std::memcpy(&size_be, size_buf, sizeof(u32));
            const u32 size = ntohl(size_be);
            if (size == 0 || size > kMaxControlMessageBytes) {
                LOG_WARNING(Frontend,
                            "NetworkStreamer: invalid control packet size {}, disconnecting", size);
                break;
            }
            std::string json(size, '\0');
            if (!RecvExact(client, reinterpret_cast<u8*>(json.data()), size)) {
                break;
            }

            ControlCallback cb;
            {
                std::scoped_lock lock{client_mutex};
                if (active_client && active_client_id == client_id) {
                    cb = control_callback;
                }
            }
            if (cb) {
                cb(client_id, std::move(json));
            }
        } else {
            LOG_WARNING(Frontend, "NetworkStreamer: unknown packet action {}, disconnecting",
                        action);
            break;
        }
    }

    render_window.TouchReleasedNormalized();
    client->Shutdown();

    ClientStatusCallback cb;
    bool notify_disconnected = false;
    {
        std::scoped_lock lock{client_mutex};
        if (active_client && active_client_id == client_id) {
            active_client.reset();
            has_active_client.store(false, std::memory_order_release);
            cb = status_callback;
            notify_disconnected = true;
        }
    }
    if (notify_disconnected) {
        {
            std::scoped_lock lock{frame_mutex};
            client_changed = true;
        }
        frame_cv.notify_one();
        LOG_INFO(Frontend, "NetworkStreamer: viewer disconnected");
        if (cb) {
            cb(false);
        }
    }
}

void NetworkStreamer::EncodeLoop() {
    RawFrame last_frame;
    H264Encoder encoder;
    u64 last_served_client_id = 0;
    bool config_sent_for_client = false;
    bool need_idr = false;
    u64 sent_state_gen = 0;
    u64 sending_library_gen = 0;
    std::size_t next_library_chunk = 0;
    last_send_time = std::chrono::steady_clock::now();

    const auto is_control_pending = [&]() {
        if (last_served_client_id == 0) {
            return false;
        }
        if (state_generation != 0 && state_generation != sent_state_gen) {
            return true;
        }
        if (!result_queue.empty()) {
            return true;
        }
        if (library_generation != sending_library_gen) {
            return true;
        }
        return published_library != nullptr && next_library_chunk < published_library->size();
    };

    while (!stopping.load(std::memory_order_acquire)) {
        bool got_frame = false;
        bool do_clear = false;
        bool got_client_change = false;
        bool heartbeat_due = false;
        {
            std::unique_lock lock{frame_mutex};
            const auto predicate = [&] {
                return stopping.load(std::memory_order_acquire) || has_pending_frame ||
                       clear_requested || client_changed || is_control_pending();
            };
            if (last_served_client_id != 0) {
                const auto deadline = last_send_time + kHeartbeatInterval;
                if (!frame_cv.wait_until(lock, deadline, predicate) ||
                    std::chrono::steady_clock::now() >= deadline) {
                    heartbeat_due = true;
                }
            } else {
                frame_cv.wait(lock, predicate);
            }
            if (stopping.load(std::memory_order_acquire)) {
                break;
            }
            if (clear_requested) {
                clear_requested = false;
                do_clear = true;
            }
            if (has_pending_frame) {
                std::swap(last_frame.pixels, pending_frame.pixels);
                last_frame.width = pending_frame.width;
                last_frame.height = pending_frame.height;
                last_frame.format = pending_frame.format;
                has_pending_frame = false;
                got_frame = true;
            }
            if (client_changed) {
                client_changed = false;
                got_client_change = true;
            }
        }

        std::shared_ptr<ClientSocket> client;
        u64 client_id = 0;
        {
            std::scoped_lock lock{client_mutex};
            client = active_client;
            client_id = active_client_id;
        }

        if (!client) {
            last_served_client_id = 0;
            sent_state_gen = 0;
            sending_library_gen = 0;
            next_library_chunk = 0;
            config_sent_for_client = false;
            {
                std::scoped_lock lock{frame_mutex};
                result_queue.clear();
            }
            if (do_clear && !got_frame) {
                last_frame.pixels.clear();
                last_frame.pixels.shrink_to_fit();
                last_frame.width = 0;
                last_frame.height = 0;
            }
            // Release encoder resources while idle with no connected device.
            if (encoder.IsInitialized()) {
                encoder.Reset();
            }
            continue;
        }

        if (client_id != last_served_client_id) {
            last_served_client_id = client_id;
            config_sent_for_client = false;
            need_idr = true;
            sent_state_gen = 0;
            sending_library_gen = 0;
            next_library_chunk = 0;
            last_send_time = std::chrono::steady_clock::now();
            heartbeat_due = false;
        }

        std::optional<std::string> state_to_send;
        std::vector<std::string> results_to_send;
        std::optional<std::string> library_chunk_to_send;
        {
            std::scoped_lock lock{frame_mutex};
            if (state_generation != 0 && (state_generation != sent_state_gen || heartbeat_due)) {
                sent_state_gen = state_generation;
                if (!published_state.empty()) {
                    state_to_send = published_state;
                } else if (heartbeat_due) {
                    last_send_time = std::chrono::steady_clock::now();
                }
            } else if (heartbeat_due) {
                last_send_time = std::chrono::steady_clock::now();
            }

            while (!result_queue.empty()) {
                QueuedResult item = std::move(result_queue.front());
                result_queue.pop_front();
                if (item.client_id == client_id && !item.json.empty()) {
                    results_to_send.push_back(std::move(item.json));
                }
            }

            if (library_generation != sending_library_gen) {
                sending_library_gen = library_generation;
                next_library_chunk = 0;
            }
            if (published_library && next_library_chunk < published_library->size()) {
                const std::string& chunk = (*published_library)[next_library_chunk];
                ++next_library_chunk;
                if (!chunk.empty()) {
                    library_chunk_to_send = chunk;
                }
            }
        }

        if (state_to_send) {
            if (!SendFramedPacket(client, client_id,
                                  reinterpret_cast<const u8*>(state_to_send->data()),
                                  static_cast<u32>(state_to_send->size()), kBufferFlagControl)) {
                continue;
            }
        }
        bool result_send_ok = true;
        for (const std::string& res : results_to_send) {
            if (!SendFramedPacket(client, client_id, reinterpret_cast<const u8*>(res.data()),
                                  static_cast<u32>(res.size()), kBufferFlagControl)) {
                result_send_ok = false;
                break;
            }
        }
        if (!result_send_ok) {
            continue;
        }
        if (library_chunk_to_send) {
            if (!SendFramedPacket(client, client_id,
                                  reinterpret_cast<const u8*>(library_chunk_to_send->data()),
                                  static_cast<u32>(library_chunk_to_send->size()),
                                  kBufferFlagControl)) {
                continue;
            }
        }

        if (do_clear && !got_frame) {
            last_frame.pixels.clear();
            last_frame.pixels.shrink_to_fit();
            last_frame.width = 0;
            last_frame.height = 0;
            if (encoder.IsInitialized()) {
                if (!config_sent_for_client) {
                    const auto& cfg = encoder.CodecConfig();
                    if (!cfg.empty()) {
                        if (!SendFramedPacket(client, client_id, cfg.data(),
                                              static_cast<u32>(cfg.size()),
                                              kBufferFlagCodecConfig)) {
                            continue;
                        }
                        config_sent_for_client = true;
                        need_idr = true;
                    }
                }
                if (config_sent_for_client) {
                    encoder.Encode(nullptr, need_idr, [&](const AVPacket* pkt) {
                        const u32 flags =
                            (pkt->flags & AV_PKT_FLAG_KEY) ? kBufferFlagKeyFrame : 0u;
                        if (flags & kBufferFlagKeyFrame) {
                            need_idr = false;
                        }
                        if (pkt->size <= 0) {
                            return true;
                        }
                        return SendFramedPacket(client, client_id, pkt->data,
                                                static_cast<u32>(pkt->size), flags);
                    });
                }
            }
            continue;
        }

        const bool has_cached_frame =
            !last_frame.pixels.empty() && last_frame.width > 0 && last_frame.height > 0;
        if (!has_cached_frame) {
            // Never send empty CODEC_CONFIG before the first game frame initializes the encoder.
            continue;
        }

        if (!got_frame && !got_client_change && config_sent_for_client && !need_idr) {
            continue;
        }

        if (!encoder.IsInitialized() || encoder.Width() != last_frame.width ||
            encoder.Height() != last_frame.height || encoder.Format() != last_frame.format) {
            if (!encoder.Init(last_frame.width, last_frame.height, last_frame.format)) {
                continue;
            }
            config_sent_for_client = false;
            need_idr = true;
        }

        if (!config_sent_for_client) {
            const auto& cfg = encoder.CodecConfig();
            if (cfg.empty()) {
                continue;
            }
            if (!SendFramedPacket(client, client_id, cfg.data(), static_cast<u32>(cfg.size()),
                                  kBufferFlagCodecConfig)) {
                continue;
            }
            config_sent_for_client = true;
            need_idr = true;
        }

        encoder.Encode(last_frame.pixels.data(), need_idr, [&](const AVPacket* pkt) {
            const u32 flags = (pkt->flags & AV_PKT_FLAG_KEY) ? kBufferFlagKeyFrame : 0u;
            if (flags & kBufferFlagKeyFrame) {
                need_idr = false;
            }
            if (pkt->size <= 0) {
                return true;
            }
            return SendFramedPacket(client, client_id, pkt->data, static_cast<u32>(pkt->size),
                                    flags);
        });
    }
}

bool NetworkStreamer::SendFramedPacket(const std::shared_ptr<ClientSocket>& client, u64 client_id,
                                       const u8* data, u32 size, u32 flags) {
    if (!data || size == 0) {
        return true;
    }

    u8 header[8];
    const u32 size_be = htonl(size);
    const u32 flags_be = htonl(flags);
    std::memcpy(header, &size_be, sizeof(u32));
    std::memcpy(header + 4, &flags_be, sizeof(u32));

    std::array<iovec, 2> iov{{
        {.iov_base = header, .iov_len = sizeof(header)},
        {.iov_base = const_cast<u8*>(data), .iov_len = size},
    }};

    std::size_t iov_idx = 0;
    while (iov_idx < iov.size()) {
        msghdr msg{};
        msg.msg_iov = &iov[iov_idx];
        msg.msg_iovlen = iov.size() - iov_idx;
        const ssize_t sent = ::sendmsg(client->Fd(), &msg, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) {
                if (stopping.load(std::memory_order_acquire) || client->IsShutdown()) {
                    HandleSendError(client, client_id);
                    return false;
                }
                continue;
            }
            HandleSendError(client, client_id);
            return false;
        }
        if (sent == 0) {
            HandleSendError(client, client_id);
            return false;
        }

        std::size_t remaining = static_cast<std::size_t>(sent);
        while (iov_idx < iov.size() && remaining > 0) {
            if (remaining >= iov[iov_idx].iov_len) {
                remaining -= iov[iov_idx].iov_len;
                iov_idx++;
            } else {
                iov[iov_idx].iov_base = static_cast<u8*>(iov[iov_idx].iov_base) + remaining;
                iov[iov_idx].iov_len -= remaining;
                remaining = 0;
            }
        }
    }
    last_send_time = std::chrono::steady_clock::now();
    return true;
}

void NetworkStreamer::HandleSendError(const std::shared_ptr<ClientSocket>& client, u64 client_id) {
    client->Shutdown();
    ClientStatusCallback cb;
    bool notify_disconnected = false;
    {
        std::scoped_lock lock{client_mutex};
        if (active_client && active_client_id == client_id) {
            active_client.reset();
            has_active_client.store(false, std::memory_order_release);
            cb = status_callback;
            notify_disconnected = true;
        }
    }
    if (notify_disconnected) {
        {
            std::scoped_lock lock{frame_mutex};
            client_changed = true;
        }
        frame_cv.notify_one();
        LOG_WARNING(Frontend, "NetworkStreamer: send failed, disconnecting viewer");
        if (cb) {
            cb(false);
        }
    }
}

} // namespace NetworkStreaming
