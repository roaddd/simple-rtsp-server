/**
 * @file session.c
 * @brief 注册媒体流、客户端会话与媒体分发。
 *
 * 流路径只用于 RTSP 路由，不参与文件查找；注册表锁先于流锁，媒体提交路径不等待网络。
 */
#include "session.h"
#include "socket_outbox.h"

#include "rtcp_feedback.h"
#include "logger.h"

#define SESSION_DEBUG
#define RTCP_SR_INTERVAL_MS 5000
static mthread_t event_thd;
static int io_ready;

static RtspStream *streams[STREAM_MAX]; /* 注册媒体流列表。 */
static mthread_mutex_t stream_registry_lock;
/* 锁顺序为注册表锁、流锁；持锁期间不得等待套接字就绪。 */

static int sum_client = 0; // Record how many clients are currently connecting to the server in total
static mthread_mutex_t mut_clientcount;
static uint32_t generateSsrc(socket_t seed_fd, const void *seed_ptr){
    static uint32_t ssrc_counter = 0x13572468;
    uintptr_t ptr_value;
    uint64_t time_seed;
    uint32_t ssrc = 0;

#if defined(__linux__) || defined(__linux)
    FILE *fp = fopen("/dev/urandom", "rb");
    if(fp != NULL){
        if(fread(&ssrc, sizeof(ssrc), 1, fp) != 1){
            ssrc = 0;
        }
        fclose(fp);
    }
#endif

    ptr_value = (uintptr_t)seed_ptr;
    time_seed = getTimeMs();
    if(ssrc == 0){
        ssrc = (uint32_t)(time_seed ^ (time_seed >> 32));
    }
    ssrc ^= (uint32_t)seed_fd;
    ssrc ^= (uint32_t)ptr_value;
    ssrc ^= (uint32_t)(ptr_value >> 32);
    ssrc ^= ssrc_counter;
    ssrc_counter += 0x9E3779B9U;

    /* Final xorshift mix so nearby seeds still spread across the 32-bit space. */
    ssrc ^= ssrc << 13;
    ssrc ^= ssrc >> 17;
    ssrc ^= ssrc << 5;
    if(ssrc == 0){
        ssrc = 0x01020304U ^ ssrc_counter;
    }
    return ssrc;
}
static int sendRtcpSenderReport(struct clientinfo_st *clientinfo, struct RtcpSenderContext *rtcp_ctx, struct RtpPacket *rtp_packet, socket_t rtcp_fd, int rtcp_channel, int client_rtcp_port){
    uint8_t rtcp_packet_buffer[28];
    struct rtp_tcp_header tcp_header;
    uint32_t value32;
    int ret;

    if(clientinfo == NULL || rtcp_ctx == NULL || rtp_packet == NULL){
        return -1;
    }
    if(rtcp_ctx->last_ntp_timestamp == 0){
        return 0;
    }

    /* RTCP Sender Report（RFC 3550 6.4.1），当前 RC=0、无 report block：
     *  bit 0               8              16                              32
     *      +---------------+---------------+-------------------------------+
     *  +0  |V=2|P=0| RC=0  | PT=200 (SR)   | length=6 (32-bit words - 1)   |
     *      +---------------+---------------+-------------------------------+
     *  +4  | sender SSRC                                                   |
     *  +8  | NTP timestamp: seconds                                        |
     *  +12 | NTP timestamp: fractional seconds                             |
     *  +16 | RTP timestamp                                                  |
     *  +20 | sender's packet count                                          |
     *  +24 | sender's octet count                                           |
     *      +---------------------------------------------------------------+
     * length=6 对应整个 28 字节 SR；octet count 不包含 RTP 头。
     */
    memset(rtcp_packet_buffer, 0, sizeof(rtcp_packet_buffer));
    rtcp_packet_buffer[0] = (RTP_VESION << 6);
    rtcp_packet_buffer[1] = 200;
    rtcp_packet_buffer[2] = 0;
    rtcp_packet_buffer[3] = 6;

    value32 = htonl(rtp_packet->rtpHeader.ssrc);
    memcpy(rtcp_packet_buffer + 4, &value32, sizeof(value32));
    value32 = htonl((uint32_t)(rtcp_ctx->last_ntp_timestamp >> 32));
    memcpy(rtcp_packet_buffer + 8, &value32, sizeof(value32));
    value32 = htonl((uint32_t)(rtcp_ctx->last_ntp_timestamp & 0xffffffffULL));
    memcpy(rtcp_packet_buffer + 12, &value32, sizeof(value32));
    value32 = htonl(rtcp_ctx->last_rtp_timestamp);
    memcpy(rtcp_packet_buffer + 16, &value32, sizeof(value32));
    value32 = htonl(rtcp_ctx->packet_count);
    memcpy(rtcp_packet_buffer + 20, &value32, sizeof(value32));
    value32 = htonl(rtcp_ctx->octet_count);
    memcpy(rtcp_packet_buffer + 24, &value32, sizeof(value32));

    if(clientinfo->transport == RTP_OVER_TCP){
        if(clientinfo->sd == INVALID_SOCKET || rtcp_channel < 0){
            return -1;
        }
        tcp_header.magic = '$';
        tcp_header.channel = (uint8_t)rtcp_channel;
        tcp_header.rtp_len16 = htons((uint16_t)sizeof(rtcp_packet_buffer));
        ret = sendWithTimeout(clientinfo->sd, (const char *)&tcp_header, sizeof(tcp_header), 0);
        if(ret <= 0){
            return -1;
        }
        ret = sendWithTimeout(clientinfo->sd, (const char *)rtcp_packet_buffer, sizeof(rtcp_packet_buffer), 0);
        if(ret <= 0){
            return -1;
        }
        return ret;
    }
    if(rtcp_fd == INVALID_SOCKET || client_rtcp_port < 0){
        return -1;
    }
    return sendUDP(rtcp_fd, (const char *)rtcp_packet_buffer, sizeof(rtcp_packet_buffer), clientinfo->client_ip, client_rtcp_port, 0);
}
static int maybeSendRtcpSenderReport(struct clientinfo_st *clientinfo, int media_type, struct RtpPacket *rtp_packet, struct RtcpPacketInfo *rtcp_info){
    struct RtcpSenderContext *rtcp_ctx;
    socket_t rtcp_fd;
    int rtcp_channel;
    int client_rtcp_port;

    if(clientinfo == NULL || rtp_packet == NULL || rtcp_info == NULL){
        return -1;
    }

    if(media_type == VIDEO){
        rtcp_ctx = &clientinfo->rtcp_video;
        rtcp_fd = clientinfo->udp_sd_rtcp;
        rtcp_channel = clientinfo->sig_1;
        client_rtcp_port = clientinfo->client_rtcp_port;
    }
    else{
        rtcp_ctx = &clientinfo->rtcp_audio;
        rtcp_fd = clientinfo->udp_sd_rtcp_1;
        rtcp_channel = clientinfo->sig_3;
        client_rtcp_port = clientinfo->client_rtcp_port_1;
    }

    rtcp_ctx->packet_count += rtcp_info->packet_count;
    rtcp_ctx->octet_count += rtcp_info->octet_count;
    rtcp_ctx->last_rtp_timestamp = rtcp_info->rtp_timestamp;
    rtcp_ctx->last_ntp_timestamp = rtcp_info->ntp_timestamp;

    if(rtcp_ctx->last_sr_time_ms != 0 && (rtcp_info->wallclock_ms - rtcp_ctx->last_sr_time_ms) < RTCP_SR_INTERVAL_MS){
        return 0;
    }
    if(sendRtcpSenderReport(clientinfo, rtcp_ctx, rtp_packet, rtcp_fd, rtcp_channel, client_rtcp_port) < 0){
        return -1;
    }
    rtcp_ctx->last_sr_time_ms = rtcp_info->wallclock_ms;
    return 0;
}
/**
 * @brief 注册客户端的控制及媒体套接字。
 * @note 调用者持有派发锁。仅保存注册成功的事件，便于失败时统一回滚。
 */
static int eventAdd(int events, struct clientinfo_st *client) {
    const struct {
        socket_t fd;
        int type;
        int mask;
    } sources[] = {
        {client->sd, FD_TYPE_TCP, events | EVENT_IN},
        {client->udp_sd_rtp, FD_TYPE_UDP_RTP, events},
        {client->udp_sd_rtcp, FD_TYPE_UDP_RTCP, EVENT_IN},
        {client->udp_sd_rtp_1, FD_TYPE_UDP_RTP, events},
        {client->udp_sd_rtcp_1, FD_TYPE_UDP_RTCP, EVENT_IN},
    };
    client->events = sources[0].mask;
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); ++i) {
        if (sources[i].fd == INVALID_SOCKET) {
            continue;
        }
        event_data_ptr_t *event_data = calloc(1, sizeof(*event_data));
        if (event_data == NULL) {
            return -1;
        }
        event_data->user_data = client;
        event_data->fd = sources[i].fd;
        event_data->fd_type = sources[i].type;
        if (addEvent(sources[i].mask, event_data) < 0) {
            free(event_data);
            return -1;
        }
        client->event_data[i] = event_data;
        if (i == 0) {
            socketOutboxSetOwner(client->sd, event_data);
        }
    }
    return 0;
}
// handle client heartbeat(rtsp) or TEARDOWN or RTCP(Just care about TCP's RTCP and UDP's direct dropout)
// TCP data must be processed, otherwise it will block the other end. UDP does not have this problem
/**
 * RTP-over-TCP 模式下，客户端会把控制/RTCP走同一条 TCP。
 * 不读，TCP 接收缓冲会堆满，最终两端阻塞。UDP 没这个“流式背压阻塞”问题，丢包就丢，不会把连接卡死。
 */
static int charEqIgnoreCase(char a, char b){
    if(a >= 'A' && a <= 'Z'){
        a = (char)(a - 'A' + 'a');
    }
    if(b >= 'A' && b <= 'Z'){
        b = (char)(b - 'A' + 'a');
    }
    return a == b;
}
static int startsWithIgnoreCase(const char *s, int s_len, const char *prefix){
    int i = 0;
    int prefix_len = (int)strlen(prefix);
    if(s == NULL || prefix == NULL || s_len < prefix_len){
        return 0;
    }
    for(i = 0; i < prefix_len; i++){
        if(!charEqIgnoreCase(s[i], prefix[i])){
            return 0;
        }
    }
    return 1;
}

/**
 * @description: header 结束检测，返回 header 结束位置（即 body 开始位置），如果没有找到 header 结束标志，则返回 -1
 * @param {char} *buffer
 * @param {int} len
 * @return {*}
 */
static int findRtspHeaderEnd(const char *buffer, int len){
    int i;
    if(buffer == NULL || len <= 0){
        return -1;
    }
    /*
     * RTSP 请求行和各 header 行以 CRLF 结尾；最后一条 header 后的空行
     * 形成连续的 "\r\n\r\n"，表示头部结束：
     *   Request-Line\r\nHeader: value\r\n\r\n[body]
     * 按显式 len 逐字节扫描，避免依赖 TCP 缓存末尾的 '\0'；
     * i + 3 < len 保证比较四个字节时不越界。
     */
    for(i = 0; i + 3 < len; i++){
        if(buffer[i] == '\r' && buffer[i + 1] == '\n' && buffer[i + 2] == '\r' && buffer[i + 3] == '\n'){
            // 返回分隔符之后的偏移：无 body 时等于消息长度，有 body 时是 body 起点。
            return i + 4;
        }
    }
    // 兼容仅用 LF 换行的请求：空行对应 "\n\n"，其后同样是 body 起点。
    for(i = 0; i + 1 < len; i++){
        if(buffer[i] == '\n' && buffer[i + 1] == '\n'){
            return i + 2;
        }
    }
    // 尚未收到完整空行，调用方保留缓存并等待下一次 TCP 数据到达。
    return -1;
}

/**
 * @description: 获取 RTSP 消息的 Content-Length,确保 body 收全再处理
 * @param {char} *buffer
 * @param {int} header_len
 * @return {*}
 */
static int getRtspContentLength(const char *buffer, int header_len){
    int i = 0;
    if(buffer == NULL || header_len <= 0){
        return 0;
    }
    while(i < header_len){
        int line_start = i;
        int line_end = i;
        while(line_end < header_len && buffer[line_end] != '\n'){
            line_end++;
        }
        if(line_end > line_start){
            int line_len = line_end - line_start;
            if(line_len > 0 && buffer[line_end - 1] == '\r'){
                line_len--;
            }
            if(startsWithIgnoreCase(buffer + line_start, line_len, "Content-Length")){
                int colon = line_start;
                while(colon < line_start + line_len && buffer[colon] != ':'){
                    colon++;
                }
                if(colon < line_start + line_len && buffer[colon] == ':'){
                    int value = 0;
                    int pos = colon + 1;
                    while(pos < line_start + line_len && (buffer[pos] == ' ' || buffer[pos] == '\t')){
                        pos++;
                    }
                    while(pos < line_start + line_len && buffer[pos] >= '0' && buffer[pos] <= '9'){
                        value = value * 10 + (buffer[pos] - '0');
                        pos++;
                    }
                    return value;
                }
            }
        }
        i = (line_end < header_len) ? (line_end + 1) : header_len;
    }
    return 0;
}
static int handleCmd_400(char *result, int cseq){
    snprintf(result, 4096, "RTSP/1.0 400 Bad Request\r\n"
                           "CSeq: %d\r\n"
                           "\r\n", cseq);
    return 0;
}
static int handleCmd_405(char *result, int cseq){
    snprintf(result, 4096, "RTSP/1.0 405 Method Not Allowed\r\n"
                           "CSeq: %d\r\n"
                           "Allow: OPTIONS, GET_PARAMETER, SET_PARAMETER, PLAY, PAUSE, TEARDOWN\r\n"
                           "\r\n", cseq);
    return 0;
}

/**
 * @description: 分发 RTSP 控制命令
 * @param {char} *result
 * @param {rtsp_request_message_st} *request_message
 * @param {int} cseq
 * @param session_id 请求中的 RTSP 客户端会话标识。
 * @param {int} *need_close
 * @return {*}
 */
static int dispatchRtspControl(char *result, struct rtsp_request_message_st *request_message, int cseq, char *session_id, int *need_close){
    if(result == NULL || request_message == NULL || need_close == NULL){
        return -1;
    }
    *need_close = 0;
    /* TODO:连接后的命令都直接返回的200OK，不需要其它处理吗 */
    if(strcmp(request_message->method, "OPTIONS") == 0){
        return handleCmd_OPTIONS(result, cseq);
    }
    if(strcmp(request_message->method, "GET_PARAMETER") == 0 || strcmp(request_message->method, "SET_PARAMETER") == 0 || strcmp(request_message->method, "PLAY") == 0 || strcmp(request_message->method, "PAUSE") == 0){
        return handleCmd_General(result, cseq, session_id);
    }
    if(strcmp(request_message->method, "TEARDOWN") == 0){
        *need_close = 1;
        return handleCmd_General(result, cseq, session_id);
    }
    return handleCmd_405(result, cseq);
}

/* 将 PTS 转换为 RTP 时间戳 */
static uint32_t ptsUsToRtpTimestamp(uint64_t pts_us, uint32_t clock_rate)
{
    /* RTP timestamp 使用各编码自己的时钟，外部传入的 PTS 单位是微秒。 */
    return (uint32_t)((pts_us * (uint64_t)clock_rate) / 1000000ULL);
}

static int sendMediaFrameToClient(struct clientinfo_st *clientinfo, char *ptr, int ptr_len, int type, uint64_t pts_us);

/**
 * @description: 统一处理客户端 IO 可读事件
 * 1) TCP socket: RTSP 控制消息 + RTP/RTCP over TCP($ 交织帧)
 * 2) UDP RTCP socket: 接收并解析 RTCP 反馈（质量统计）
 * @param {event_data_ptr_t} *event_data
 * @return {*}
 */
static int handleClientIoData(event_data_ptr_t *event_data){
    struct clientinfo_st *clientinfo = (struct clientinfo_st *)event_data->user_data;
    int type = event_data->fd_type;
    socket_t fd = event_data->fd;
    int recv_len;
    int capacity;
    char buffer_send[4096];

    if(clientinfo == NULL){
        return -1;
    }
    // UDP 模式下，音频和视频使用不同的 RTCP socket；根据触发事件的 fd 完成媒体类型分流。
    // UDP RTCP 反馈通道：读取一个 RTCP datagram 并更新统计
    if(type == FD_TYPE_UDP_RTCP && (fd == clientinfo->udp_sd_rtcp || fd == clientinfo->udp_sd_rtcp_1)){
        char udp_buf[1600];
        char peer_ip[64] = {0}; /* TODO:改为rtsp-server的全局宏 */
        int peer_port = 0;
        recv_len = recvUDP(fd, udp_buf, sizeof(udp_buf), peer_ip, &peer_port, 0);
        if(recv_len > 0){
            if(fd == clientinfo->udp_sd_rtcp){
                // 视频 RTCP
                rtcpHandleUdp(clientinfo, 0, (const uint8_t *)udp_buf, recv_len);
            }
            else{
                // 音频 RTCP
                rtcpHandleUdp(clientinfo, 1, (const uint8_t *)udp_buf, recv_len);
            }
        }
        return 0;
    }
    if(fd != clientinfo->sd){
        return 0;
    }

    // TCP socket 同时承载 RTSP 控制消息和 interleaved 数据，先把新数据追加到客户端缓存尾部。
    // 缓存中可能只有半个消息，也可能一次包含多个完整消息，因此下面会循环拆包。
    if(clientinfo->len < 0 || clientinfo->len >= (int)sizeof(clientinfo->buffer)){
        return -1;
    }
    capacity = (int)sizeof(clientinfo->buffer) - clientinfo->pos - 1;
    if(capacity <= 0){
        return -1;
    }
    recv_len = recvWithTimeout(clientinfo->sd, clientinfo->buffer + clientinfo->pos, capacity, 0);
    if(recv_len <= 0){
        return -1;
    }
    clientinfo->len += recv_len;
    clientinfo->pos = clientinfo->len;
    clientinfo->buffer[clientinfo->len] = 0;

    while(clientinfo->len > 0){
        if(clientinfo->buffer[0] == '$'){ // interleaved RTP/RTCP over TCP
            int rtcp_len;
            int frame_len;
            uint8_t channel;
            // interleaved 帧头固定为 4 字节；不足时保留数据，等待下一次 socket 可读事件。
            if(clientinfo->len < 4){
                break;
            }
            // $ + channel + length(2B) + payload
            channel = (uint8_t)clientinfo->buffer[1];
            rtcp_len = ((unsigned char)clientinfo->buffer[2] << 8) | (unsigned char)clientinfo->buffer[3];
            frame_len = rtcp_len + 4;
            // TCP 可能发生分包，必须收到完整 payload 后才能交给 RTCP 处理逻辑。
            if(clientinfo->len < frame_len){
                break;
            }
            // 仅 RTCP channel 会映射到接收上下文；RTP channel 在该接收路径中会被忽略。
            // 交织通道里的 RTCP 反馈统计
            rtcpHandleInterleaved(clientinfo, channel, (const uint8_t *)(clientinfo->buffer + 4), rtcp_len);
            // 移除已处理的 interleaved 帧，继续检查缓存中是否还有粘连的数据。
            clientinfo->len -= frame_len;
            if(clientinfo->len > 0){
                memmove(clientinfo->buffer, clientinfo->buffer + frame_len, clientinfo->len);
            }
            clientinfo->pos = clientinfo->len;
            clientinfo->buffer[clientinfo->len] = 0;
            continue;
        }
        else{
            // 缓存首字节不是 '$'，按 RTSP 控制请求处理（如 GET_PARAMETER、TEARDOWN）。
            // TCP 可能只收到部分请求，先等齐 header 和 Content-Length 指定的 body，再解析并回复。
            struct rtsp_request_message_st request_message;
            int header_len = findRtspHeaderEnd(clientinfo->buffer, clientinfo->len);
            int body_len;
            int total_msg_len;
            int parse_used;
            int need_close = 0;
            char *CSeq;
            char *session_id;
            int cseq;

            // RTSP header 尚未完整到达时先保留缓存，等待后续数据。
            if(header_len < 0){
                break;
            }
            // 支持带 body 的 RTSP 控制请求（如 SET_PARAMETER）
            body_len = getRtspContentLength(clientinfo->buffer, header_len);
            total_msg_len = header_len + body_len;
            // Content-Length 指定的 body 可能跨多个 TCP 包到达。
            if(total_msg_len > clientinfo->len){
                break;
            }

            // 每次只解析并分发一条完整 RTSP 请求，响应发送后再处理缓存中的下一条请求。
            memset(&request_message, 0, sizeof(struct rtsp_request_message_st));
            parse_used = parseRtspRequest(clientinfo->buffer, total_msg_len, &request_message);
            if(parse_used < 0){
                return -1;
            }

            CSeq = findValueByKey(&request_message, "CSeq");
            cseq = (CSeq != NULL) ? atoi(CSeq) : 0;
            if(CSeq == NULL){
                handleCmd_400(buffer_send, cseq);
            }
            else{
                session_id = findValueByKey(&request_message, "Session");
                if(dispatchRtspControl(buffer_send, &request_message, cseq, session_id, &need_close) < 0){
                    return -1;
                }
            }

            if(sendWithTimeout(clientinfo->sd, (const char*)buffer_send, (int)strlen(buffer_send), 0) <= 0){
                return -1;
            }

            // 移除当前 RTSP 消息，保留其后可能粘连的 RTSP 或 interleaved 数据。
            clientinfo->len -= total_msg_len;
            if(clientinfo->len > 0){
                memmove(clientinfo->buffer, clientinfo->buffer + total_msg_len, clientinfo->len);
            }
            clientinfo->pos = clientinfo->len;
            clientinfo->buffer[clientinfo->len] = 0;

            if(need_close){
                mthread_mutex_lock(&clientinfo->stream->mut);
                clientinfo->playflag = 0;
                mthread_mutex_unlock(&clientinfo->stream->mut);
                /* 先禁止新媒体入队，再等待已入队的 TEARDOWN 回复发送完毕。 */
                socketOutboxCloseAfterDrain(clientinfo->sd);
                return 0;
            }
        }
    }
    return 0;
}
/**
 * @brief 处理客户端 TCP 可写事件。
 * @note 只刷新该连接的有界字节队列；不再取出整帧到事件线程栈上。
 */
static int sendQueuedMediaFromEvent(event_data_ptr_t *event_data) {
    if (event_data->fd_type != FD_TYPE_TCP) return 0;
    return socketOutboxFlush(event_data->fd);
}
static int eventDel(struct clientinfo_st *ev)
{
    if(ev == NULL){
        LOG_ERROR("[CLIENT_EVENT_DEL] clientinfo is null");
        return -1;
    }
    LOG_WARN("[CLIENT_EVENT_DEL] begin client name=%s client=%p stream=%p sd=%d udp_rtp=%d udp_rtcp=%d udp_rtp_1=%d udp_rtcp_1=%d",
             ev->stream->stream_path, ev, ev->stream, ev->sd, ev->udp_sd_rtp,
             ev->udp_sd_rtcp, ev->udp_sd_rtp_1, ev->udp_sd_rtcp_1);
    if(ev->sd == INVALID_SOCKET){
        LOG_WARN("[CLIENT_EVENT_DEL] skip invalid tcp sd client name=%s stream=%p", ev->stream->stream_path, ev->stream);
        return -1;
    }
    int result = 0;
    for(int i = 0; i < sizeof(ev->event_data) / sizeof(ev->event_data[0]); i++){
        if(ev->event_data[i] != NULL){
            LOG_WARN("[CLIENT_EVENT_DEL] del slot=%d event_data=%p fd=%d fd_type=%d events=0x%x user_data=%p client name=%s",
                     i, ev->event_data[i], ev->event_data[i]->fd, ev->event_data[i]->fd_type,
                     ev->event_data[i]->events, ev->event_data[i]->user_data, ev->stream->stream_path);
            if(delEvent(ev->event_data[i]) < 0){
                LOG_ERROR("[CLIENT_EVENT_DEL] del failed slot=%d event_data=%p client name=%s",
                          i, ev->event_data[i], ev->stream->stream_path);
                result = -1;
            }
        }
    }
    LOG_WARN("[CLIENT_EVENT_DEL] end client name=%s stream=%p", ev->stream->stream_path, ev->stream);
    return result;
}
static int delClient(event_data_ptr_t *event_data){
    if(event_data == NULL){
        LOG_ERROR("[CLIENT_DEL] event_data is null");
        return -1;
    }
    LOG_WARN("[CLIENT_DEL] begin event_data=%p fd=%d fd_type=%d events=0x%x user_data=%p",
             event_data, event_data->fd, event_data->fd_type, event_data->events, event_data->user_data);
    struct clientinfo_st *clientinfo = (struct clientinfo_st *)event_data->user_data;
    if(clientinfo == NULL || clientinfo->sd == INVALID_SOCKET){
        LOG_WARN("[CLIENT_DEL] invalid client event_data=%p client name=%s",
                 event_data, clientinfo ? clientinfo->stream->stream_path : "unknown");
        return -1;
    }
    LOG_WARN("[CLIENT_DEL] client found client name=%s stream=%p sd=%d stream_count=%d",
             clientinfo->stream->stream_path, clientinfo->stream, clientinfo->sd,
             clientinfo->stream ? clientinfo->stream->count : -1);
    if(eventDel(clientinfo) < 0){ // Delete all listening sockets(TCP/UDP)，下次epoll_wait就不会再触发这个客户的事件了
        LOG_ERROR("[CLIENT_DEL] eventDel failed client name=%s event_data=%p", clientinfo->stream->stream_path, event_data);
        return -1;
    }

#ifdef SESSION_DEBUG
    LOG_INFO("client:%d offline\n", clientinfo->sd);
#endif

    RtspStream *stream = clientinfo->stream;
    int count = 0;

    LOG_WARN("[CLIENT_DEL] clearClient begin client name=%s tcp socketfd=%d", stream->stream_path, clientinfo->sd);

    mthread_mutex_lock(&clientinfo->stream->mut);
    clearClient(clientinfo);
    stream->count--;
    count = stream->count;
    mthread_mutex_unlock(&clientinfo->stream->mut);

    LOG_WARN("[CLIENT_DEL] clearClient end client name=%s stream=%p stream_count=%d",
             stream->stream_path, stream, count);
    /*Change the total number of customer connections*/
    mthread_mutex_lock(&mut_clientcount);
    sum_client--;
#ifdef SESSION_DEBUG
    LOG_INFO("sum_client:%d\n", sum_client);
#endif
    mthread_mutex_unlock(&mut_clientcount);
    LOG_WARN("[CLIENT_DEL] end client name=%s stream=%p count=%d sum_client=%d",
             stream->stream_path, stream, count, sum_client);
    return 0;
}
/** @brief 查找流内可复用的客户端槽位，调用者持有流锁。 */
static struct clientinfo_st *findFreeClient(struct rtsp_stream *stream)
{
    for(int i = 0; i < CLIENTMAX; i++){
        if(stream->clientinfo[i].sd == INVALID_SOCKET){
            return &stream->clientinfo[i];
        }
    }
    return NULL;
}


/**
 * @brief 初始化媒体流注册表和传输公共资源。
 * @note 此时不创建事件线程；失败由上层启动流程直接报告。
 */
int moduleInit()
{
    if (socketInit() != 0) return -1;
    if (socketOutboxInit() != 0) { socketDestroy(); return -1; }
    memset(streams, 0, sizeof(streams));
    sum_client = 0;
    mthread_mutex_init(&stream_registry_lock, NULL);
    mthread_mutex_init(&mut_clientcount, NULL);
    return 0;
}
/**
 * @brief 建立事件环境并启动可等待的事件线程。
 * @note 成功后才记录 io_ready；线程创建失败则立即关闭本次事件环境。
 */
int startSessionIo(void)
{
    if (io_ready) return 0;
    if (createEvent() < 0) return -1;
    /* 设置事件回调函数 */
    setEventCallback(handleClientIoData, sendQueuedMediaFromEvent, delClient);

    /* 创建事件循环线程，此时还未添加任何事件 */
    int ret = mthread_create(&event_thd, NULL, startEventLoop, NULL);
    if(ret != 0){
        printf("startEventLoop mthread_create()\n");
        closeEvent();
        return -1;
    }
    io_ready = 1;
    return 0;
}
/**
 * @brief 等待事件派发结束并清理所有流的客户端。
 * @note 必须先终止握手，避免清理时仍有新客户端加入；先等待事件线程退出，再清理连接，最后销毁事件环境。
 */
void stopSessionIo(void)
{
    if (!io_ready) return;
    stopEventLoop();
    mthread_join(event_thd, NULL);
    /* 握手线程和事件线程均已退出，现在可以确定性地回收连接资源。 */
    mthread_mutex_lock(&stream_registry_lock);
    for (int i = 0; i < STREAM_MAX; ++i) {
        RtspStream *stream = streams[i];
        if (!stream) continue;
        mthread_mutex_lock(&stream->mut);
        for (int j = 0; j < CLIENTMAX; ++j) {
            if (stream->clientinfo[j].sd != INVALID_SOCKET) {
                eventDel(&stream->clientinfo[j]);
                clearClient(&stream->clientinfo[j]);
            }
        }
        stream->count = 0;
        mthread_mutex_unlock(&stream->mut);
    }
    sum_client = 0;
    mthread_mutex_unlock(&stream_registry_lock);
    closeEvent();
    io_ready = 0;
}
/**
 * @brief 销毁所有注册流和模块公共资源。
 * @note 停止事件循环后再释放流，保证回调不再引用待销毁的数据。
 */
void moduleDel()
{
    stopSessionIo();
    for (int i = 0; i < STREAM_MAX; ++i) {
        if (!streams[i]) continue;
        deleteStream(streams[i]);
    }
    mthread_mutex_destroy(&stream_registry_lock);
    mthread_mutex_destroy(&mut_clientcount);
    socketOutboxDestroy();
    socketDestroy();
    return;
}
int initClient(RtspStream *stream, struct clientinfo_st *clientinfo)
{
    if(stream == NULL || clientinfo == NULL){
        return -1;
    }
    clientinfo->sd = INVALID_SOCKET;
    clientinfo->udp_sd_rtp = INVALID_SOCKET;
    clientinfo->udp_sd_rtcp = INVALID_SOCKET;
    clientinfo->udp_sd_rtp_1 = INVALID_SOCKET;
    clientinfo->udp_sd_rtcp_1 = INVALID_SOCKET;
    for(int i = 0; i < sizeof(clientinfo->event_data) / sizeof(clientinfo->event_data[0]); i++){
        clientinfo->event_data[i] = NULL;
    }
    memset(clientinfo->client_ip, 0, sizeof(clientinfo->client_ip));
    clientinfo->client_rtp_port = -1;
    clientinfo->client_rtcp_port = -1;
    clientinfo->client_rtp_port_1 = -1;
    clientinfo->client_rtcp_port_1 = -1;
    clientinfo->transport = -1;
    clientinfo->sig_0 = -1;
    clientinfo->sig_1 = -1;
    clientinfo->sig_2 = -1;
    clientinfo->sig_3 = -1;
    clientinfo->playflag = -1;

    clientinfo->send_call_back = NULL;
    clientinfo->events = -1;
    clientinfo->stream = stream;

    clientinfo->rtp_packet = NULL;
    clientinfo->rtp_packet_1 = NULL;
    clientinfo->tcp_header = NULL;
    rtpPacerInit(&clientinfo->video_pacer);
    memset(&clientinfo->rtcp_video, 0, sizeof(clientinfo->rtcp_video));
    memset(&clientinfo->rtcp_audio, 0, sizeof(clientinfo->rtcp_audio));
    memset(&clientinfo->rtcp_rx_video, 0, sizeof(clientinfo->rtcp_rx_video));
    memset(&clientinfo->rtcp_rx_audio, 0, sizeof(clientinfo->rtcp_rx_audio));

    memset(clientinfo->buffer, 0, sizeof(clientinfo->buffer));
    clientinfo->len = 0;
    clientinfo->pos = 0;
    return 0;
}
/**
 * @brief 释放客户端连接、打包缓冲与事件引用。
 * @note 调用者保证事件派发已停止或持有派发锁；事件对象交由事件层延迟回收，避免当前批次继续访问已释放内存。
 */
int clearClient(struct clientinfo_st *clientinfo)
{
    if(clientinfo == NULL){
        LOG_ERROR("[CLIENT_CLEAR] clientinfo is null");
        return -1;
    }
    if (clientinfo->sd == INVALID_SOCKET && !clientinfo->rtp_packet &&
        !clientinfo->rtp_packet_1)
        return 0;
    LOG_WARN("[CLIENT_CLEAR] begin client name=%s stream=%p sd=%d udp_rtp=%d udp_rtcp=%d udp_rtp_1=%d udp_rtcp_1=%d",
             clientinfo->stream->stream_path, clientinfo->stream, clientinfo->sd, clientinfo->udp_sd_rtp,
             clientinfo->udp_sd_rtcp, clientinfo->udp_sd_rtp_1, clientinfo->udp_sd_rtcp_1);
    if(clientinfo->sd != INVALID_SOCKET){
        LOG_INFO("[CLIENT_CLEAR] close tcp fd=%d client name=%s", clientinfo->sd, clientinfo->stream->stream_path);
        closeSocket(clientinfo->sd);
        clientinfo->sd = INVALID_SOCKET;
    }
    if(clientinfo->udp_sd_rtp != INVALID_SOCKET){
        LOG_INFO("[CLIENT_CLEAR] close video_rtp fd=%d client name=%s", clientinfo->udp_sd_rtp, clientinfo->stream->stream_path);
        closeSocket(clientinfo->udp_sd_rtp);
        clientinfo->udp_sd_rtp = INVALID_SOCKET;
    }
    if(clientinfo->udp_sd_rtcp != INVALID_SOCKET){
        LOG_INFO("[CLIENT_CLEAR] close video_rtcp fd=%d client name=%s", clientinfo->udp_sd_rtcp, clientinfo->stream->stream_path);
        closeSocket(clientinfo->udp_sd_rtcp);
        clientinfo->udp_sd_rtcp = INVALID_SOCKET;
    }
    if(clientinfo->udp_sd_rtp_1 != INVALID_SOCKET){
        LOG_INFO("[CLIENT_CLEAR] close audio_rtp fd=%d client name=%s", clientinfo->udp_sd_rtp_1, clientinfo->stream->stream_path);
        closeSocket(clientinfo->udp_sd_rtp_1);
        clientinfo->udp_sd_rtp_1 = INVALID_SOCKET;
    }
    if(clientinfo->udp_sd_rtcp_1 != INVALID_SOCKET){
        LOG_INFO("[CLIENT_CLEAR] close audio_rtcp fd=%d client name=%s", clientinfo->udp_sd_rtcp_1, clientinfo->stream->stream_path);
        closeSocket(clientinfo->udp_sd_rtcp_1);
        clientinfo->udp_sd_rtcp_1 = INVALID_SOCKET;
    }
    for(int i = 0; i < sizeof(clientinfo->event_data) / sizeof(clientinfo->event_data[0]); i++){
        if(clientinfo->event_data[i] != NULL){
            LOG_WARN("[CLIENT_CLEAR] free event slot=%d event_data=%p fd=%d fd_type=%d events=0x%x user_data=%p client name=%s",
                     i, clientinfo->event_data[i], clientinfo->event_data[i]->fd,
                     clientinfo->event_data[i]->fd_type, clientinfo->event_data[i]->events,
                     clientinfo->event_data[i]->user_data, clientinfo->stream->stream_path);
            /* event loop 可能仍在处理本轮事件快照，event_data 交给 event 层延迟释放。 */
            retireEventData(clientinfo->event_data[i]);
            clientinfo->event_data[i] = NULL;
        }
    }
    LOG_WARN("[CLIENT_CLEAR] reset client fields client name=%s stream=%p", clientinfo->stream->stream_path, clientinfo->stream);
    memset(clientinfo->client_ip, 0, sizeof(clientinfo->client_ip));
    clientinfo->client_rtp_port = -1;
    clientinfo->client_rtcp_port = -1;
    clientinfo->client_rtp_port_1 = -1;
    clientinfo->client_rtcp_port_1 = -1;
    clientinfo->transport = -1;
    clientinfo->sig_0 = -1;
    clientinfo->sig_1 = -1;
    clientinfo->sig_2 = -1;
    clientinfo->sig_3 = -1;
    clientinfo->playflag = -1;

    clientinfo->send_call_back = NULL;
    clientinfo->events = -1;
    // clientinfo->stream=NULL;

    if(clientinfo->rtp_packet != NULL){
        free(clientinfo->rtp_packet);
        clientinfo->rtp_packet = NULL;
    }
    if(clientinfo->rtp_packet_1 != NULL){
        free(clientinfo->rtp_packet_1);
        clientinfo->rtp_packet_1 = NULL;
    }
    if(clientinfo->tcp_header != NULL){
        free(clientinfo->tcp_header);
        clientinfo->tcp_header = NULL;
    }
    memset(&clientinfo->rtcp_video, 0, sizeof(clientinfo->rtcp_video));
    memset(&clientinfo->rtcp_audio, 0, sizeof(clientinfo->rtcp_audio));
    memset(&clientinfo->rtcp_rx_video, 0, sizeof(clientinfo->rtcp_rx_video));
    memset(&clientinfo->rtcp_rx_audio, 0, sizeof(clientinfo->rtcp_rx_audio));

    memset(clientinfo->buffer, 0, sizeof(clientinfo->buffer));
    clientinfo->len = 0;
    clientinfo->pos = 0;

    return 0;
}
/**
 * @brief 为完成 PLAY 的观看端建立 RTP 状态与传输队列。
 * @note TCP 控制及交织媒体统一经过非阻塞队列；UDP 套接字也设为非阻塞，不再分配旧版固定整帧环形队列。
 */
int createClient(struct clientinfo_st *clientinfo,
    socket_t client_sock_fd, int sig_0, int sig_1, int sig_2, int sig_3, int ture_of_tcp, /*tcp*/
    socket_t server_rtp_fd, socket_t server_rtcp_fd, socket_t server_rtp_fd_1, socket_t server_rtcp_fd_1, char *client_ip, int client_rtp_port, int client_rtcp_port, int client_rtp_port_1, int client_rtcp_port_1 /*udp*/
    )
{
    uint32_t video_ssrc;
    uint32_t audio_ssrc;

    if((clientinfo == NULL) || (client_sock_fd == INVALID_SOCKET)){
        return -1;
    }

    /* 在接管套接字前准备缓冲，失败时仍由握手线程关闭连接。 */
    struct RtpPacket *video_packet = malloc(VIDEO_DATA_MAX_SIZE);
    struct RtpPacket *audio_packet = malloc(VIDEO_DATA_MAX_SIZE);
    struct rtp_tcp_header *tcp_header = malloc(sizeof(*tcp_header));
    if (video_packet == NULL || audio_packet == NULL || tcp_header == NULL ||
        socketOutboxAttach(client_sock_fd) < 0) {
        free(video_packet);
        free(audio_packet);
        free(tcp_header);
        return -1;
    }

    clientinfo->sd = client_sock_fd;
    if(ture_of_tcp == 1){
        clientinfo->transport = RTP_OVER_TCP;
        clientinfo->sig_0 = sig_0;
        clientinfo->sig_1 = sig_1;
        clientinfo->sig_2 = sig_2;
        clientinfo->sig_3 = sig_3;
    }
    else{
        clientinfo->transport = RTP_OVER_UDP;
        memset(clientinfo->client_ip, 0, sizeof(clientinfo->client_ip));
        memcpy(clientinfo->client_ip, client_ip, strlen(client_ip));
        clientinfo->udp_sd_rtp = server_rtp_fd;
        clientinfo->udp_sd_rtcp = server_rtcp_fd;
        clientinfo->udp_sd_rtp_1 = server_rtp_fd_1;
        clientinfo->udp_sd_rtcp_1 = server_rtcp_fd_1;
        clientinfo->client_rtp_port = client_rtp_port;
        clientinfo->client_rtcp_port = client_rtcp_port;
        clientinfo->client_rtp_port_1 = client_rtp_port_1;
        clientinfo->client_rtcp_port_1 = client_rtcp_port_1;
    }
    // video
    clientinfo->rtp_packet = video_packet;
    video_ssrc = generateSsrc(client_sock_fd, clientinfo);
    rtpHeaderInit(clientinfo->rtp_packet, 0, 0, 0, RTP_VESION, RTP_PAYLOAD_TYPE_H26X, 0, 0, 0, video_ssrc);
    // audio
    clientinfo->rtp_packet_1 = audio_packet;
    audio_ssrc = generateSsrc(client_sock_fd, clientinfo->stream);
    if(audio_ssrc == video_ssrc){
        audio_ssrc ^= 0x5A5A5A5AU;
        if(audio_ssrc == 0){
            audio_ssrc = 0x2468ACE1U;
        }
    }
    rtpHeaderInit(clientinfo->rtp_packet_1, 0, 0, 0, RTP_VESION, getStreamAudioType(clientinfo->stream) == AUDIO_AAC ? RTP_PAYLOAD_TYPE_AAC : RTP_PAYLOAD_TYPE_PCMA, 0, 0, 0, audio_ssrc);

    clientinfo->tcp_header = tcp_header;
    rtpPacerSetRate(&clientinfo->video_pacer,
                    clientinfo->stream->video_pacer_mode == RTSP_VIDEO_PACER_ENABLED ?
                        clientinfo->stream->video_pacing_rate_bps :
                        0);

    socket_t udp[] = {server_rtp_fd, server_rtcp_fd, server_rtp_fd_1, server_rtcp_fd_1};
    for (size_t i = 0; i < sizeof(udp) / sizeof(udp[0]); ++i)
        if (udp[i] != INVALID_SOCKET) setNonBlock(udp[i]);

    clientinfo->playflag = 1;
    return 0;
}
static int sendMediaFrameToClient(struct clientinfo_st *clientinfo, char *ptr, int ptr_len, int type, uint64_t pts_us){
    int ret = 0;
    struct RtcpPacketInfo rtcp_info;
    enum VIDEO_e video_type = getStreamVideoType(clientinfo->stream);
    int sample_rate;
    int channels;
    int profile;
    ret = getStreamAudioInfo(clientinfo->stream, &sample_rate, &channels, &profile);
    enum AUDIO_e audio_type = getStreamAudioType(clientinfo->stream);
    if(type == VIDEO){
        static uint64_t last_video_pts_us = 0;
        static uint32_t last_video_rtp_ts = 0;
        uint32_t video_rtp_ts = ptsUsToRtpTimestamp(pts_us, 90000);
        uint64_t delta_us = (last_video_pts_us > 0 && pts_us >= last_video_pts_us) ? (pts_us - last_video_pts_us) : 0;
        uint32_t rtp_delta = (last_video_pts_us > 0) ? (uint32_t)(video_rtp_ts - last_video_rtp_ts) : 0;

        LOG_INFO("[RTSP_TS] video pts_us=%llu delta_us=%llu rtp_ts=%u rtp_delta=%u size=%d client=%p",
                 (unsigned long long)pts_us,
                 (unsigned long long)delta_us,
                 video_rtp_ts,
                 rtp_delta,
                 ptr_len,
                 (void *)clientinfo);
        last_video_pts_us = pts_us;
        last_video_rtp_ts = video_rtp_ts;
        memset(&rtcp_info, 0, sizeof(rtcp_info));
        if(clientinfo->udp_sd_rtp != INVALID_SOCKET){ // udp
            switch(video_type){
                case VIDEO_H264:
                    ret = rtpSendH264Frame(clientinfo->udp_sd_rtp, NULL, clientinfo->rtp_packet, (uint8_t *)ptr, (uint32_t)ptr_len, video_rtp_ts, -1, clientinfo->client_ip, clientinfo->client_rtp_port, &rtcp_info, &clientinfo->video_pacer);
                    break;
                case VIDEO_H265:
                    ret = rtpSendH265Frame(clientinfo->udp_sd_rtp, NULL, clientinfo->rtp_packet, (uint8_t *)ptr, (uint32_t)ptr_len, video_rtp_ts, -1, clientinfo->client_ip, clientinfo->client_rtp_port, &rtcp_info, &clientinfo->video_pacer);
                    break;
                default:
                    break;
            }
        }
        else{ // tcp
            switch(video_type){
                case VIDEO_H264:
                    ret = rtpSendH264Frame(clientinfo->sd, clientinfo->tcp_header, clientinfo->rtp_packet, (uint8_t *)ptr, (uint32_t)ptr_len, video_rtp_ts, clientinfo->sig_0, NULL, -1, &rtcp_info, &clientinfo->video_pacer);
                    break;
                case VIDEO_H265:
                    ret = rtpSendH265Frame(clientinfo->sd, clientinfo->tcp_header, clientinfo->rtp_packet, (uint8_t *)ptr, (uint32_t)ptr_len, video_rtp_ts, clientinfo->sig_0, NULL, -1, &rtcp_info, &clientinfo->video_pacer);
                    break;
                default:
                    break;
            }
        }
    }
    else if(type == AUDIO){
        memset(&rtcp_info, 0, sizeof(rtcp_info));
        if(clientinfo->udp_sd_rtp_1 != INVALID_SOCKET){ // udp
            switch(audio_type){
                case AUDIO_AAC:
                    ret = rtpSendAACFrame(clientinfo->udp_sd_rtp_1, NULL, clientinfo->rtp_packet_1, ptr, ptr_len, ptsUsToRtpTimestamp(pts_us, (uint32_t)sample_rate), channels, profile, -1, clientinfo->client_ip, clientinfo->client_rtp_port_1, &rtcp_info);
                    break;
                case AUDIO_PCMA:
                    ret = rtpSendPCMAFrame(clientinfo->udp_sd_rtp_1, NULL, clientinfo->rtp_packet_1, ptr, ptr_len, ptsUsToRtpTimestamp(pts_us, (uint32_t)sample_rate), channels, profile, -1, clientinfo->client_ip, clientinfo->client_rtp_port_1, &rtcp_info);
                    break;
                default:
                    break;
            }
        }
        else{ // tcp
            switch(audio_type){
                case AUDIO_AAC:
                    ret = rtpSendAACFrame(clientinfo->sd, clientinfo->tcp_header, clientinfo->rtp_packet_1, ptr, ptr_len, ptsUsToRtpTimestamp(pts_us, (uint32_t)sample_rate), channels, profile, clientinfo->sig_2, NULL, -1, &rtcp_info);
                    break;
                case AUDIO_PCMA:
                    ret = rtpSendPCMAFrame(clientinfo->sd, clientinfo->tcp_header, clientinfo->rtp_packet_1, ptr, ptr_len, ptsUsToRtpTimestamp(pts_us, (uint32_t)sample_rate), channels, profile, clientinfo->sig_2, NULL, -1, &rtcp_info);
                    break;
                default:
                    break;
            }
        }
    }
    else{
        return -1;
    }
    if(ret > 0){
        if(maybeSendRtcpSenderReport(clientinfo, type, type == VIDEO ? clientinfo->rtp_packet : clientinfo->rtp_packet_1, &rtcp_info) < 0){
            return -1;
        }
    }
    return ret;
}
/**
 * @brief 注册一个具有独占句柄的媒体流。
 * @note 路径只作为路由键；拒绝空路径、协议分隔符、重复路径和容量耗尽，并在发布到注册表前完成内存初始化。
 */
RtspStream *registerStream(const char *stream_path, RtspStreamPlayCallback callback, void *userdata) {
    if(stream_path == NULL || stream_path[0] == '\0' || stream_path[0] == '/' ||
       strlen(stream_path) >= 100 || strpbrk(stream_path, " \t\r\n?#")){
        return NULL;
    }
    int min_free_pos = STREAM_MAX;
    /* 重复流路径不共享裸指针，保证注册句柄只有一个明确所有者。 */
    mthread_mutex_lock(&stream_registry_lock);
    for(int i = 0; i < STREAM_MAX; i++){
        if(streams[i] == NULL){
            if(i < min_free_pos)
                min_free_pos = i;
            continue;
        }
        if(!strcmp(streams[i]->stream_path, stream_path)){
            mthread_mutex_unlock(&stream_registry_lock);
            return NULL;
        }
    }
    if (min_free_pos == STREAM_MAX) { mthread_mutex_unlock(&stream_registry_lock); return NULL; }
    RtspStream *stream;
    stream = calloc(1, sizeof(struct rtsp_stream));
    if (!stream) { mthread_mutex_unlock(&stream_registry_lock); return NULL; }
    stream->audio_type = AUDIO_NONE;
    stream->video_type = VIDEO_NONE;

    stream->stream_path = malloc(strlen(stream_path) + 1);
    if (!stream->stream_path) { free(stream); mthread_mutex_unlock(&stream_registry_lock); return NULL; }
    memset(stream->stream_path, 0, strlen(stream_path) + 1);
    memcpy(stream->stream_path, stream_path, strlen(stream_path));
#ifdef SESSION_DEBUG
    printf("registerStream:%s\n", stream->stream_path);
#endif
    if (mthread_mutex_init(&stream->mut, NULL) != 0) {
        free(stream->stream_path);
        free(stream);
        mthread_mutex_unlock(&stream_registry_lock);
        return NULL;
    }
    if (mthread_cond_init(&stream->play_callbacks_idle) != 0) {
        mthread_mutex_destroy(&stream->mut);
        free(stream->stream_path);
        free(stream);
        mthread_mutex_unlock(&stream_registry_lock);
        return NULL;
    }
    stream->play_callback = callback;
    stream->play_userdata = userdata;

    streams[min_free_pos] = stream;
    stream->pos = min_free_pos;
    for(int j = 0; j < CLIENTMAX; j++){
        initClient(streams[min_free_pos], &streams[min_free_pos]->clientinfo[j]);
    }
    mthread_mutex_unlock(&stream_registry_lock);
    return stream;
}
/**
 * @brief 从注册表移除流并释放其全部客户端。
 * @note 外部删除先取得事件派发锁，随后按注册表锁、流锁的顺序回收对象。
 */
static int freeStream(RtspStream *stream){
    if(stream == NULL){
        return -1;
    }
    int client_num = 0;
    mthread_mutex_lock(&stream_registry_lock);
#ifdef SESSION_DEBUG
    printf("freeStream:%s\n", stream->stream_path);
#endif
    mthread_mutex_lock(&stream->mut);
    for(int i = 0; i < CLIENTMAX; i++){
        if(stream->clientinfo[i].sd != INVALID_SOCKET){
            client_num++;
            eventDel(&stream->clientinfo[i]);
        }
        clearClient(&stream->clientinfo[i]);
    }

    if(stream->stream_path){
        free(stream->stream_path);
        stream->stream_path = NULL;
    }
    mthread_mutex_unlock(&stream->mut);
    mthread_cond_destroy(&stream->play_callbacks_idle);
    mthread_mutex_destroy(&stream->mut);
    streams[stream->pos] = NULL;
    free(stream);
    mthread_mutex_unlock(&stream_registry_lock);

    mthread_mutex_lock(&mut_clientcount);
    sum_client -= client_num;
    int cnt = sum_client;
    mthread_mutex_unlock(&mut_clientcount);
#ifdef SESSION_DEBUG
    printf("sum_client:%d\n",cnt);
#endif
    return 0;
}
/**
 * @brief 在事件派发保护下删除指定媒体流。
 * @note 调用者须先停止该流的送帧；不得从持有派发锁的协议回调中再次调用。
 */
void deleteStream(RtspStream *stream){
    if(stream == NULL){
        return;
    }
    /* 先取消新通知并等待已开始的回调；等待时不持有注册表锁或派发锁。 */
    mthread_mutex_lock(&stream->mut);
    stream->play_callback = NULL;
    while (stream->play_callbacks_in_flight != 0) {
        mthread_cond_wait(&stream->play_callbacks_idle, &stream->mut);
    }
    mthread_mutex_unlock(&stream->mut);

    if (io_ready) lockEventDispatch();
    freeStream(stream);
    if (io_ready) unlockEventDispatch();
    return;
}
int addVideo(RtspStream *stream, enum VIDEO_e type){
    if(stream == NULL){
        return -1;
    }
    stream->video_type = type;
    return 0;
}

int addAudio(RtspStream *stream, enum AUDIO_e type, int profile, int sample_rate, int channels){
    if(stream == NULL){
        return -1;
    }
    stream->audio_type = type;
    stream->profile = profile;
    stream->sample_rate = sample_rate;
    stream->channels = channels;
    return 0;
}

/*
 * 设置媒体流的视频 RTP 包级 pacer。
 * 流保存开关和目标码率，每个客户端独立维护发送节奏。
 */
int setVideoPacer(RtspStream *stream, RtspVideoPacerMode mode, int pacing_rate_bps){
    int effective_rate_bps = 0;
    int i = 0;

    if(stream == NULL){
        LOG_ERROR("[rtspServer] setVideoPacer failed, stream is NULL");
        return -1;
    }
    if(mode != RTSP_VIDEO_PACER_DISABLED && mode != RTSP_VIDEO_PACER_ENABLED){
        LOG_ERROR("[rtspServer] setVideoPacer failed, invalid pacer mode");
        return -1;
    }
    if(mode == RTSP_VIDEO_PACER_ENABLED && pacing_rate_bps <= 0){
        LOG_ERROR("[rtspServer] setVideoPacer failed, invalid pacing rate");
        return -1;
    }

    effective_rate_bps = (mode == RTSP_VIDEO_PACER_ENABLED) ? pacing_rate_bps : 0;
    mthread_mutex_lock(&stream->mut);
    stream->video_pacer_mode = mode;
    stream->video_pacing_rate_bps = effective_rate_bps;
    for(i = 0; i < CLIENTMAX; i++){
        if(stream->clientinfo[i].sd != INVALID_SOCKET){
            /*
             * 每个客户端有独立 pacer 状态。运行期调整 stream 目标码率时，
             * 只同步目标码率，不共享发送时间，避免多个客户端互相影响。
             */
            rtpPacerSetRate(&stream->clientinfo[i].video_pacer, effective_rate_bps);
        }
    }
    mthread_mutex_unlock(&stream->mut);
    return 0;
}

/*
 * 获取指定媒体流的视频 RTP pacer 调试统计。
 * 只填充前 RTSP_VIDEO_PACER_STATS_MAX_CLIENTS 个活跃客户端，避免 shell 输出过长。
 */
int getVideoPacerStats(RtspStream *stream, RtspVideoPacerStats *stats){
    RtpPacerStats pacer_stats = {0};
    int i = 0;
    int reported = 0;

    if(stream == NULL || stats == NULL){
        LOG_ERROR("[rtspServer] getVideoPacerStats failed, stream=%p stats=%p",
                  (void *)stream,
                  (void *)stats);
        return -1;
    }

    memset(stats, 0, sizeof(*stats));
    mthread_mutex_lock(&stream->mut);
    stats->mode = stream->video_pacer_mode;
    stats->pacing_rate_bps = stream->video_pacing_rate_bps;
    stats->total_client_count = stream->count;
    for(i = 0; i < CLIENTMAX && reported < RTSP_VIDEO_PACER_STATS_MAX_CLIENTS; i++){
        if(stream->clientinfo[i].sd == INVALID_SOCKET){
            continue;
        }
        memset(&pacer_stats, 0, sizeof(pacer_stats));
        rtpPacerGetStats(&stream->clientinfo[i].video_pacer, &pacer_stats);
        stats->clients[reported].in_use = 1;
        snprintf(stats->clients[reported].client_ip,
                 sizeof(stats->clients[reported].client_ip),
                 "%s",
                 stream->clientinfo[i].client_ip);
        stats->clients[reported].client_rtp_port = stream->clientinfo[i].client_rtp_port;
        stats->clients[reported].transport = stream->clientinfo[i].transport;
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
    return 0;
}

/**
 * @brief 把完整编码视频帧分发到各观看端。
 * @note 流锁内只执行打包和有界复制，不等待套接字可写；单个客户端失败由事件循环独立清理。
 */
int sendVideoFrame(RtspStream *stream, const RtspMediaFrame *frame){
    /*
     * 上游传入完整编码帧。PTS 必须一直跟随到 RTP 打包阶段，
     * 确保同一帧拆出的所有 RTP 包使用同一个 timestamp。
     */
    if(stream == NULL || frame == NULL || frame->data == NULL || frame->data_len <= 0){
        return -1;
    }
    int ret = 0;
    mthread_mutex_lock(&stream->mut);
    for (int i = 0; i < CLIENTMAX; i++){
        if (stream->clientinfo[i].sd != INVALID_SOCKET && stream->clientinfo[i].playflag == 1){
            struct clientinfo_st *clientinfo = &stream->clientinfo[i];
            ret = sendMediaFrameToClient(clientinfo, (char *)frame->data, frame->data_len, VIDEO, frame->pts_us);
            if(ret <= 0){
                /* 单个观看端发送失败不影响同流其他观看端，事件循环负责清理。 */
            }
        }
    }
    mthread_mutex_unlock(&stream->mut);
    return 0;
}

/**
 * @brief 按输入 PTS 分发编码音频帧。
 * @note 音频 RTP 时钟使用轨道采样率；返回前不会保留上层帧缓冲指针。
 */
int sendAudioFrame(RtspStream *stream, const RtspMediaFrame *frame){
    /* 音频同样使用上游 PTS；sample_rate 决定 RTP 时钟频率。 */
    if(stream == NULL || frame == NULL || frame->data == NULL || frame->data_len <= 0){
        return -1;
    }
    int ret = 0;
    mthread_mutex_lock(&stream->mut);
    for (int i = 0; i < CLIENTMAX; i++){
        if (stream->clientinfo[i].sd != INVALID_SOCKET && stream->clientinfo[i].playflag == 1){
            struct clientinfo_st *clientinfo = &stream->clientinfo[i];
            ret = sendMediaFrameToClient(clientinfo, (char *)frame->data, frame->data_len, AUDIO, frame->pts_us);
            if(ret <= 0){
                /* 单个观看端发送失败不影响同流其他观看端，事件循环负责清理。 */
            }
        }
    }
    mthread_mutex_unlock(&stream->mut);
    return 0;
}
int getStreamAudioType(RtspStream *stream){
    if(stream == NULL){
        return AUDIO_NONE;
    }
    else{
        return stream->audio_type;
    }
    return AUDIO_NONE;
}
int getStreamAudioInfo(RtspStream *stream, int *sample_rate, int *channels, int *profile){
    if(stream == NULL){
        return -1;
    }
    else{
        *sample_rate = stream->sample_rate;
        *channels = stream->channels;
        *profile = stream->profile;
    }
    return 0;
}

int getStreamVideoType(RtspStream *stream){
    if(stream == NULL){
        return VIDEO_NONE;
    }
    else{
        return stream->video_type;
    }
    return VIDEO_NONE;
}
/**
 * @brief 查询 RTSP URL 对应的注册流是否存在。
 * @note 只精确比较 stream_path，不拼接媒体目录，也不探测文件系统。
 */
int streamIsRegistered(char* suffix){
    if(suffix == NULL || suffix[0] == '\0'){
        return 0;
    }
    /* 只查询显式注册的 RTSP 流路径，禁止隐式查找媒体文件。 */
    const char *stream_path = suffix;
    mthread_mutex_lock(&stream_registry_lock);
    for (int i = 0; i < STREAM_MAX; i++){
        if ((streams[i] == NULL) || (streams[i]->stream_path == NULL)){
            continue;
        }
        if (!strcmp(streams[i]->stream_path, stream_path)){
            mthread_mutex_unlock(&stream_registry_lock);
            return 1;
        }
    }
    mthread_mutex_unlock(&stream_registry_lock);
    return 0;
}
/**
 * @brief 根据注册流的轨道信息生成 SDP。
 * @note 在注册表锁内完成参数读取及 SDP 生成，避免解锁后访问已经被删除的流。
 */
int streamGenerateSDP(char *suffix, char *localIp, char *buffer, int buffer_len){
    if(suffix == NULL || suffix[0] == '\0'){
        return -1;
    }
    const char *stream_path = suffix;
    mthread_mutex_lock(&stream_registry_lock);
    for (int i = 0; i < STREAM_MAX; i++){
        if((streams[i] == NULL) || (streams[i]->stream_path == NULL)){
            continue;
        }
        if(!strcmp(streams[i]->stream_path, stream_path)){
                int result = generateSDPExt(localIp, buffer, buffer_len, streams[i]->video_type,
                                    streams[i]->audio_type, streams[i]->sample_rate, streams[i]->profile, streams[i]->channels);
                mthread_mutex_unlock(&stream_registry_lock);
                return result;
        }
    }
    mthread_mutex_unlock(&stream_registry_lock);
    return -1;
}

/**
 * @brief 将完成协商的观看端加入指定媒体流。
 * @note 成功接管后才通知调用方。回调在释放派发锁、注册表锁和流锁后执行。
 */
int addClient(char* suffix,
    socket_t client_sock_fd, int sig_0, int sig_1, int sig_2, int sig_3, int ture_of_tcp, /*tcp*/
    char *client_ip, int client_rtp_port, int client_rtcp_port, int client_rtp_port_1, int client_rtcp_port_1, /*client udp info*/
    socket_t server_udp_socket_rtp, socket_t server_udp_socket_rtcp, socket_t server_udp_socket_rtp_1, socket_t server_udp_socket_rtcp_1 /*udp socket*/
    )
{
    if(suffix == NULL || suffix[0] == '\0'){
        printf("addClient failed: empty suffix\n");
        return -1;
    }
#ifdef SESSION_DEBUG
    printf("suffix:%s, sig_0:%d, sig_1:%d, sig_2:%d, sig_3:%d, ture_of_tcp:%d, client_ip:%s, client_rtp_port:%d, client_rtcp_port:%d, client_rtp_port_1:%d, client_rtcp_port_1:%d, server_udp_socket_rtp:%d server_udp_socket_rtcp:%d server_udp_socket_rtp_1:%d,server_udp_socket_rtcp_1:%d\n",
           suffix, sig_0, sig_1, sig_2, sig_3, ture_of_tcp, client_ip, client_rtp_port, client_rtcp_port, client_rtp_port_1, client_rtcp_port_1, server_udp_socket_rtp, server_udp_socket_rtcp, server_udp_socket_rtp_1, server_udp_socket_rtcp_1);
#endif
    struct rtsp_stream *stream = NULL;
    RtspStreamPlayCallback callback = NULL;
    void *userdata = NULL;
    int result = -1;

    /* 成功设置事件并更新计数前，不允许 IO 线程读取或关闭此连接。 */
    lockEventDispatch();
    mthread_mutex_lock(&stream_registry_lock);
    for (int i = 0; i < STREAM_MAX; ++i) {
        if (streams[i] != NULL && strcmp(streams[i]->stream_path, suffix) == 0) {
            stream = streams[i];
            break;
        }
    }
    if (stream == NULL) {
        goto unlock_registry;
    }

    mthread_mutex_lock(&stream->mut);
    struct clientinfo_st *client = findFreeClient(stream);
    if (client == NULL) {
        LOG_WARN("RTSP 流已达到客户端上限：%s", suffix);
        goto unlock_stream;
    }
    if (createClient(client, client_sock_fd, sig_0, sig_1, sig_2, sig_3, ture_of_tcp,
                     server_udp_socket_rtp, server_udp_socket_rtcp, server_udp_socket_rtp_1,
                     server_udp_socket_rtcp_1, client_ip, client_rtp_port, client_rtcp_port,
                     client_rtp_port_1, client_rtcp_port_1) < 0) {
        LOG_ERROR("初始化 RTSP 客户端失败：%s", suffix);
        goto unlock_stream;
    }
    if (eventAdd(EVENT_ERR | EVENT_RDHUP | EVENT_HUP | EVENT_OUT, client) < 0) {
        LOG_ERROR("注册 RTSP 客户端事件失败：%s", suffix);
        eventDel(client);
        socketOutboxRemove(client->sd);
        /* 归还套接字所有权，由握手线程沿原失败路径关闭。 */
        client->sd = INVALID_SOCKET;
        client->udp_sd_rtp = INVALID_SOCKET;
        client->udp_sd_rtcp = INVALID_SOCKET;
        client->udp_sd_rtp_1 = INVALID_SOCKET;
        client->udp_sd_rtcp_1 = INVALID_SOCKET;
        clearClient(client);
        goto unlock_stream;
    }

    ++stream->count;
    mthread_mutex_lock(&mut_clientcount);
    ++sum_client;
    mthread_mutex_unlock(&mut_clientcount);

    callback = stream->play_callback;
    userdata = stream->play_userdata;
    if (callback != NULL) {
        /* 删除流须等待此回调结束才能释放句柄以及调用方上下文。 */
        ++stream->play_callbacks_in_flight;
    }
    result = 0;

unlock_stream:
    mthread_mutex_unlock(&stream->mut);
unlock_registry:
    mthread_mutex_unlock(&stream_registry_lock);
    unlockEventDispatch();

    if (callback != NULL) {
        callback(stream, userdata);
        mthread_mutex_lock(&stream->mut);
        if (--stream->play_callbacks_in_flight == 0) {
            mthread_cond_signal(&stream->play_callbacks_idle);
        }
        mthread_mutex_unlock(&stream->mut);
    }
    return result;
}
int getClientNum()
{
    int sum;
    mthread_mutex_lock(&mut_clientcount);
    sum = sum_client;
    mthread_mutex_unlock(&mut_clientcount);
    return sum;
}

int getStreamClientCount(RtspStream *stream)
{
    int count;
    if (stream == NULL) {
        return -1;
    }
    mthread_mutex_lock(&stream->mut);
    count = stream->count;
    mthread_mutex_unlock(&stream->mut);
    return count;
}
