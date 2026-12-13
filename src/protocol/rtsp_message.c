/**
 * @file rtsp_message.c
 * @brief 从有界 TCP 缓冲区拆出请求或交织帧，并生成 RTSP 响应。
 *
 * 控制连接可以连续携带两类消息。文本 RTSP 依靠头部空行和 Content-Length 划分，
 * 二进制交织帧依靠起始 '$' 和 4 字节交织头划分。拆包、解析和消费分别处理，
 * 调用方在处理完一条完整消息后才消费相应字节。
 */
#include "rtsp_message.h"
#include "platform/rtsp_result.h"
#include "logger.h"

#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>

/** @brief 比较一个有界的 ASCII 字段名，忽略大小写。 */
static int headerEquals(const char *value, size_t length, const char *name) {
    if (length != strlen(name)) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        unsigned char a = (unsigned char)value[i];
        unsigned char b = (unsigned char)name[i];
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return false;
    }
    return true;
}

/** @brief 读取有上限的非负十进制字段，并允许值前后的空白。 */
static int readNumber(const char *begin, const char *end, size_t limit, size_t *result) {
    while (begin < end && (*begin == ' ' || *begin == '\t')) ++begin;
    while (begin < end && (end[-1] == ' ' || end[-1] == '\t')) --end;
    if (begin == end) {
        LOG_DEBUG("Failed to parse RTSP numeric header field: value is empty");
        return RTSP_RESULT_ERROR;
    }

    size_t value = 0;
    while (begin < end) {
        unsigned int digit = (unsigned int)(*begin++ - '0');
        if (digit > 9 || digit > limit || value > (limit - digit) / 10) {
            LOG_DEBUG("Failed to parse RTSP numeric header field: invalid digit or value exceeds limit=%zu", limit);
            return RTSP_RESULT_ERROR;
        }
        value = value * 10 + digit;
    }
    *result = value;
    return RTSP_RESULT_OK;
}

/**
 * @brief 判定 RTSP TCP 控制连接的输入缓冲区中，首条请求或交织帧是否收齐。
 * @param input 由 recv 追加、尚未消费的 TCP 字节。函数只检查缓冲区开头。
 * @param frame 输出消息类型、头部和整条消息的长度。交织帧还会输出通道号。
 * @return RTSP_INPUT_READY 表示消息收齐，调用方可以使用 frame。
 *         RTSP_INPUT_INCOMPLETE 表示需要继续接收。
 *         RTSP_INPUT_MALFORMED 表示参数、格式或长度无效。
 * @details 同一 TCP 连接可交替收到 PLAY 等文本请求和以 $ 开头的二进制交织帧。
 *          文本请求收齐后交给 rtspRequestParse 解析。握手完成后的交织帧按
 *          SETUP 协商出的 RTCP 通道分发给对应轨道，握手阶段会拒绝交织帧。
 * @note 本函数保留缓冲区中的全部字节。调用方处理完首条消息后，用
 *       rtspInputConsume 移除它，再检查同次接收中可能紧随其后的下一条消息。
 */
int rtspInputPeek(const RtspInput *input, RtspWireFrame *frame) {
    if (input == NULL || frame == NULL) {
        LOG_ERROR("Failed to inspect RTSP input: input buffer or frame output is null");
        return RTSP_INPUT_MALFORMED;
    }
    const char *bytes = input->bytes;
    size_t used = input->used;
    if (used == 0) return RTSP_INPUT_INCOMPLETE;

    *frame = (RtspWireFrame){0};
    if (bytes[0] == '$') {
        /* 交织帧为 [$ 1 字节][通道号 1 字节][包体长度 2 字节，大端][RTP/RTCP 包体]。
         * 长度字段只计算包体。frame->size 还要加上 4 字节交织头。 */
        if (used < 4) return RTSP_INPUT_INCOMPLETE;
        frame->interleaved = 1;
        frame->channel = (uint8_t)bytes[1];
        frame->header_size = 4;
        frame->size = 4 + ((size_t)(uint8_t)bytes[2] << 8) + (uint8_t)bytes[3];
        if (frame->size > sizeof(input->bytes)) {
            LOG_DEBUG("Failed to parse RTSP interleaved frame: frame exceeds input buffer capacity bytes=%zu", frame->size);
            return RTSP_INPUT_MALFORMED;
        }
        return used >= frame->size ? RTSP_INPUT_READY : RTSP_INPUT_INCOMPLETE;
    }

    /* 文本请求为 [请求行][头部字段][空行][正文]。
     * 空行确定头部长度，Content-Length 确定正文长度。省略该字段时正文长度为 0。 */
    size_t line_offset = 0;
    size_t body_size = 0;
    int have_body_size = 0;
    while (line_offset < used) {
        const char *line = bytes + line_offset;
        const char *newline = memchr(line, '\n', used - line_offset);
        if (newline == NULL) break;
        const char *end = newline;
        if (end > line && end[-1] == '\r') --end;
        if (line == end) {
            /* 将结束空行计入头部，下一字节就是正文的起点。 */
            frame->header_size = (size_t)(newline + 1 - bytes);
            if (body_size > sizeof(input->bytes) - frame->header_size) {
                LOG_DEBUG("Failed to parse RTSP message: headers and body exceed input buffer capacity");
                return RTSP_INPUT_MALFORMED;
            }
            frame->size = frame->header_size + body_size;
            return used >= frame->size ? RTSP_INPUT_READY : RTSP_INPUT_INCOMPLETE;
        }
        if (line_offset != 0) {
            const char *colon = memchr(line, ':', (size_t)(end - line));
            if (colon && headerEquals(line, (size_t)(colon - line), "Content-Length")) {
                size_t length;
                /* 同名长度字段必须给出相同值，保证只确定一个正文边界。 */
                if (readNumber(colon + 1, end, sizeof(input->bytes), &length) < 0 ||
                    (have_body_size && length != body_size)) {
                    LOG_DEBUG("Failed to parse RTSP message: invalid or conflicting Content-Length");
                    return RTSP_INPUT_MALFORMED;
                }
                body_size = length;
                have_body_size = 1;
            }
        }
        line_offset = (size_t)(newline + 1 - bytes);
    }
    if (used < sizeof(input->bytes)) return RTSP_INPUT_INCOMPLETE;
    LOG_DEBUG("Failed to parse RTSP message: input buffer full before the end of headers");
    return RTSP_INPUT_MALFORMED;
}

/** @brief 消费已处理的完整消息，保留同一次 TCP 读取带来的后续字节。 */
void rtspInputConsume(RtspInput *input, const RtspWireFrame *frame) {
    if (input == NULL || frame == NULL) {
        LOG_ERROR("Failed to consume RTSP input: input buffer or frame is null");
        return;
    }
    input->used -= frame->size;
    memmove(input->bytes, input->bytes + frame->size, input->used);
}

/** @brief 切分一个已收齐的头部行，并去除行尾分隔符。 */
static char *splitLine(char *line) {
    char *newline = strchr(line, '\n');
    if (newline == NULL) return NULL;
    *newline = '\0';
    if (newline > line && newline[-1] == '\r') newline[-1] = '\0';
    return newline + 1;
}

/** @brief 分离请求行中的一个字段，返回下一个非空字段的起点。 */
static char *splitToken(char *token) {
    char *end = strpbrk(token, " \t");
    if (end == NULL || end == token) return NULL;
    *end++ = '\0';
    end += strspn(end, " \t");
    return *end != '\0' ? end : NULL;
}

/**
 * @brief 将完整 RTSP 文本消息的头部解析为就地字符串和字段索引。
 * @param input 保存已收齐消息的缓冲。
 * @param frame rtspInputPeek 返回的文本消息范围。
 * @param request 保存头部副本和索引，解析出的指针与该对象同寿命。
 * @return 文本头和 CSeq 合法时返回 0，格式无效时返回负值。
 */
int rtspRequestParse(const RtspInput *input, const RtspWireFrame *frame, RtspRequest *request) {
    if (request == NULL) {
        LOG_ERROR("Failed to parse RTSP request: request output is null");
        return RTSP_RESULT_ERROR;
    }
    request->header_count = 0;
    request->cseq = 0;
    if (input == NULL || frame == NULL) {
        LOG_ERROR("Failed to parse RTSP request: input buffer or frame is null");
        return RTSP_RESULT_ERROR;
    }
    /* 用 C 字符串解析头部，先拒绝内嵌 NUL，再复制头部使指针不受下一次搬移影响。 */
    if (memchr(input->bytes, '\0', frame->header_size) != NULL) {
        LOG_DEBUG("Failed to parse RTSP request: embedded NUL in headers header_bytes=%zu", frame->header_size);
        return RTSP_RESULT_ERROR;
    }
    memcpy(request->header, input->bytes, frame->header_size);
    request->header[frame->header_size] = '\0';

    /* 请求行是 [方法][空白][URL][空白][RTSP/1.0]。正文留在原缓冲按帧长消费。 */
    char *line = splitLine(request->header);
    if (line == NULL) {
        LOG_DEBUG("Failed to parse RTSP request: missing request-line terminator");
        return RTSP_RESULT_ERROR;
    }
    request->method = request->header;
    request->url = splitToken(request->header);
    if (request->url == NULL) {
        LOG_DEBUG("Failed to parse RTSP request: missing method or URL");
        return RTSP_RESULT_ERROR;
    }
    const char *version = splitToken(request->url);
    if (version == NULL || strcmp(version, "RTSP/1.0") != 0) {
        LOG_DEBUG("Failed to parse RTSP request: missing or unsupported protocol version");
        return RTSP_RESULT_ERROR;
    }

    while (*line != '\0') {
        char *next = splitLine(line);
        if (next == NULL) {
            LOG_DEBUG("Failed to parse RTSP request: unterminated header field index=%zu", request->header_count);
            return RTSP_RESULT_ERROR;
        }
        if (*line == '\0') break;
        char *colon = strchr(line, ':');
        if (colon == NULL || colon == line) {
            LOG_DEBUG("Failed to parse RTSP request: invalid header field name or separator index=%zu",
                      request->header_count);
            return RTSP_RESULT_ERROR;
        }
        if (request->header_count == RTSP_MAX_HEADERS) {
            LOG_DEBUG("Failed to parse RTSP request: too many header fields limit=%d", RTSP_MAX_HEADERS);
            return RTSP_RESULT_ERROR;
        }
        *colon++ = '\0';
        char *value = colon + strspn(colon, " \t");
        size_t index = request->header_count++;
        request->headers[index].name = line;
        request->headers[index].value = value;
        line = next;
    }

    const char *cseq = rtspRequestHeader(request, "CSeq");
    size_t sequence;
    if (cseq == NULL || readNumber(cseq, cseq + strlen(cseq), INT_MAX, &sequence) < 0) {
        LOG_DEBUG("Failed to parse RTSP request: missing or invalid CSeq");
        return RTSP_RESULT_ERROR;
    }
    request->cseq = (int)sequence;
    return RTSP_RESULT_OK;
}

/** @brief 按 RTSP 字段名查找头部值。 */
const char *rtspRequestHeader(const RtspRequest *request, const char *name) {
    if (request == NULL || name == NULL) {
        LOG_ERROR("Failed to look up RTSP header: request or header name is null");
        return NULL;
    }
    for (size_t i = 0; i < request->header_count; ++i) {
        const char *key = request->headers[i].name;
        if (headerEquals(key, strlen(key), name)) return request->headers[i].value;
    }
    return NULL;
}

/** @brief 检查 RTSP Session 头与当前客户端会话标识是否一致。 */
int rtspRequestMatchesSession(const RtspRequest *request, const char *session_id) {
    if (session_id == NULL) {
        LOG_ERROR("Failed to match RTSP session: expected session ID is null");
        return false;
    }
    const char *provided = rtspRequestHeader(request, "Session");
    if (provided == NULL) return false;
    size_t length = strcspn(provided, "; \t");
    return length == strlen(session_id) && strncmp(provided, session_id, length) == 0;
}

/** @brief 丢弃参数无效的响应，清空长度以防发送缓冲区中的旧响应。 */
static void discardReply(RtspResponse *reply, const char *reason) {
    if (reply != NULL) reply->size = 0;
    LOG_ERROR("Failed to format RTSP response: %s", reason);
}

/** @brief 格式化有界响应，格式化失败时禁止发送截断结果。 */
static void formatReply(RtspResponse *reply, const char *format, ...) {
    if (reply == NULL) {
        discardReply(reply, "response output is null");
        return;
    }
    va_list args;
    va_start(args, format);
    int size = vsnprintf(reply->bytes, sizeof(reply->bytes), format, args);
    va_end(args);
    if (size <= 0 || (size_t)size >= sizeof(reply->bytes)) {
        LOG_ERROR("Failed to format RTSP response: formatting error or insufficient buffer capacity format_result=%d capacity=%zu",
                  size, sizeof(reply->bytes));
        reply->size = 0;
        return;
    }
    reply->size = (size_t)size;
}

/** @brief 为常用状态生成响应，成功时可附带当前客户端 Session 标识。 */
void rtspReplyStatus(RtspResponse *reply, int cseq, int status, const char *session_id) {
    const char *reason;
    switch (status) {
        case RTSP_STATUS_OK: reason = "OK"; break;
        case RTSP_STATUS_BAD_REQUEST: reason = "Bad Request"; break;
        case RTSP_STATUS_NOT_FOUND: reason = "Not Found"; break;
        case RTSP_STATUS_METHOD_NOT_ALLOWED: reason = "Method Not Allowed"; break;
        case RTSP_STATUS_NOT_ENOUGH_BANDWIDTH: reason = "Not Enough Bandwidth"; break;
        case RTSP_STATUS_SESSION_NOT_FOUND: reason = "Session Not Found"; break;
        case RTSP_STATUS_METHOD_NOT_VALID_IN_THIS_STATE: reason = "Method Not Valid in This State"; break;
        case RTSP_STATUS_UNSUPPORTED_TRANSPORT: reason = "Unsupported Transport"; break;
        default: reason = "Internal Server Error"; status = RTSP_STATUS_INTERNAL_SERVER_ERROR; break;
    }
    if (session_id != NULL) {
        formatReply(reply, "RTSP/1.0 %d %s\r\nCSeq: %d\r\nSession: %s\r\n\r\n",
                    status, reason, cseq, session_id);
    } else {
        formatReply(reply, "RTSP/1.0 %d %s\r\nCSeq: %d\r\n\r\n", status, reason, cseq);
    }
}

/** @brief 返回服务器支持的 RTSP 方法。 */
void rtspReplyOptions(RtspResponse *reply, int cseq) {
    formatReply(reply, "RTSP/1.0 %d OK\r\nCSeq: %d\r\n"
                "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER, SET_PARAMETER\r\n\r\n",
                RTSP_STATUS_OK, cseq);
}

/** @brief 把已生成的 SDP 封装进 DESCRIBE 响应。 */
void rtspReplyDescribe(RtspResponse *reply, const RtspRequest *request, const char *sdp) {
    if (request == NULL || request->url == NULL || sdp == NULL) {
        discardReply(reply, "DESCRIBE response requires a request URL and SDP");
        return;
    }
    formatReply(reply, "RTSP/1.0 %d OK\r\nCSeq: %d\r\nContent-Base: %s\r\n"
                "Content-Type: application/sdp\r\nContent-Length: %zu\r\n\r\n%s",
                RTSP_STATUS_OK, request->cseq, request->url, strlen(sdp), sdp);
}

/** @brief 通知客户端使用 Digest 鉴权。 */
void rtspReplyUnauthorized(RtspResponse *reply, int cseq, const char *realm, const char *nonce) {
    if (realm == NULL || nonce == NULL) {
        discardReply(reply, "Digest challenge requires a realm and nonce");
        return;
    }
    formatReply(reply, "RTSP/1.0 %d Unauthorized\r\nCSeq: %d\r\n"
                "WWW-Authenticate: Digest realm=\"%s\", nonce=\"%s\"\r\n\r\n",
                RTSP_STATUS_UNAUTHORIZED, cseq, realm, nonce);
}

/**
 * @brief 用已协商轨道生成带 CSeq、Transport 和 Session 的 SETUP 成功响应。
 * @param reply 待写入的响应缓冲。
 * @param cseq 当前 SETUP 请求的序号。
 * @param transport 连接已提交的传输配置。
 * @param track 本次成功协商的音频或视频轨道。
 * @param session_id 当前观看连接的会话标识。
 * @note TCP 回显 interleaved=RTP通道-RTCP通道。UDP 分别回显客户端与服务端端口对。
 */
void rtspReplySetup(RtspResponse *reply, int cseq, const RtspTransport *transport,
                    RtspTrack track, const char *session_id) {
    if (transport == NULL || session_id == NULL || (unsigned int)track >= RTSP_TRACK_COUNT) {
        discardReply(reply, "SETUP response requires a transport, valid track and session ID");
        return;
    }
    const RtspTrackTransport *route = &transport->tracks[track];
    if (transport->mode == RTP_OVER_TCP) {
        formatReply(reply, "RTSP/1.0 %d OK\r\nCSeq: %d\r\n"
                    "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\nSession: %s\r\n\r\n",
                    RTSP_STATUS_OK, cseq, route->peer.rtp, route->peer.rtcp, session_id);
    } else {
        formatReply(reply, "RTSP/1.0 %d OK\r\nCSeq: %d\r\n"
                    "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\nSession: %s\r\n\r\n",
                    RTSP_STATUS_OK, cseq, route->peer.rtp, route->peer.rtcp,
                    route->local.rtp, route->local.rtcp, session_id);
    }
}

/** @brief 响应已完成接管的首次 PLAY。 */
void rtspReplyPlay(RtspResponse *reply, int cseq, const char *session_id) {
    if (session_id == NULL) {
        discardReply(reply, "PLAY response requires a session ID");
        return;
    }
    formatReply(reply, "RTSP/1.0 %d OK\r\nCSeq: %d\r\nRange: npt=0.000-\r\nSession: %s; timeout=60\r\n\r\n",
                RTSP_STATUS_OK, cseq, session_id);
}
