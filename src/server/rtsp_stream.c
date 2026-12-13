/**
 * @file rtsp_stream.c
 * @brief 注册媒体流，管理观看连接的接管、分发和回收。
 *
 * 需要同时持锁时，顺序为事件派发锁、注册表锁、媒体流锁。注册表保护流的查找和发布，
 * 流锁保护观看连接及其发送状态。用户 PLAY 回调在解锁后执行，回调计数保护流对象寿命。
 */
#include "rtsp_stream.h"
#include "platform/rtsp_result.h"
#include "protocol/rtsp_status.h"
#include "logger.h"
#include "net/socket_outbox.h"

#define RTSP_NO_CLIENT_SLOT (-1) /* 流的观看者槽位已用完。 */

static RtspStream *streams[RTSP_REGISTERED_STREAMS];
static mthread_mutex_t stream_registry_lock;
static mthread_t event_thread;
static int io_ready;

/** @brief 按完整路径查找注册流，调用方持有注册表锁。 */
static RtspStream *findStreamLocked(const char *path) {
    for (size_t i = 0; i < RTSP_REGISTERED_STREAMS; ++i) {
        if (streams[i] != NULL && strcmp(streams[i]->stream_path, path) == 0) return streams[i];
    }
    return NULL;
}

/** @brief 查找可用客户端槽位，调用方持有流锁。 */
static int findClientSlot(const RtspStream *stream) {
    for (int i = 0; i < RTSP_CLIENTS_PER_STREAM; ++i) {
        if (stream->clients[i] == NULL) return i;
    }
    return RTSP_NO_CLIENT_SLOT;
}

/** @brief 注册一个套接字的事件。只有成功注册的事件才交给统一回收路径。 */
static int addClientEvent(struct rtsp_client *client, size_t slot, socket_t fd, int type, int events) {
    event_data_ptr_t *event = calloc(1, sizeof(*event));
    if (event == NULL) {
        LOG_ERROR("Failed to allocate RTSP client event fd=%llu event_type=%d", (unsigned long long)fd, type);
        return RTSP_RESULT_ERROR;
    }
    event->fd = fd;
    event->fd_type = type;
    event->user_data = client;
    if (addEvent(events, event) < 0) {
        free(event);
        return RTSP_RESULT_ERROR;
    }
    client->event_data[slot] = event;
    return RTSP_RESULT_OK;
}

/** @brief 给控制连接和各轨道的 RTCP 接收套接字注册事件。 */
static int addClientEvents(struct rtsp_client *client) {
    int control_events = EVENT_IN | EVENT_ERR | EVENT_RDHUP | EVENT_HUP;
    socket_t control = client->transport.control;
    if (addClientEvent(client, 0, control, FD_TYPE_TCP, control_events) < 0) return RTSP_RESULT_ERROR;
    socketOutboxSetOwner(control, client->event_data[0], setEventWritable);

    for (size_t i = 0; i < RTSP_TRACK_COUNT; ++i) {
        socket_t fd = client->transport.tracks[i].rtcp_socket;
        if (fd != INVALID_SOCKET && addClientEvent(client, i + 1, fd, FD_TYPE_UDP_RTCP, EVENT_IN) < 0) {
            return RTSP_RESULT_ERROR;
        }
    }
    return RTSP_RESULT_OK;
}

/** @brief 注销事件，已被事件循环取出的对象由事件层在本轮结束后释放。 */
static void removeClientEvents(struct rtsp_client *client) {
    for (size_t i = 0; i < sizeof(client->event_data) / sizeof(client->event_data[0]); ++i) {
        event_data_ptr_t *event = client->event_data[i];
        if (event == NULL) continue;
        delEvent(event);
        retireEventData(event);
        client->event_data[i] = NULL;
    }
}

/** @brief 移除一个已登记客户端。调用方须持有流锁，并排除其他事件回调。 */
static void removeClientLocked(struct rtsp_client *client) {
    RtspStream *stream = client->stream;
    /* 先退役事件，再回收传输和观看对象。事件批次之后只会访问仍有效的事件。 */
    removeClientEvents(client);
    rtspTransportClose(&client->transport);
    stream->clients[client->slot] = NULL;
    --stream->count;
    free(client);
}

/** @brief IO 线程报告错误或收到断开事件时，回收对应观看连接。 */
static int closeClientEvent(event_data_ptr_t *event) {
    struct rtsp_client *client = event == NULL ? NULL : event->user_data;
    if (client == NULL || client->stream == NULL) {
        LOG_ERROR("Failed to close RTSP client event: client or stream is missing");
        return RTSP_RESULT_ERROR;
    }
    RtspStream *stream = client->stream;
    mthread_mutex_lock(&stream->mut);
    removeClientLocked(client);
    mthread_mutex_unlock(&stream->mut);
    return RTSP_RESULT_OK;
}

/** @brief 逐个回收流的观看连接；调用方持有流锁。 */
static void clearStreamClientsLocked(RtspStream *stream) {
    for (size_t i = 0; i < RTSP_CLIENTS_PER_STREAM; ++i) {
        struct rtsp_client *client = stream->clients[i];
        if (client != NULL) removeClientLocked(client);
    }
}

/** @brief 初始化套接字、发送队列和流注册表；失败时逆序回滚。 */
int rtspStreamsInit(void) {
    int result = socketInit();
    if (result != 0) {
        LOG_ERROR("Failed to initialize RTSP network resources error=%d", result);
        return RTSP_RESULT_ERROR;
    }
    if (socketOutboxInit() != 0) {
        socketDestroy();
        return RTSP_RESULT_ERROR;
    }
    result = mthread_mutex_init(&stream_registry_lock, NULL);
    if (result != 0) {
        LOG_ERROR("Failed to initialize RTSP stream registry lock error=%d", result);
        socketOutboxDestroy();
        socketDestroy();
        return RTSP_RESULT_ERROR;
    }
    memset(streams, 0, sizeof(streams));
    return RTSP_RESULT_OK;
}

/** @brief 启动客户端 IO 线程。 */
int rtspStreamsStartIo(void) {
    if (io_ready) return RTSP_RESULT_OK;
    if (createEvent() < 0) return RTSP_RESULT_ERROR;
    setEventCallback(rtspClientRead, rtspClientWrite, closeClientEvent);
    int result = mthread_create(&event_thread, NULL, startEventLoop, NULL);
    if (result != 0) {
        LOG_ERROR("Failed to create RTSP client event thread error=%d", result);
        closeEvent();
        return RTSP_RESULT_ERROR;
    }
    io_ready = 1;
    return RTSP_RESULT_OK;
}

/** @brief 等待 IO 线程退出并清理所有客户端，保留注册流以便重启。 */
void rtspStreamsStopIo(void) {
    if (!io_ready) return;
    stopEventLoop();
    mthread_join(event_thread, NULL);
    /* 事件线程已退出，依次清空各流的观看对象，然后销毁事件后端。 */
    mthread_mutex_lock(&stream_registry_lock);
    for (size_t i = 0; i < RTSP_REGISTERED_STREAMS; ++i) {
        RtspStream *stream = streams[i];
        if (stream == NULL) continue;
        mthread_mutex_lock(&stream->mut);
        clearStreamClientsLocked(stream);
        mthread_mutex_unlock(&stream->mut);
    }
    mthread_mutex_unlock(&stream_registry_lock);
    closeEvent();
    io_ready = 0;
}

/** @brief 释放所有注册流和公共传输资源，调用前须停止握手线程。 */
void rtspStreamsDestroy(void) {
    rtspStreamsStopIo();
    for (size_t i = 0; i < RTSP_REGISTERED_STREAMS; ++i) {
        if (streams[i] != NULL) deleteStream(streams[i]);
    }
    mthread_mutex_destroy(&stream_registry_lock);
    socketOutboxDestroy();
    socketDestroy();
}

/**
 * @brief 创建尚未对客户端可见的媒体流对象。
 * @param config 已校验的注册配置，媒体流持有路径副本。
 * @return 新流对象，分配或同步资源初始化失败时返回 NULL。
 */
static RtspStream *createStream(const RtspStreamConfig *config) {
    RtspStream *stream = calloc(1, sizeof(*stream));
    if (stream == NULL) {
        LOG_ERROR("Failed to register RTSP stream: stream allocation failed");
        return NULL;
    }
    /* 校验已确保路径及结尾 NUL 能放入流对象，注册返回后调用方可以复用原始缓冲。 */
    strcpy(stream->stream_path, config->stream_path);
    int result = mthread_mutex_init(&stream->mut, NULL);
    if (result != 0) {
        LOG_ERROR("Failed to initialize RTSP stream lock error=%d", result);
        free(stream);
        return NULL;
    }
    result = mthread_cond_init(&stream->play_callbacks_idle);
    if (result != 0) {
        LOG_ERROR("Failed to initialize RTSP PLAY callback condition variable error=%d", result);
        mthread_mutex_destroy(&stream->mut);
        free(stream);
        return NULL;
    }
    stream->video_codec = config->video_codec;
    stream->audio = config->audio;
    stream->play_callback = config->on_play;
    stream->play_userdata = config->userdata;
    return stream;
}

/**
 * @brief 校验注册路径、轨道编码和音频时钟参数。
 * @return 有效时返回 NULL，无效时返回可记录到日志的原因。
 */
static const char *streamConfigError(const RtspStreamConfig *config) {
    if (config == NULL || config->struct_size < sizeof(*config)) return "config is null or struct size is too small";
    const char *path = config->stream_path;
    if (path == NULL || path[0] == '\0' || path[0] == '/' || strlen(path) >= RTSP_STREAM_PATH_SIZE ||
        strpbrk(path, " \t\r\n?#") != NULL) return "invalid stream path";
    if (config->video_codec != VIDEO_H264 && config->video_codec != VIDEO_H265 &&
        config->video_codec != VIDEO_NONE) return "invalid video codec";
    if (config->audio.codec == AUDIO_NONE) {
        return config->video_codec == VIDEO_NONE ? "at least one media track is required" : NULL;
    }
    if (config->audio.codec != AUDIO_AAC && config->audio.codec != AUDIO_PCMA) return "invalid audio codec";
    if (config->audio.sample_rate <= 0 || config->audio.channels <= 0) return "invalid audio sample rate or channel count";
    return NULL;
}

/**
 * @brief 将已配置完成的流发布到注册表。
 * @param config 注册路径、轨道和回调配置。
 * @return 注册完成的流，配置无效、路径重复或没有可用槽位时返回 NULL。
 */
RtspStream *registerStream(const RtspStreamConfig *config) {
    const char *error = streamConfigError(config);
    if (error != NULL) {
        LOG_ERROR("Failed to register RTSP stream: %s", error);
        return NULL;
    }
    RtspStream *stream = createStream(config);
    if (stream == NULL) return NULL;

    /* 查重与发布使用同一把锁。客户端查到新流时可立即读取完整的轨道配置。 */
    const char *path = stream->stream_path;
    mthread_mutex_lock(&stream_registry_lock);
    int duplicate = findStreamLocked(path) != NULL;
    if (!duplicate) {
        for (size_t i = 0; i < RTSP_REGISTERED_STREAMS; ++i) {
            if (streams[i] != NULL) continue;
            stream->pos = (int)i;
            streams[i] = stream;
            mthread_mutex_unlock(&stream_registry_lock);
            return stream;
        }
    }
    mthread_mutex_unlock(&stream_registry_lock);
    LOG_ERROR("Failed to register RTSP stream: %s", duplicate ? "stream path is already registered" : "stream registry is full");
    mthread_cond_destroy(&stream->play_callbacks_idle);
    mthread_mutex_destroy(&stream->mut);
    free(stream);
    return NULL;
}

/** @brief 停止接纳新客户端，等待在途 PLAY 回调，随后删除流。 */
void deleteStream(RtspStream *stream) {
    if (stream == NULL) return;

    /* 等待回调时只使用流锁和条件变量，回调仍可查询流状态。 */
    mthread_mutex_lock(&stream->mut);
    /* 在等待在途回调前先阻止后续接管，避免回调计数在注销期间再次增加。 */
    stream->removing = 1;
    while (stream->play_callbacks_in_flight != 0) {
        mthread_cond_wait(&stream->play_callbacks_idle, &stream->mut);
    }
    mthread_mutex_unlock(&stream->mut);

    if (io_ready) lockEventDispatch();
    mthread_mutex_lock(&stream_registry_lock);
    mthread_mutex_lock(&stream->mut);
    clearStreamClientsLocked(stream);
    streams[stream->pos] = NULL;
    mthread_mutex_unlock(&stream->mut);
    mthread_mutex_unlock(&stream_registry_lock);
    if (io_ready) unlockEventDispatch();

    mthread_cond_destroy(&stream->play_callbacks_idle);
    mthread_mutex_destroy(&stream->mut);
    free(stream);
}

/** @brief 检查流路径可用，查找结果不会跨越注册表锁。 */
int streamIsRegistered(const char *path) {
    if (path == NULL) {
        LOG_ERROR("Failed to look up RTSP stream: path is null");
        return 0;
    }
    int available = 0;
    mthread_mutex_lock(&stream_registry_lock);
    RtspStream *stream = findStreamLocked(path);
    if (stream != NULL) {
        mthread_mutex_lock(&stream->mut);
        available = !stream->removing;
        mthread_mutex_unlock(&stream->mut);
    }
    mthread_mutex_unlock(&stream_registry_lock);
    return available;
}

/** @brief 在流锁内确认指定轨道当前可协商。 */
static int hasTrackLocked(const RtspStream *stream, RtspTrack track) {
    return !stream->removing &&
           (track == RTSP_TRACK_VIDEO ? stream->video_codec != VIDEO_NONE : stream->audio.codec != AUDIO_NONE);
}

/** @brief SETUP 仅允许请求已配置的轨道。 */
int streamHasTrack(const char *path, RtspTrack track) {
    if (path == NULL) {
        LOG_ERROR("Failed to look up RTSP track: stream path is null");
        return 0;
    }
    int available = 0;
    mthread_mutex_lock(&stream_registry_lock);
    RtspStream *stream = findStreamLocked(path);
    if (stream != NULL) {
        mthread_mutex_lock(&stream->mut);
        available = hasTrackLocked(stream, track);
        mthread_mutex_unlock(&stream->mut);
    }
    mthread_mutex_unlock(&stream_registry_lock);
    return available;
}

/**
 * @brief 根据流配置生成 SDP，仅在读取轨道配置时持锁。
 * @return 成功返回 0，流不可用或输出缓冲空间不足时返回负值。
 */
int streamGenerateSDP(const char *path, const char *local_ip, char *buffer, size_t capacity) {
    if (path == NULL || local_ip == NULL || buffer == NULL) {
        LOG_ERROR("Failed to generate RTSP SDP: stream path, local address or output buffer is null");
        return RTSP_RESULT_ERROR;
    }
    enum VIDEO_e video = VIDEO_NONE;
    RtspAudioTrackConfig audio = {AUDIO_NONE, 0, 0, 0};
    mthread_mutex_lock(&stream_registry_lock);
    RtspStream *stream = findStreamLocked(path);
    if (stream != NULL) {
        mthread_mutex_lock(&stream->mut);
        if (!stream->removing) {
            video = stream->video_codec;
            audio = stream->audio;
        }
        mthread_mutex_unlock(&stream->mut);
    }
    mthread_mutex_unlock(&stream_registry_lock);
    if (video == VIDEO_NONE && audio.codec == AUDIO_NONE) {
        LOG_DEBUG("Failed to generate RTSP SDP: stream is unavailable or has no media tracks");
        return RTSP_RESULT_ERROR;
    }
    return rtspWriteSdp(buffer, capacity, local_ip, video, &audio);
}

/**
 * @brief 在客户端可被事件线程处理前，完成传输接管、事件注册和 PLAY 响应入队。
 * @param stream 将要接纳客户端的媒体流。
 * @param pending 握手线程持有的连接及未处理消息。
 * @param slot 流中的空闲客户端槽位。
 * @return 0 表示成功，否则返回 RTSP 错误码。失败时把套接字交还握手线程。
 * @note 调用方持有事件派发锁和流锁。
 */
static int publishClientLocked(RtspStream *stream, RtspPendingClient *pending, int slot) {
    struct rtsp_client *client = calloc(1, sizeof(*client));
    if (client == NULL) {
        LOG_ERROR("Failed to attach RTSP client: playback connection allocation failed CSeq=%d", pending->play_cseq);
        return RTSP_STATUS_INTERNAL_SERVER_ERROR;
    }
    socket_t control = pending->transport.control;
    if (socketOutboxAttach(control) < 0) {
        free(client);
        return RTSP_STATUS_INTERNAL_SERVER_ERROR;
    }
    rtspTransportMove(&client->transport, &pending->transport);
    client->stream = stream;
    client->slot = (size_t)slot;
    /* 把握手时提前读到的后续 RTSP 请求一起交给播放阶段，避免切换时丢失字节。 */
    client->input = pending->input;
    strcpy(client->session_id, pending->session_id);
    rtspClientPrepareMedia(client);

    RtspResponse reply;
    rtspReplyPlay(&reply, pending->play_cseq, client->session_id);
    int handled = 0;
    int event_result = addClientEvents(client);
    if (event_result < 0 || reply.size == 0 ||
        socketOutboxSend(control, reply.bytes, reply.size, &handled) <= 0 || !handled) {
        if (reply.size == 0) {
            LOG_ERROR("Failed to attach RTSP client: PLAY response is empty fd=%llu CSeq=%d",
                      (unsigned long long)control, pending->play_cseq);
        } else if (event_result == RTSP_RESULT_OK && !handled) {
            LOG_ERROR("Failed to attach RTSP client: no send queue accepted the PLAY response fd=%llu CSeq=%d",
                      (unsigned long long)control, pending->play_cseq);
        }
        /* 撤销已登记的事件和发送队列，再交还连接，让握手线程能够发送错误响应。 */
        removeClientEvents(client);
        socketOutboxRemove(control);
        rtspTransportMove(&pending->transport, &client->transport);
        free(client);
        return RTSP_STATUS_INTERNAL_SERVER_ERROR;
    }

    /* PLAY 响应已入队，继续持锁发布客户端，后续送帧只会追加到响应之后。 */
    stream->clients[slot] = client;
    ++stream->count;
    return RTSP_RESULT_OK;
}

/**
 * @brief 按注册路径接管连接，成功后在锁外通知该流的首次 PLAY。
 * @param pending 已完成协商的连接。
 * @return 0 表示连接已移交，否则返回 RTSP 错误码并保留握手线程的套接字所有权。
 */
int attachClient(RtspPendingClient *pending) {
    if (pending == NULL) {
        LOG_ERROR("Failed to attach RTSP client: pending client is null");
        return RTSP_STATUS_INTERNAL_SERVER_ERROR;
    }
    RtspStreamPlayCallback callback = NULL;
    void *userdata = NULL;
    int result = RTSP_STATUS_NOT_FOUND;

    lockEventDispatch();
    mthread_mutex_lock(&stream_registry_lock);
    RtspStream *stream = findStreamLocked(pending->stream_path);
    if (stream != NULL) {
        mthread_mutex_lock(&stream->mut);
        if (!stream->removing) {
            int valid = 1;
            for (size_t i = 0; i < RTSP_TRACK_COUNT; ++i) {
                if (pending->transport.tracks[i].configured && !hasTrackLocked(stream, (RtspTrack)i)) valid = 0;
            }
            int slot = findClientSlot(stream);
            if (valid) {
                result = slot != RTSP_NO_CLIENT_SLOT ? publishClientLocked(stream, pending, slot) :
                         RTSP_STATUS_NOT_ENOUGH_BANDWIDTH;
            }
        }
        if (result == RTSP_RESULT_OK && stream->play_callback != NULL) {
            callback = stream->play_callback;
            userdata = stream->play_userdata;
            ++stream->play_callbacks_in_flight;
        }
        mthread_mutex_unlock(&stream->mut);
    }
    mthread_mutex_unlock(&stream_registry_lock);
    unlockEventDispatch();
    if (result == RTSP_STATUS_NOT_ENOUGH_BANDWIDTH) {
        LOG_WARN("Failed to attach RTSP client: stream viewer slots are full CSeq=%d", pending->play_cseq);
    } else if (result == RTSP_STATUS_NOT_FOUND) {
        LOG_DEBUG("Failed to attach RTSP client: stream is unavailable or track configuration changed CSeq=%d", pending->play_cseq);
    }

    /* 回调执行期间保留流对象，但不持有任何内部锁。 */
    if (callback != NULL) {
        callback(stream, userdata);
        mthread_mutex_lock(&stream->mut);
        if (--stream->play_callbacks_in_flight == 0) mthread_cond_signal(&stream->play_callbacks_idle);
        mthread_mutex_unlock(&stream->mut);
    }
    return result;
}

/** @brief 查询已加入媒体流的客户端数。 */
int getStreamClientCount(RtspStream *stream) {
    if (stream == NULL) {
        LOG_ERROR("Failed to get RTSP client count: stream handle is null");
        return RTSP_RESULT_ERROR;
    }
    mthread_mutex_lock(&stream->mut);
    int count = stream->count;
    mthread_mutex_unlock(&stream->mut);
    return count;
}

/** @brief 更新已配置视频轨道的 pacer 模式与目标码率。 */
int setVideoPacer(RtspStream *stream, RtspVideoPacerMode mode, int rate) {
    if (stream == NULL || (mode != RTSP_VIDEO_PACER_DISABLED && mode != RTSP_VIDEO_PACER_ENABLED) ||
        (mode == RTSP_VIDEO_PACER_ENABLED && rate <= 0)) {
        LOG_ERROR("Failed to set RTSP video send statistics target: invalid stream handle, mode, or bit rate mode=%d rate_bps=%d", mode, rate);
        return RTSP_RESULT_ERROR;
    }

    int effective_rate = mode == RTSP_VIDEO_PACER_ENABLED ? rate : 0;
    mthread_mutex_lock(&stream->mut);
    stream->video_pacer_mode = mode;
    stream->video_pacing_rate_bps = effective_rate;
    for (size_t i = 0; i < RTSP_CLIENTS_PER_STREAM; ++i) {
        struct rtsp_client *client = stream->clients[i];
        if (client != NULL) rtpPacerSetRate(&client->video_pacer, effective_rate);
    }
    mthread_mutex_unlock(&stream->mut);
    return RTSP_RESULT_OK;
}

/**
 * @brief 将输入帧分发给当前流内已经开始播放且仍可发送的客户端。
 * @param stream 媒体流句柄。
 * @param track 待发送帧所属的媒体轨道。
 * @param frame 完整编码帧，数据缓冲借用至调用返回。
 * @return 输入参数有效时返回 0，空句柄或无效帧参数返回负值。
 * @note 流锁覆盖客户端遍历和每个 RTP 源的状态更新。传输失败在连接层处理，
 *       返回 0 表示分发调用完成，客户端实收情况由接收端确认。
 */
static int distributeFrame(RtspStream *stream, RtspTrack track, const RtspMediaFrame *frame) {
    if (stream == NULL || frame == NULL || frame->data == NULL || frame->data_len <= 0) {
        LOG_ERROR("Failed to submit RTSP media frame: invalid stream handle or frame arguments track=%d bytes=%d",
                  track, frame != NULL ? frame->data_len : 0);
        return RTSP_RESULT_ERROR;
    }
    mthread_mutex_lock(&stream->mut);
    if (hasTrackLocked(stream, track)) {
        for (size_t i = 0; i < RTSP_CLIENTS_PER_STREAM; ++i) {
            struct rtsp_client *client = stream->clients[i];
            if (client != NULL && !client->closing) rtspClientSendFrame(client, track, frame);
        }
    }
    mthread_mutex_unlock(&stream->mut);
    return RTSP_RESULT_OK;
}

/** @brief 分发一帧视频，数据在调用返回前完成打包。 */
int sendVideoFrame(RtspStream *stream, const RtspMediaFrame *frame) {
    return distributeFrame(stream, RTSP_TRACK_VIDEO, frame);
}

/** @brief 分发一帧音频，数据在调用返回前完成打包。 */
int sendAudioFrame(RtspStream *stream, const RtspMediaFrame *frame) {
    return distributeFrame(stream, RTSP_TRACK_AUDIO, frame);
}

/** @brief 在流锁内拷贝视频发送统计快照。 */
int getVideoPacerStats(RtspStream *stream, RtspVideoPacerStats *stats){
    RtpPacerStats pacer_stats = {0};
    int i = 0;
    int reported = 0;

    if(stream == NULL || stats == NULL){
        LOG_ERROR("Failed to get RTSP video send statistics: %s", stream == NULL ? "stream handle is null" : "output buffer is null");
        return RTSP_RESULT_ERROR;
    }

    memset(stats, 0, sizeof(*stats));
    mthread_mutex_lock(&stream->mut);
    stats->mode = stream->video_pacer_mode;
    stats->pacing_rate_bps = stream->video_pacing_rate_bps;
    stats->total_client_count = stream->count;
    for(i = 0; i < RTSP_CLIENTS_PER_STREAM && reported < RTSP_VIDEO_PACER_STATS_MAX_CLIENTS; i++){
        const struct rtsp_client *client = stream->clients[i];
        if(client == NULL){
            continue;
        }
        memset(&pacer_stats, 0, sizeof(pacer_stats));
        rtpPacerGetStats(&client->video_pacer, &pacer_stats);
        stats->clients[reported].in_use = 1;
        snprintf(stats->clients[reported].client_ip,
                 sizeof(stats->clients[reported].client_ip),
                 "%s",
                 client->transport.peer_ip);
        stats->clients[reported].client_rtp_port =
            client->transport.mode == RTP_OVER_UDP ?
            client->transport.tracks[RTSP_TRACK_VIDEO].peer.rtp : RTSP_ENDPOINT_UNSET;
        stats->clients[reported].transport = client->transport.mode;
        stats->clients[reported].rate_bps = pacer_stats.rate_bps;
        stats->clients[reported].packet_count = pacer_stats.packet_count;
        stats->clients[reported].byte_count = pacer_stats.byte_count;
        stats->clients[reported].sleep_count = pacer_stats.sleep_count;
        stats->clients[reported].total_sleep_us = pacer_stats.total_sleep_us;
        stats->clients[reported].last_packet_bytes = pacer_stats.last_packet_bytes;
        stats->clients[reported].last_sleep_us = pacer_stats.last_sleep_us;
        stats->clients[reported].last_interval_us = pacer_stats.last_interval_us;
        stats->clients[reported].last_window_bps = pacer_stats.last_window_bps;
        stats->clients[reported].max_window_bps = pacer_stats.max_window_bps;
        stats->clients[reported].current_window_bps = pacer_stats.current_window_bps;
        stats->clients[reported].last_window_bytes = pacer_stats.last_window_bytes;
        stats->clients[reported].last_window_packets = pacer_stats.last_window_packets;
        stats->clients[reported].last_window_elapsed_us = pacer_stats.last_window_elapsed_us;
        stats->clients[reported].max_window_bytes = pacer_stats.max_window_bytes;
        stats->clients[reported].max_window_packets = pacer_stats.max_window_packets;
        stats->clients[reported].max_window_elapsed_us = pacer_stats.max_window_elapsed_us;
        stats->clients[reported].reset_count = pacer_stats.reset_count;
        stats->clients[reported].last_reset_reason = pacer_stats.last_reset_reason;
        stats->clients[reported].last_reset_lag_us = pacer_stats.last_reset_lag_us;
        stats->clients[reported].last_reset_now_us = pacer_stats.last_reset_now_us;
        stats->clients[reported].last_reset_next_send_ts_us = pacer_stats.last_reset_next_send_ts_us;
        stats->clients[reported].last_reset_window_bytes = pacer_stats.last_reset_window_bytes;
        stats->clients[reported].last_reset_window_packets = pacer_stats.last_reset_window_packets;
        reported++;
    }
    stats->reported_client_count = reported;
    mthread_mutex_unlock(&stream->mut);
    return RTSP_RESULT_OK;
}
