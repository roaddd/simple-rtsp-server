/**
 * @file rtsp_stream.h
 * @brief RTSP 媒体流和客户端会话内部模型。
 *
 * rtsp_stream 保存发布的轨道，rtsp_client 保存单个观看端的会话及传输状态。
 */
#ifndef RTSP_STREAM_H
#define RTSP_STREAM_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <stdint.h>

#include "protocol/common.h"
#include "rtp/rtp.h"
#include "net/socket_io.h"
#include "client/rtsp_client_handle.h"
#include "net/io_event/io_event.h"
#include "platform/mthread.h"

/* 注册表槽位与每条流的观看连接上限。 */
#define RTSP_CLIENTS_PER_STREAM 512
#define RTSP_REGISTERED_STREAMS 512
struct RtcpReceiverContext
{
    uint64_t packet_count;  // 收到 RTCP 包总数
    uint64_t rr_count;      // RR 包计数
    uint64_t sr_count;      // SR 包计数
    uint64_t sdes_count;    // SDES 包计数
    uint64_t bye_count;     // BYE 包计数

    uint32_t last_reportee_ssrc; // 最近一次 RR 报告块里的被报告 SSRC
    uint8_t fraction_lost;       // 分数丢包率(0~255)
    int32_t cumulative_lost;     // 累计丢包(24-bit signed)
    uint32_t highest_seq;        // 扩展最高序列号
    uint32_t jitter;             // 互达抖动
    uint32_t lsr;                // Last SR middle 32 bits
    uint32_t dlsr;               // Delay since Last SR
    uint32_t rtt_ms;             // 估算 RTT(ms)

    uint64_t last_rx_time_ms;    // 最近一次收到 RTCP 的时间戳(ms)
};

typedef struct {
    RtpSource source;
    struct RtcpReceiverContext receiver;
    uint64_t last_sr_time_ms;
} RtspTrackState;

/** @brief 已移交给事件线程的观看连接。媒体分发使用所属流的锁。 */
struct rtsp_client {
    RtspTransport transport;
    RtspStream *stream;
    size_t slot;
    char session_id[RTSP_SESSION_ID_SIZE];
    int closing;                         /* TEARDOWN 后禁止新增媒体数据。 */
    RtspInput input;                      /* 含握手阶段读到但尚未处理的字节。 */
    event_data_ptr_t *event_data[1 + RTSP_TRACK_COUNT]; /* 控制连接在首位，其后为各轨道的 UDP RTCP。 */
    RtspTrackState media[RTSP_TRACK_COUNT];
    RtpPacer video_pacer;
};

struct rtsp_stream
{
    /* 随流对象保存的 URL 路径副本，容量包含结尾 NUL。 */
    char stream_path[RTSP_STREAM_PATH_SIZE];
    mthread_mutex_t mut;
    RtspStreamPlayCallback play_callback; /* 随流注册，删除开始后停止触发。 */
    void *play_userdata;                  /* 由注册流的调用方持有。 */
    unsigned int play_callbacks_in_flight; /* 已取出但尚未完成的回调数，受 mut 保护。 */
    mthread_cond_t play_callbacks_idle;    /* 最后一条回调收尾后唤醒删流线程。 */
    int removing;                         /* 删除已开始，禁止接管新客户端。 */
    struct rtsp_client *clients[RTSP_CLIENTS_PER_STREAM]; /* 仅为已接管的客户端分配状态。 */
    int count;
    int pos;

    /* 媒体轨道配置。 */
    enum VIDEO_e video_codec;
    RtspAudioTrackConfig audio;
    RtspVideoPacerMode video_pacer_mode; /* 当前媒体流的 pacer 开关。 */
    int video_pacing_rate_bps;          /* 当前媒体流的视频 RTP pacer 目标码率，单位 bit/s。 */
};
/** @brief 初始化流模块，成功返回 0，失败返回负值并回滚。 */
int rtspStreamsInit(void);
/** @brief 启动客户端事件线程，成功返回 0。 */
int rtspStreamsStartIo(void);
/** @brief 等待客户端事件线程退出并回收连接，保留已注册的流。 */
void rtspStreamsStopIo(void);
/** @brief 释放注册表、发送队列和套接字资源，调用前停止握手线程。 */
void rtspStreamsDestroy(void);

/** @brief 注册并发布配置完整的流，失败返回 NULL。 */
RtspStream *registerStream(const RtspStreamConfig *config);
/** @brief 删除媒体流并回收相关客户端。 */
void deleteStream(RtspStream *stream);
/**
 * 设置媒体流的视频 RTP 包级 pacer。
 * @param stream registerStream 返回的媒体流句柄。
 * @param mode pacer 开关状态。
 * @param pacing_rate_bps 目标码率，单位 bit/s；mode 为 RTSP_VIDEO_PACER_ENABLED 时必须大于 0。
 * @return 成功返回 0，配置无效时返回负值。
 */
int setVideoPacer(RtspStream *stream, RtspVideoPacerMode mode, int pacing_rate_bps);
int getVideoPacerStats(RtspStream *stream, RtspVideoPacerStats *stats);
/**
 * @brief 将完整的 H.264/H.265 Annex-B 访问单元按轨道拆分成 RTP 包。
 * @return 成功提交返回 0，参数无效时返回负值。
 */
int sendVideoFrame(RtspStream *stream, const RtspMediaFrame *frame);
/**
 * @brief 提交一帧原始 AAC 或 PCMA 音频。AAC 数据无 ADTS 头。
 * @return 成功提交返回 0，参数无效时返回负值。
 */
int sendAudioFrame(RtspStream *stream, const RtspMediaFrame *frame);


int streamIsRegistered(const char *path);
int streamHasTrack(const char *path, RtspTrack track);
int streamGenerateSDP(const char *path, const char *local_ip, char *buffer, size_t capacity);
/** @brief 接管握手完成的连接。返回 0 时转移套接字所有权，失败时返回 RTSP 状态码。 */
int attachClient(RtspPendingClient *pending);

int rtspClientRead(event_data_ptr_t *event);
int rtspClientWrite(event_data_ptr_t *event);
void rtspClientPrepareMedia(struct rtsp_client *client);
void rtspClientSendFrame(struct rtsp_client *client, RtspTrack track, const RtspMediaFrame *frame);
int getStreamClientCount(RtspStream *stream);

#endif
