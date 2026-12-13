/**
 * @file rtsp_client_handle.c
 * @brief 解析并协商首次播放，按 RTSP 方法处理握手状态。
 *
 * DESCRIBE 描述媒体流。每次 SETUP 为当前控制连接增加或更新一条轨道，
 * 响应使用该连接的 Session。首次 PLAY 验证同一路径和 Session 后，
 * 把连接连同已读但未处理的字节移交给播放阶段。
 */
#include "rtsp_client_handle.h"
#include "platform/rtsp_result.h"
#include "protocol/rtsp_status.h"

#include "logger.h"
#include "protocol/common.h"
#include "server/rtsp_stream.h"
#include <stdbool.h>

#define HANDSHAKE_BYTES_READ 1 /* 已向输入缓冲追加新字节。 */
#define HANDSHAKE_NO_PLAY (-1) /* 正常结束握手阶段，无需接管播放连接。 */

static const char digest_realm[] = "simple-rtsp-server";

typedef enum {
    HANDSHAKE_CONTINUE,
    HANDSHAKE_READY,
    HANDSHAKE_CLOSE
} HandshakeResult;

/** @brief 提取 RTSP URL 的流路径；SETUP 同时解析结尾的轨道名。 */
static int readStreamPath(const char *url, char path[RTSP_STREAM_PATH_SIZE], RtspTrack *track) {
    static const char scheme[] = "rtsp://";
    if (strncmp(url, scheme, sizeof(scheme) - 1) != 0) {
        LOG_DEBUG("Failed to parse RTSP URL: expected the rtsp scheme");
        return RTSP_RESULT_ERROR;
    }

    const char *authority = url + sizeof(scheme) - 1;
    const char *start = strchr(authority, '/');
    if (start == NULL || start == authority) {
        LOG_DEBUG("Failed to parse RTSP URL: missing authority or path separator");
        return RTSP_RESULT_ERROR;
    }
    ++start;
    size_t length = strlen(start);
    if (track != NULL) {
        const char *separator = strrchr(start, '/');
        if (separator == NULL) {
            LOG_DEBUG("Failed to parse RTSP track URL: missing track suffix");
            return RTSP_RESULT_ERROR;
        }
        if (strcmp(separator + 1, "track0") == 0) {
            *track = RTSP_TRACK_VIDEO;
        } else if (strcmp(separator + 1, "track1") == 0) {
            *track = RTSP_TRACK_AUDIO;
        } else {
            LOG_DEBUG("Failed to parse RTSP track URL: expected track0 or track1");
            return RTSP_RESULT_ERROR;
        }
        length = (size_t)(separator - start);
    }
    if (length == 0 || length >= RTSP_STREAM_PATH_SIZE) {
        LOG_DEBUG("Failed to parse RTSP URL: invalid stream path length bytes=%zu", length);
        return RTSP_RESULT_ERROR;
    }
    memcpy(path, start, length);
    path[length] = '\0';
    return RTSP_RESULT_OK;
}

/** @brief 从已连接的控制套接字获取本地 IPv4 地址，供 SDP 使用。 */
static int readLocalAddress(socket_t fd, char ip[RTSP_IPV4_TEXT_SIZE]) {
    struct sockaddr_in address;
#ifdef _WIN32
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    if (getsockname(fd, (struct sockaddr *)&address, &length) != 0) {
        LOG_ERROR("Failed to get the local IPv4 address for DESCRIBE fd=%llu error=%d",
                  (unsigned long long)fd, socketLastError());
        return RTSP_RESULT_ERROR;
    }
    uint32_t host = ntohl(address.sin_addr.s_addr);
    snprintf(ip, RTSP_IPV4_TEXT_SIZE, "%u.%u.%u.%u",
             (unsigned)(host >> 24), (unsigned)((host >> 16) & 255U),
             (unsigned)((host >> 8) & 255U), (unsigned)(host & 255U));
    return RTSP_RESULT_OK;
}

/** @brief OPTIONS 可直接回答，协商请求在启用鉴权时须通过 Digest 验证。 */
static int authorized(const RtspRequest *request, const RtspHandshakeAuth *auth, const char *nonce) {
    if (!auth->enabled || strcmp(request->method, "OPTIONS") == 0) return true;
    const char *header = rtspRequestHeader(request, "Authorization");
    AuthorizationInfo *info = findAuthorizationByValue(header);
    RtspDigestChallenge challenge = {auth->user, auth->password, digest_realm, nonce};
    int valid = info != NULL && info->uri != NULL && strcmp(info->uri, request->url) == 0 &&
                authorizationVerify(&challenge, request->method, info) == RTSP_RESULT_OK;
    freeAuthorizationInfo(info);
    /* 未携带 Authorization 是正常的挑战流程，只记录携带鉴权头却验证失败的请求。 */
    if (!valid && header != NULL) {
        LOG_DEBUG("Rejected RTSP Digest authorization CSeq=%d", request->cseq);
    }
    return valid;
}

/** @brief 为 DESCRIBE 生成对应注册流的 SDP。 */
static int describeStream(const RtspPendingClient *client, const RtspRequest *request,
                          const char *path, RtspResponse *reply) {
    char local_ip[RTSP_IPV4_TEXT_SIZE];
    char sdp[1024];
    const socket_t fd = client->transport.control;
    if (readLocalAddress(fd, local_ip) < 0) {
        LOG_WARN("Failed to handle RTSP DESCRIBE: no local address for SDP fd=%llu CSeq=%d",
                 (unsigned long long)fd, request->cseq);
        return RTSP_STATUS_INTERNAL_SERVER_ERROR;
    }
    if (streamGenerateSDP(path, local_ip, sdp, sizeof(sdp)) < 0) {
        LOG_WARN("Failed to handle RTSP DESCRIBE: SDP generation failed fd=%llu CSeq=%d",
                 (unsigned long long)fd, request->cseq);
        return RTSP_STATUS_NOT_FOUND;
    }
    rtspReplyDescribe(reply, request, sdp);
    return RTSP_RESULT_OK;
}

/**
 * @brief 根据轨道 URL 和 Transport 协商端点，成功后回显当前 Session。
 * @param client 保存握手阶段的连接、已协商轨道和第一次成功 SETUP 的流路径。
 * @param request 本次 SETUP 请求，URL 以 track0 或 track1 结束。
 * @param reply 输出成功响应，失败状态由调用方生成响应。
 * @return 0 表示成功。404 表示路径或轨道不可用，455 表示与已协商流不同。
 *         传输层还可能返回 461（参数不支持）或 500（资源分配失败）。
 */
static int setupTrack(RtspPendingClient *client, const RtspRequest *request, RtspResponse *reply) {
    const socket_t fd = client->transport.control;
    char path[RTSP_STREAM_PATH_SIZE];
    RtspTrack track;
    /* 先从 URL 提取目标轨道，再检查注册表和当前连接已绑定的媒体流。 */
    if (readStreamPath(request->url, path, &track) < 0) {
        LOG_WARN("Rejected RTSP SETUP: invalid track URL fd=%llu CSeq=%d",
                 (unsigned long long)fd, request->cseq);
        return RTSP_STATUS_NOT_FOUND;
    }
    if (!streamHasTrack(path, track)) {
        LOG_WARN("Rejected RTSP SETUP: stream or requested track is unavailable fd=%llu CSeq=%d track=%d",
                 (unsigned long long)fd, request->cseq, track);
        return RTSP_STATUS_NOT_FOUND;
    }
    if (client->stream_path[0] != '\0' && strcmp(client->stream_path, path) != 0) {
        LOG_WARN("Rejected RTSP SETUP: connection is already bound to another stream fd=%llu CSeq=%d track=%d",
                 (unsigned long long)fd, request->cseq, track);
        return RTSP_STATUS_METHOD_NOT_VALID_IN_THIS_STATE;
    }

    const char *header = rtspRequestHeader(request, "Transport");
    if (header == NULL) {
        LOG_WARN("Rejected RTSP SETUP: missing Transport header fd=%llu CSeq=%d track=%d",
                 (unsigned long long)fd, request->cseq, track);
        return RTSP_STATUS_UNSUPPORTED_TRANSPORT;
    }
    int status = rtspTransportSetup(&client->transport, track, header);
    if (status != RTSP_RESULT_OK) {
        LOG_WARN("Rejected RTSP SETUP: transport negotiation failed fd=%llu CSeq=%d track=%d status=%d",
                 (unsigned long long)fd, request->cseq, track, status);
        return status;
    }
    /* 传输端点提交成功后锁定流路径，后续 SETUP 可为同一流协商其他轨道。 */
    strcpy(client->stream_path, path);
    rtspReplySetup(reply, request->cseq, &client->transport, track, client->session_id);
    return RTSP_RESULT_OK;
}

/**
 * @brief 检查首次 PLAY 使用整条流的 URL 和 SETUP 返回的 Session。
 * @return 校验通过返回 0，路径状态不匹配返回 455，Session 不匹配返回 454。
 */
static int checkPlay(const RtspPendingClient *client, const RtspRequest *request, const char *path) {
    const socket_t fd = client->transport.control;
    if (strcmp(client->stream_path, path) != 0) {
        LOG_WARN("Rejected initial RTSP PLAY: request does not address the configured stream fd=%llu CSeq=%d",
                 (unsigned long long)fd, request->cseq);
        return RTSP_STATUS_METHOD_NOT_VALID_IN_THIS_STATE;
    }
    if (!rtspRequestMatchesSession(request, client->session_id)) {
        LOG_WARN("Rejected initial RTSP PLAY: missing or mismatched Session fd=%llu CSeq=%d",
                 (unsigned long long)fd, request->cseq);
        return RTSP_STATUS_SESSION_NOT_FOUND;
    }
    return RTSP_RESULT_OK;
}

/** @brief 分发一条完整握手请求；PLAY 成功由接管客户端的模块确认。 */
static HandshakeResult handleRequest(RtspPendingClient *client, const RtspRequest *request,
                                     RtspResponse *reply) {
    if (strcmp(request->method, "SETUP") == 0) {
        int status = setupTrack(client, request, reply);
        if (status != RTSP_RESULT_OK) {
            rtspReplyStatus(reply, request->cseq, status, NULL);
        }
        return HANDSHAKE_CONTINUE;
    }

    char path[RTSP_STREAM_PATH_SIZE];
    if (readStreamPath(request->url, path, NULL) < 0 || !streamIsRegistered(path)) {
        LOG_DEBUG("Rejected RTSP handshake request: invalid URL or unavailable stream fd=%llu CSeq=%d",
                  (unsigned long long)client->transport.control, request->cseq);
        rtspReplyStatus(reply, request->cseq, RTSP_STATUS_NOT_FOUND, NULL);
        return HANDSHAKE_CONTINUE;
    }
    if (strcmp(request->method, "OPTIONS") == 0) {
        rtspReplyOptions(reply, request->cseq);
    } else if (strcmp(request->method, "DESCRIBE") == 0) {
        int status = describeStream(client, request, path, reply);
        if (status != RTSP_RESULT_OK) rtspReplyStatus(reply, request->cseq, status, NULL);
    } else if (strcmp(request->method, "PLAY") == 0) {
        int status = checkPlay(client, request, path);
        if (status == RTSP_RESULT_OK) {
            /* 接管成功后再由流模块回复此 CSeq，避免先回复 200 再发现连接无法加入。 */
            client->play_cseq = request->cseq;
            return HANDSHAKE_READY;
        }
        rtspReplyStatus(reply, request->cseq, status, NULL);
    } else if (strcmp(request->method, "TEARDOWN") == 0) {
        rtspReplyStatus(reply, request->cseq, RTSP_STATUS_OK, client->session_id);
        return HANDSHAKE_CLOSE;
    } else {
        LOG_DEBUG("Rejected unsupported RTSP handshake method fd=%llu CSeq=%d",
                  (unsigned long long)client->transport.control, request->cseq);
        rtspReplyStatus(reply, request->cseq, RTSP_STATUS_METHOD_NOT_ALLOWED, NULL);
    }
    return HANDSHAKE_CONTINUE;
}

/** @brief 读取一批新字节，定期返回以观察停服请求。 */
static int readHandshakeInput(RtspPendingClient *client) {
    socket_t fd = client->transport.control;
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(fd, &readable);
    struct timeval wait = {0, 50000};
#ifdef _WIN32
    int ready = select(0, &readable, NULL, NULL, &wait);
#else
    int ready = select(fd + 1, &readable, NULL, NULL, &wait);
#endif
    if (ready < 0) {
        int error = socketLastError();
        if (!rtspServerStopping()) {
            LOG_WARN("Failed to wait for an RTSP handshake request fd=%llu error=%d",
                     (unsigned long long)fd, error);
        }
        return ready;
    }
    if (ready == 0) return ready;

    RtspInput *input = &client->input;
    int count = recvWithTimeout(fd, input->bytes + input->used, sizeof(input->bytes) - input->used, 0);
    if (count < 0) {
        int error = socketLastError();
        if (!rtspServerStopping()) {
            LOG_WARN("Failed to receive an RTSP handshake request fd=%llu error=%d",
                     (unsigned long long)fd, error);
        }
        return RTSP_RESULT_ERROR;
    }
    if (count == 0) {
        /* 空缓冲遇到 EOF 可能是端口探测。只有还剩半条请求时才记录异常断开。 */
        if (input->used != 0 && !rtspServerStopping()) {
            LOG_WARN("RTSP peer closed during an incomplete handshake request fd=%llu buffered_bytes=%zu",
                     (unsigned long long)fd, input->used);
        }
        return RTSP_RESULT_ERROR;
    }
    input->used += (size_t)count;
    return HANDSHAKE_BYTES_READ;
}

/**
 * @brief 从同一个 TCP 控制连接接收 RTSP 请求，完成轨道协商并等待首次有效的 PLAY。
 * @param client 握手线程持有的连接及输入缓冲，保存已协商的轨道和待确认的 PLAY 序号。
 * @param auth 本次服务启动时保存的只读鉴权配置。
 * @return RTSP_RESULT_OK 表示首次 PLAY 校验通过，调用方可尝试接管。
 *         负值表示协商未进入播放，例如连接断开、处理失败、TEARDOWN 或停服。
 * @note 套接字仍归握手线程持有。由调用方移交连接，或在握手结束后关闭。
 */
int rtspNegotiateClient(RtspPendingClient *client, const RtspHandshakeAuth *auth) {
    if (client == NULL || auth == NULL) {
        LOG_ERROR("Failed to negotiate RTSP connection: client or authentication context is null");
        return RTSP_RESULT_ERROR;
    }
    /* 为当前控制连接准备 Session ID。启用 Digest 鉴权时才生成挑战使用的 nonce。 */
    char nonce[33];
    if (auth->enabled) generateNonce(nonce, sizeof(nonce));
    generateSessionId(client->session_id, sizeof(client->session_id));

    const socket_t fd = client->transport.control;
    while (!rtspServerStopping()) {
        /* 优先处理已经缓存在本地的请求。只有首条消息尚未收齐时才从 TCP 套接字追加字节。 */
        RtspWireFrame frame;
        int ready = rtspInputPeek(&client->input, &frame);
        if (ready == RTSP_INPUT_MALFORMED) {
            LOG_WARN("Aborting RTSP handshake: malformed message boundary fd=%llu buffered_bytes=%zu",
                     (unsigned long long)fd, client->input.used);
            return RTSP_RESULT_ERROR;
        }
        if (ready == RTSP_INPUT_INCOMPLETE) {
            /* 读取函数持有具体的系统错误码，并区分异常断开和停服。 */
            if (readHandshakeInput(client) < 0) return RTSP_RESULT_ERROR;
            continue;
        }

        RtspRequest request;
        RtspResponse reply = {0};
        HandshakeResult result = HANDSHAKE_CONTINUE;
        /* 握手阶段只处理 RTSP 文本请求。交织帧在进入播放阶段后由事件线程处理。 */
        if (frame.interleaved) {
            LOG_WARN("Rejected RTSP interleaved data before handshake completion fd=%llu channel=%u",
                     (unsigned long long)fd, (unsigned)frame.channel);
            return RTSP_RESULT_ERROR;
        }
        /* 先解析请求头，再检查鉴权。通过后由请求方法决定生成响应还是准备移交。 */
        if (rtspRequestParse(&client->input, &frame, &request) < 0) {
            LOG_DEBUG("Invalid RTSP handshake request line, header field, or CSeq fd=%llu",
                      (unsigned long long)fd);
            rtspReplyStatus(&reply, request.cseq, RTSP_STATUS_BAD_REQUEST, NULL);
        } else if (!authorized(&request, auth, nonce)) {
            rtspReplyUnauthorized(&reply, request.cseq, digest_realm, nonce);
        } else {
            result = handleRequest(client, &request, &reply);
        }

        /* 只消费当前请求。同次读取中的后续字节继续留在缓冲区，移交时随连接一起转交。 */
        rtspInputConsume(&client->input, &frame);

        /* 首次 PLAY 已校验并记录 CSeq。接管方登记 IO 事件后再将 PLAY 成功响应放入发送队列。 */
        if (result == HANDSHAKE_READY) return RTSP_RESULT_OK;

        /* 其余请求仍由握手线程回复。TEARDOWN 在发送响应后结束握手。 */
        if (reply.size == 0) {
            LOG_ERROR("Failed to build RTSP handshake response fd=%llu CSeq=%d",
                      (unsigned long long)fd, request.cseq);
            return RTSP_RESULT_ERROR;
        }
        if (sendWithTimeout(fd, reply.bytes, reply.size, 0) < 0) {
            if (!rtspServerStopping()) {
                LOG_WARN("Failed to send RTSP handshake response fd=%llu CSeq=%d response_bytes=%zu",
                         (unsigned long long)fd, request.cseq, reply.size);
            }
            return RTSP_RESULT_ERROR;
        }
        if (result == HANDSHAKE_CLOSE) return HANDSHAKE_NO_PLAY;
    }
    return HANDSHAKE_NO_PLAY;
}
