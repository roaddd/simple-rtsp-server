/**
 * @file rtsp_message.h
 * @brief TCP 字节流的 RTSP 消息、交织帧及响应格式。
 */
#ifndef RTSP_MESSAGE_H
#define RTSP_MESSAGE_H

#include "net/rtsp_transport.h"
#include "rtsp_status.h"
#include <stdint.h>

#define RTSP_MESSAGE_CAPACITY 4096 /* 单条控制消息或交织帧允许占用的最大字节数。 */
#define RTSP_MAX_HEADERS 64       /* 解析后的请求头字段上限。 */
#define RTSP_INPUT_MALFORMED (-1) /* 消息格式或长度无效。 */
#define RTSP_INPUT_INCOMPLETE 0   /* 等待新的 TCP 字节。 */
#define RTSP_INPUT_READY 1        /* 已收到一条完整消息。 */

/** @brief 同一连接中尚未消费的 TCP 字节。 */
typedef struct {
    size_t used;                       /* bytes 中当前尚未消费的字节数。 */
    char bytes[RTSP_MESSAGE_CAPACITY];   /* TCP 字节流片段，允许保存多条消息或半条消息。 */
} RtspInput;

/** @brief 一个完整消息在输入缓冲区中的范围。 */
typedef struct {
    size_t size;         /* 当前消息的总字节数，包含头部和正文或二进制包体。 */
    size_t header_size;  /* 文本头含终止空行。二进制交织头固定为 4 字节。 */
    int interleaved;     /* 置位时按 TCP 交织帧解释包体。 */
    uint8_t channel;     /* 交织通道号，仅在 interleaved 置位时使用。 */
} RtspWireFrame;

/** @brief 已解析的请求，字段指针指向此对象的 header 缓冲。 */
typedef struct {
    char header[RTSP_MESSAGE_CAPACITY + 1];
    const char *method;
    char *url;
    int cseq;
    size_t header_count;
    struct {
        const char *name;
        const char *value;
    } headers[RTSP_MAX_HEADERS];
} RtspRequest;

/** @brief 可直接发送的响应缓冲区。 */
typedef struct {
    size_t size;
    char bytes[RTSP_MESSAGE_CAPACITY];
} RtspResponse;

/** @brief 检查 TCP 缓冲区中的首条 RTSP 请求或 $ 交织帧，返回 RTSP_INPUT_* 状态。 */
int rtspInputPeek(const RtspInput *input, RtspWireFrame *frame);
/** @brief 从缓冲头部消费一帧完整消息，保留剩余输入。 */
void rtspInputConsume(RtspInput *input, const RtspWireFrame *frame);
int rtspRequestParse(const RtspInput *input, const RtspWireFrame *frame, RtspRequest *request);
const char *rtspRequestHeader(const RtspRequest *request, const char *name);
int rtspRequestMatchesSession(const RtspRequest *request, const char *session_id);
void rtspReplyStatus(RtspResponse *reply, int cseq, int status, const char *session_id);
void rtspReplyOptions(RtspResponse *reply, int cseq);
void rtspReplyDescribe(RtspResponse *reply, const RtspRequest *request, const char *sdp);
void rtspReplyUnauthorized(RtspResponse *reply, int cseq, const char *realm, const char *nonce);
void rtspReplySetup(RtspResponse *reply, int cseq, const RtspTransport *transport,
                    RtspTrack track, const char *session_id);
void rtspReplyPlay(RtspResponse *reply, int cseq, const char *session_id);

#endif
