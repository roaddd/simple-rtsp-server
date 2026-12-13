/**
 * @file rtsp_client_io.c
 * @brief 已开始播放的客户端控制连接及 RTCP 接收。
 */
#include "server/rtsp_stream.h"
#include "platform/rtsp_result.h"
#include "protocol/rtsp_status.h"

#include "rtcp/rtcp_feedback.h"
#include "net/socket_outbox.h"
#include "logger.h"
#include <stdbool.h>

/** @brief 回应播放阶段的控制请求，返回 1 表示应在回复排空后关闭。 */
static int respondControl(const struct rtsp_client *client, const RtspRequest *request, RtspResponse *reply) {
    if (strcmp(request->method, "OPTIONS") == 0) {
        rtspReplyOptions(reply, request->cseq);
        return false;
    }
    const char *id = rtspRequestHeader(request, "Session");
    if (id != NULL && !rtspRequestMatchesSession(request, client->session_id)) {
        LOG_DEBUG("Rejected RTSP playback control request: session mismatch CSeq=%d", request->cseq);
        rtspReplyStatus(reply, request->cseq, RTSP_STATUS_SESSION_NOT_FOUND, NULL);
        return false;
    }

    int teardown = strcmp(request->method, "TEARDOWN") == 0;
    if (teardown || strcmp(request->method, "PLAY") == 0 ||
        strcmp(request->method, "GET_PARAMETER") == 0 || strcmp(request->method, "SET_PARAMETER") == 0 ||
        strcmp(request->method, "PAUSE") == 0) {
        rtspReplyStatus(reply, request->cseq, RTSP_STATUS_OK, client->session_id);
    } else {
        LOG_DEBUG("Rejected unsupported RTSP playback method fd=%llu CSeq=%d",
                  (unsigned long long)client->transport.control, request->cseq);
        rtspReplyStatus(reply, request->cseq, RTSP_STATUS_METHOD_NOT_ALLOWED, NULL);
    }
    return teardown;
}

/**
 * @brief 解析并入队一条播放阶段的控制响应。
 * @param client 由事件线程持有的观看连接。
 * @param frame 已收齐的文本消息范围。
 * @return 成功入队返回 0，响应无法生成或入队失败时返回负值并由事件层回收。
 */
static int replyToClient(struct rtsp_client *client, const RtspWireFrame *frame) {
    const socket_t fd = client->transport.control;
    RtspRequest request;
    RtspResponse reply = {0};
    int close_after_reply = 0;
    if (rtspRequestParse(&client->input, frame, &request) < 0) {
        LOG_DEBUG("Invalid RTSP playback request line, header field, or CSeq fd=%llu",
                  (unsigned long long)fd);
        rtspReplyStatus(&reply, request.cseq, RTSP_STATUS_BAD_REQUEST, NULL);
    } else {
        close_after_reply = respondControl(client, &request, &reply);
    }
    if (reply.size == 0) {
        LOG_ERROR("Failed to build RTSP playback response fd=%llu CSeq=%d",
                  (unsigned long long)fd, request.cseq);
        return RTSP_RESULT_ERROR;
    }

    if (close_after_reply) {
        /* 先在流锁下阻止后续媒体入队。已排队的字节和 TEARDOWN 响应按发送队列顺序刷出。 */
        mthread_mutex_lock(&client->stream->mut);
        client->closing = 1;
        mthread_mutex_unlock(&client->stream->mut);
    }
    if (sendWithTimeout(fd, reply.bytes, reply.size, 0) <= 0) {
        LOG_WARN("Failed to submit RTSP playback response fd=%llu CSeq=%d response_bytes=%zu",
                 (unsigned long long)fd, request.cseq, reply.size);
        return RTSP_RESULT_ERROR;
    }
    if (close_after_reply) socketOutboxCloseAfterDrain(fd);
    return RTSP_RESULT_OK;
}

/** @brief 消费缓存中已完整到达的 RTSP 请求和交织 RTCP 包。 */
static int processInput(struct rtsp_client *client) {
    while (!client->closing) {
        RtspWireFrame frame;
        int ready = rtspInputPeek(&client->input, &frame);
        if (ready == RTSP_INPUT_MALFORMED) {
            LOG_WARN("Closing RTSP playback connection: malformed message boundary fd=%llu buffered_bytes=%zu",
                     (unsigned long long)client->transport.control, client->input.used);
        }
        if (ready != RTSP_INPUT_READY) return ready;
        if (frame.interleaved) {
            rtcpHandleInterleaved(client, frame.channel,
                                  (const uint8_t *)client->input.bytes + frame.header_size,
                                  (int)(frame.size - frame.header_size));
        } else if (replyToClient(client, &frame) < 0) {
            return RTSP_RESULT_ERROR;
        }
        rtspInputConsume(&client->input, &frame);
    }
    return RTSP_RESULT_OK;
}

/** @brief 从事件所属的 UDP RTCP 套接字接收一个数据报。 */
static int readUdpFeedback(struct rtsp_client *client, socket_t fd) {
    for (size_t i = 0; i < RTSP_TRACK_COUNT; ++i) {
        if (client->transport.tracks[i].rtcp_socket != fd) continue;
        char bytes[1600];
        int count = recv(fd, bytes, sizeof(bytes), 0);
        if (count > 0) rtcpHandleUdp(client, (RtspTrack)i, (const uint8_t *)bytes, count);
        if (count < 0) {
            int error = socketLastError();
            if (!socketErrorIsTransient(error)) {
                LOG_DEBUG("Failed to receive RTCP over UDP fd=%llu track=%zu error=%d",
                          (unsigned long long)fd, i, error);
            }
        }
        return RTSP_RESULT_OK;
    }
    LOG_WARN("Ignored RTCP read event: socket is not assigned to a track fd=%llu", (unsigned long long)fd);
    return RTSP_RESULT_OK;
}

/**
 * @brief 处理可读事件，继续解析 TCP 控制消息或读取 UDP RTCP 数据报。
 * @param event 当前由事件线程派发的 TCP 或 UDP RTCP 事件。
 * @return 0 表示连接可继续使用。EOF、不可恢复的接收错误或解析错误返回负值。
 */
int rtspClientRead(event_data_ptr_t *event) {
    struct rtsp_client *client = event == NULL ? NULL : event->user_data;
    if (client == NULL || client->stream == NULL) {
        LOG_ERROR("Failed to read RTSP client event: client or stream is missing");
        return RTSP_RESULT_ERROR;
    }
    if (client->closing) return RTSP_RESULT_OK;
    if (event->fd_type == FD_TYPE_UDP_RTCP) return readUdpFeedback(client, event->fd);
    if (event->fd_type != FD_TYPE_TCP) return RTSP_RESULT_OK;

    /* 先消费缓冲中的完整消息，再把新字节追加到未收齐消息的末尾。 */
    if (processInput(client) < 0) return RTSP_RESULT_ERROR;
    if (client->closing) return RTSP_RESULT_OK;
    RtspInput *input = &client->input;
    if (input->used == sizeof(input->bytes)) {
        LOG_DEBUG("Failed to receive RTSP playback request: input buffer full fd=%llu", (unsigned long long)event->fd);
        return RTSP_RESULT_ERROR;
    }
    int count = recvWithTimeout(event->fd, input->bytes + input->used, sizeof(input->bytes) - input->used, 0);
    if (count < 0) {
        int error = socketLastError();
        if (socketErrorIsTransient(error)) return RTSP_RESULT_OK;
        LOG_DEBUG("Failed to receive RTSP playback control data fd=%llu error=%d",
                  (unsigned long long)event->fd, error);
        return RTSP_RESULT_ERROR;
    }
    if (count == 0) {
        if (input->used != 0) {
            LOG_WARN("RTSP peer closed during an incomplete playback message fd=%llu buffered_bytes=%zu",
                     (unsigned long long)event->fd, input->used);
        }
        return RTSP_RESULT_ERROR;
    }
    input->used += (size_t)count;
    return processInput(client);
}

/** @brief 刷新 TCP 队列，顺便处理从握手阶段移交的完整请求。 */
int rtspClientWrite(event_data_ptr_t *event) {
    if (event == NULL) {
        LOG_ERROR("Failed to write RTSP client event: event is null");
        return RTSP_RESULT_ERROR;
    }
    if (event->fd_type != FD_TYPE_TCP) return RTSP_RESULT_OK;
    struct rtsp_client *client = event->user_data;
    if (client == NULL || client->stream == NULL) {
        LOG_ERROR("Failed to write RTSP client event: client or stream is missing");
        return RTSP_RESULT_ERROR;
    }
    if (processInput(client) < 0) return RTSP_RESULT_ERROR;
    return socketOutboxFlush(event->fd);
}
