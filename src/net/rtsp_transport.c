/**
 * @file rtsp_transport.c
 * @brief 协商 RTP 轨道并管理控制连接与 UDP 套接字的所有权。
 */
#include "rtsp_transport.h"
#include "platform/rtsp_result.h"
#include "protocol/rtsp_status.h"
#include "logger.h"
#include <stdbool.h>

/** @brief 初始化连接和轨道，未配置的端点及套接字使用无效值。 */
void rtspTransportInit(RtspTransport *transport, socket_t control, const char *peer_ip) {
    if (transport == NULL) {
        LOG_ERROR("Failed to initialize RTSP transport: transport is null");
        return;
    }
    memset(transport, 0, sizeof(*transport));
    transport->control = control;
    if (peer_ip != NULL) {
        snprintf(transport->peer_ip, sizeof(transport->peer_ip), "%s", peer_ip);
    }
    for (size_t i = 0; i < RTSP_TRACK_COUNT; ++i) {
        RtspTrackTransport *track = &transport->tracks[i];
        track->peer = (RtspEndpointPair){RTSP_ENDPOINT_UNSET, RTSP_ENDPOINT_UNSET};
        track->local = (RtspEndpointPair){RTSP_ENDPOINT_UNSET, RTSP_ENDPOINT_UNSET};
        track->rtp_socket = INVALID_SOCKET;
        track->rtcp_socket = INVALID_SOCKET;
    }
}

/** @brief 关闭连接拥有的所有套接字，允许重复调用。 */
void rtspTransportClose(RtspTransport *transport) {
    if (transport == NULL) return;
    for (size_t i = 0; i < RTSP_TRACK_COUNT; ++i) {
        RtspTrackTransport *track = &transport->tracks[i];
        if (track->rtp_socket != INVALID_SOCKET) {
            closeSocket(track->rtp_socket);
        }
        if (track->rtcp_socket != INVALID_SOCKET) {
            closeSocket(track->rtcp_socket);
        }
    }
    if (transport->control != INVALID_SOCKET) {
        closeSocket(transport->control);
    }
    rtspTransportInit(transport, INVALID_SOCKET, NULL);
}

/** @brief 把全部套接字移到空目标对象，源对象随即失去所有权。 */
void rtspTransportMove(RtspTransport *destination, RtspTransport *source) {
    if (destination == NULL || source == NULL) {
        LOG_ERROR("Failed to transfer RTSP transport: source or destination is null");
        return;
    }
    *destination = *source;
    rtspTransportInit(source, INVALID_SOCKET, NULL);
}

/** @brief 解析一对十进制通道号或端口号。 */
static int parsePair(const char *text, int min, int max, RtspEndpointPair *pair) {
    char *end;
    if (*text < '0' || *text > '9') {
        LOG_DEBUG("Failed to parse RTSP Transport endpoints: missing numeric RTP endpoint");
        return RTSP_RESULT_ERROR;
    }
    long rtp = strtol(text, &end, 10);
    if (rtp < min || rtp > max || *end != '-') {
        LOG_DEBUG("Failed to parse RTSP Transport endpoints: RTP value out of range or missing pair separator");
        return RTSP_RESULT_ERROR;
    }
    text = end + 1;
    if (*text < '0' || *text > '9') {
        LOG_DEBUG("Failed to parse RTSP Transport endpoints: missing numeric RTCP endpoint");
        return RTSP_RESULT_ERROR;
    }
    long rtcp = strtol(text, &end, 10);
    if (rtcp < min || rtcp > max || rtp == rtcp || (*end != '\0' && *end != ';')) {
        LOG_DEBUG("Failed to parse RTSP Transport endpoints: invalid RTCP value, duplicate endpoint or trailing data");
        return RTSP_RESULT_ERROR;
    }
    *pair = (RtspEndpointPair){(int)rtp, (int)rtcp};
    return RTSP_RESULT_OK;
}

/** @brief 解析单播 Transport，仅接受服务器实际提供的 TCP 交织与 UDP 模式。 */
static int parseTransport(const char *header, RtspTransportMode *mode, RtspEndpointPair *pair) {
    static const char tcp[] = "RTP/AVP/TCP;";
    static const char udp[] = "RTP/AVP/UDP;";
    static const char avp[] = "RTP/AVP;";
    if (header == NULL) {
        LOG_DEBUG("Failed to parse RTSP Transport: missing header");
        return RTSP_RESULT_ERROR;
    }
    if (strncmp(header, tcp, sizeof(tcp) - 1) == 0) {
        *mode = RTP_OVER_TCP;
        header += sizeof(tcp) - 1;
    } else if (strncmp(header, udp, sizeof(udp) - 1) == 0) {
        *mode = RTP_OVER_UDP;
        header += sizeof(udp) - 1;
    } else if (strncmp(header, avp, sizeof(avp) - 1) == 0) {
        *mode = RTP_OVER_UDP;
        header += sizeof(avp) - 1;
    } else {
        LOG_DEBUG("Failed to parse RTSP Transport: unsupported transport profile");
        return RTSP_RESULT_ERROR;
    }

    const char *key = *mode == RTP_OVER_TCP ? "interleaved=" : "client_port=";
    size_t key_length = strlen(key);
    const char *endpoint = NULL;
    while (*header != '\0') {
        const char *next = strchr(header, ';');
        size_t length = next != NULL ? (size_t)(next - header) : strlen(header);
        if (length == sizeof("multicast") - 1 && strncmp(header, "multicast", length) == 0) {
            LOG_DEBUG("Failed to parse RTSP Transport: multicast is unsupported");
            return RTSP_RESULT_ERROR;
        }
        if (length >= key_length && strncmp(header, key, key_length) == 0) {
            endpoint = header + key_length;
        }
        if (next == NULL) {
            break;
        }
        header = next + 1;
    }
    if (endpoint == NULL) {
        LOG_DEBUG("Failed to parse RTSP Transport: missing %s endpoint pair",
                  *mode == RTP_OVER_TCP ? "interleaved channel" : "client port");
        return RTSP_RESULT_ERROR;
    }
    return parsePair(endpoint, *mode == RTP_OVER_TCP ? 0 : 1, *mode == RTP_OVER_TCP ? 255 : 65535, pair);
}

/** @brief 检查将分配给新轨道的 TCP 通道与已有轨道是否重合。 */
static int conflictsWithOtherTrack(const RtspTransport *transport, RtspTrack track, RtspEndpointPair peer) {
    for (size_t i = 0; i < RTSP_TRACK_COUNT; ++i) {
        const RtspTrackTransport *other = &transport->tracks[i];
        if (i != (size_t)track && other->configured &&
            (peer.rtp == other->peer.rtp || peer.rtp == other->peer.rtcp ||
             peer.rtcp == other->peer.rtp || peer.rtcp == other->peer.rtcp)) {
            return true;
        }
    }
    return false;
}

/** @brief 从系统分配的端口出发，绑定一对相邻的 RTP/RTCP UDP 端口。 */
static int openUdpPair(RtspTrackTransport *track) {
    int error = 0;
    for (int attempt = 0; attempt < 32; ++attempt) {
        socket_t first = socket(AF_INET, SOCK_DGRAM, 0);
        if (first == INVALID_SOCKET) {
            LOG_ERROR("Failed to create the first RTP/RTCP UDP socket error=%d", socketLastError());
            return RTSP_RESULT_ERROR;
        }
        socket_t second = socket(AF_INET, SOCK_DGRAM, 0);
        if (second == INVALID_SOCKET) {
            LOG_ERROR("Failed to create the second RTP/RTCP UDP socket error=%d", socketLastError());
            closeSocket(first);
            return RTSP_RESULT_ERROR;
        }

        struct sockaddr_in address;
#ifdef _WIN32
        int length = sizeof(address);
#else
        socklen_t length = sizeof(address);
#endif
        if (bindSocketAddr(first, "0.0.0.0", 0) == 0 &&
            getsockname(first, (struct sockaddr *)&address, &length) == 0) {
            int first_port = ntohs(address.sin_port);
            int second_port = first_port ^ 1;
            if (bindSocketAddr(second, "0.0.0.0", second_port) == 0 &&
                setNonBlock(first) == 0 && setNonBlock(second) == 0) {
                /* 系统分配的第一个端口可能为奇数，偶数端口始终用于 RTP。 */
                int first_is_rtp = (first_port & 1) == 0;
                track->local.rtp = first_is_rtp ? first_port : second_port;
                track->local.rtcp = first_is_rtp ? second_port : first_port;
                track->rtp_socket = first_is_rtp ? first : second;
                track->rtcp_socket = first_is_rtp ? second : first;
                return RTSP_RESULT_OK;
            }
        }
        /* 相邻端口可能被占用，只在耗尽重试后记录最终系统错误码。 */
        error = socketLastError();
        closeSocket(first);
        closeSocket(second);
    }
    LOG_ERROR("Failed to allocate adjacent RTP/RTCP UDP ports after 32 attempts last_error=%d", error);
    return RTSP_RESULT_ERROR;
}

/**
 * @brief 为轨道协商传输，失败时保留已有轨道和所有权。
 * @param transport 当前握手线程独占的连接传输对象。
 * @param track_id SETUP 请求的轨道。
 * @param header RTSP Transport 头部值。
 * @return 0 表示成功，461 表示传输不可用，500 表示本地资源分配失败。
 */
int rtspTransportSetup(RtspTransport *transport, RtspTrack track_id, const char *header) {
    if (transport == NULL || (unsigned int)track_id >= RTSP_TRACK_COUNT) {
        LOG_ERROR("Failed to configure RTSP transport: missing transport or invalid track=%d", track_id);
        return RTSP_STATUS_INTERNAL_SERVER_ERROR;
    }
    RtspTransportMode mode;
    RtspEndpointPair peer;
    if (parseTransport(header, &mode, &peer) < 0) {
        LOG_DEBUG("Rejected RTSP SETUP: malformed Transport header or unsupported transport track=%d", track_id);
        return RTSP_STATUS_UNSUPPORTED_TRANSPORT;
    }
    if (transport->mode != RTSP_TRANSPORT_UNSET && mode != transport->mode) {
        LOG_DEBUG("Rejected RTSP SETUP: transport mode differs from the negotiated track mode track=%d", track_id);
        return RTSP_STATUS_UNSUPPORTED_TRANSPORT;
    }
    if (mode == RTP_OVER_TCP && conflictsWithOtherTrack(transport, track_id, peer)) {
        LOG_DEBUG("Rejected RTSP SETUP: TCP interleaved channel conflict track=%d RTP=%d RTCP=%d",
                  track_id, peer.rtp, peer.rtcp);
        return RTSP_STATUS_UNSUPPORTED_TRANSPORT;
    }

    RtspTrackTransport *track = &transport->tracks[track_id];
    if (mode == RTP_OVER_UDP && !track->configured && openUdpPair(track) < 0) {
        LOG_DEBUG("Failed to configure RTSP UDP transport: local endpoint pair unavailable track=%d", track_id);
        return RTSP_STATUS_INTERNAL_SERVER_ERROR;
    }
    track->peer = peer;
    track->configured = 1;
    transport->mode = mode;
    return RTSP_RESULT_OK;
}

/**
 * @brief 发送一条完整 RTP 或 RTCP 数据报。
 * @param transport 播放连接的已协商传输对象。
 * @param track_id 数据报所属轨道。
 * @param is_rtcp 非零时使用 RTCP 端点。
 * @param packet 待发送的数据报，调用返回后可回收。
 * @param size 数据报字节数。
 * @return TCP 入队或 UDP 发送的字节数，失败时返回负值。
 *
 * TCP 交织帧偏移
 *   0       '$'（0x24）
 *   1       该轨道协商出的 RTP 或 RTCP 通道号
 *   2～3    RTP 或 RTCP 包体长度，16 位大端整数
 *   4 起    完整 RTP 或 RTCP 包
 *
 * UDP 使用该轨道独立的套接字和客户端端口，发送的单个数据报直接承载包体。
 */
int rtspTransportSendPacket(const RtspTransport *transport, RtspTrack track_id, int is_rtcp,
                            const void *packet, size_t size) {
    if (transport == NULL || packet == NULL || (unsigned int)track_id >= RTSP_TRACK_COUNT) {
        LOG_ERROR("Failed to submit RTP/RTCP packet: missing transport or packet, or invalid track=%d", track_id);
        return RTSP_RESULT_ERROR;
    }
    const RtspTrackTransport *track = &transport->tracks[track_id];
    if (!track->configured || size == 0 || size > 65535U) {
        LOG_DEBUG("Failed to submit RTP/RTCP packet: track not negotiated or packet size invalid track=%d bytes=%zu", track_id, size);
        return RTSP_RESULT_ERROR;
    }

    int endpoint = is_rtcp ? track->peer.rtcp : track->peer.rtp;
    if (transport->mode == RTP_OVER_UDP) {
        socket_t fd = is_rtcp ? track->rtcp_socket : track->rtp_socket;
        if (size > 65507U) {
            LOG_DEBUG("Failed to submit RTP/RTCP packet over UDP: payload exceeds UDP limit track=%d bytes=%zu", track_id, size);
            return RTSP_RESULT_ERROR;
        }
        return sendUDP(fd, packet, size, transport->peer_ip, endpoint, 0);
    }

    /* 交织头与负载整包入队，避免控制响应插入同一个交织帧。 */
    unsigned char small[1500];
    size_t framed_size = 4 + size;
    unsigned char *framed = framed_size <= sizeof(small) ? small : malloc(framed_size);
    if (framed == NULL) {
        LOG_ERROR("Failed to allocate TCP interleaved frame buffer track=%d bytes=%zu", track_id, framed_size);
        return RTSP_RESULT_ERROR;
    }
    framed[0] = '$';
    framed[1] = (unsigned char)endpoint;
    framed[2] = (unsigned char)(size >> 8);
    framed[3] = (unsigned char)size;
    memcpy(framed + 4, packet, size);
    int result = sendWithTimeout(transport->control, (const char *)framed, framed_size, 0);
    if (framed != small) free(framed);
    return result;
}
