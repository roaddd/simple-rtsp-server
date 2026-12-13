/**
 * @file rtsp_transport.h
 * @brief 一个观看连接的控制套接字及各媒体轨道的传输约定。
 */
#ifndef RTSP_TRANSPORT_H
#define RTSP_TRANSPORT_H

#include "socket_io.h"

#define RTSP_IPV4_TEXT_SIZE 16   /* IPv4 点分十进制文本及结尾 NUL。 */
#define RTSP_STREAM_PATH_SIZE 100 /* 注册路径及结尾 NUL。 */
#define RTSP_ENDPOINT_UNSET (-1)  /* 通道或端口尚未协商，或当前传输模式不使用该端点。 */

typedef enum {
    RTSP_TRANSPORT_UNSET,
    RTP_OVER_TCP,
    RTP_OVER_UDP
} RtspTransportMode;

typedef enum {
    RTSP_TRACK_VIDEO,
    RTSP_TRACK_AUDIO,
    RTSP_TRACK_COUNT
} RtspTrack;

/** @brief TCP 交织通道或 UDP 端口；一对端点分别用于 RTP 和 RTCP。 */
typedef struct {
    int rtp;
    int rtcp;
} RtspEndpointPair;

/** @brief 已协商的轨道传输，UDP 套接字由连接持有。 */
typedef struct {
    int configured;         /* 该轨道已成功 SETUP。 */
    RtspEndpointPair peer;   /* 客户端 TCP 通道号或 UDP 目的端口。 */
    RtspEndpointPair local;  /* UDP 服务端的端口对，供 SETUP 响应回显。 */
    socket_t rtp_socket;     /* UDP RTP 套接字。TCP 轨道复用控制连接。 */
    socket_t rtcp_socket;    /* UDP RTCP 套接字，供发送 SR 和读取反馈。 */
} RtspTrackTransport;

/** @brief 从握手阶段移交到播放阶段的完整传输对象。 */
typedef struct {
    socket_t control;                          /* 对象持有的 TCP 控制连接。 */
    char peer_ip[RTSP_IPV4_TEXT_SIZE];          /* UDP 目的 IPv4，取自控制连接对端。 */
    RtspTransportMode mode;                     /* 首次成功 SETUP 确定，后续轨道沿用。 */
    RtspTrackTransport tracks[RTSP_TRACK_COUNT]; /* 按 RtspTrack 索引的协商结果。 */
} RtspTransport;

/** @brief 初始化并接管控制套接字。允许 INVALID_SOCKET，peer_ip 可为空。 */
void rtspTransportInit(RtspTransport *transport, socket_t control, const char *peer_ip);
/** @brief 关闭全部套接字并重置对象，transport 为空时直接返回。 */
void rtspTransportClose(RtspTransport *transport);
/** @brief 将套接字从源对象移到空目标。源或目标指针为空时保留原有所有权。 */
void rtspTransportMove(RtspTransport *destination, RtspTransport *source);
/** @brief 更新指定轨道的传输端点，失败返回 RTSP 状态码并保留已有配置。 */
int rtspTransportSetup(RtspTransport *transport, RtspTrack track, const char *header);
int rtspTransportSendPacket(const RtspTransport *transport, RtspTrack track, int is_rtcp,
                            const void *packet, size_t size);

#endif
