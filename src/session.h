/**
 * @file session.h
 * @brief RTSP 媒体流和客户端会话内部模型。
 *
 * rtsp_stream 表示被发布的流，clientinfo_st 表示观看端；两者不包含文件回放状态。
 */
#ifndef _SESSION_H_
#define _SESSION_H_
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <stdint.h>

#include "common.h"
#include "rtp.h"
#include "socket_io.h"
#include "rtsp_message.h"
#include "io_event.h"
#include "mthread.h"

#define CLIENTMAX           512
#define STREAM_MAX             512
#define VIDEO_DATA_MAX_SIZE 2 * 1024 * 1024

/**
 * 当前每调一次 rtspStreamSendVideoFrame()，rtsp-server 就直接对每个正在 PLAY 的 client 发送 RTP
 */

enum TRANSPORT_e
{
    RTP_OVER_TCP = 1,
    RTP_OVER_UDP,
};
enum MEDIA_e
{
    VIDEO = 1,
    AUDIO,
};

#ifndef RTSP_VIDEO_PACER_MODE_DEFINED
#define RTSP_VIDEO_PACER_MODE_DEFINED
/*
 * RTSP 媒体流的视频 RTP pacer 开关状态。
 * 使用枚举替代裸 int，避免调用层把开关值和 pacing rate 混用。
 */
typedef enum {
    RTSP_VIDEO_PACER_DISABLED = 0, /* 关闭视频 RTP 包级 pacer。 */
    RTSP_VIDEO_PACER_ENABLED = 1   /* 开启视频 RTP 包级 pacer。 */
} RtspVideoPacerMode;
#endif

#ifndef RTSP_VIDEO_PACER_STATS_DEFINED
#define RTSP_VIDEO_PACER_STATS_DEFINED
#define RTSP_VIDEO_PACER_STATS_MAX_CLIENTS 16
typedef struct {
    int in_use;                    /* 客户端槽位是否正在使用。 */
    char client_ip[40];            /* 客户端 IP。 */
    int client_rtp_port;           /* 客户端视频 RTP 端口。 */
    int transport;                 /* RTSP transport 类型。 */
    int rate_bps;                  /* 当前客户端 pacer 目标码率。 */
    uint64_t packet_count;         /* pacer 观察到的视频 RTP 包数量。 */
    uint64_t byte_count;           /* pacer 观察到的视频 RTP 字节数。 */
    uint64_t sleep_count;          /* pacer 实际 sleep 次数。 */
    uint64_t total_sleep_us;       /* pacer 累计 sleep 时间。 */
    uint32_t last_packet_bytes;    /* 最近一次 RTP 包字节数。 */
    uint32_t last_sleep_us;        /* 最近一次 sleep 时间。 */
    uint32_t last_interval_us;     /* 最近一次按 rate 计算的发送间隔。 */
    uint64_t last_window_bps;      /* 最近完成的 100ms 窗口估算码率。 */
    uint64_t max_window_bps;       /* 已观察到的最大 100ms 窗口估算码率。 */
    uint64_t current_window_bps;   /* 当前未完成窗口按已用时间估算的码率。 */
    uint64_t last_window_bytes;    /* 最近完成窗口内 RTP 字节数。 */
    uint32_t last_window_packets;  /* 最近完成窗口内 RTP 包数。 */
    uint64_t last_window_elapsed_us; /* 最近完成窗口持续时间。 */
    uint64_t max_window_bytes;     /* 最大码率窗口内 RTP 字节数。 */
    uint32_t max_window_packets;   /* 最大码率窗口内 RTP 包数。 */
    uint64_t max_window_elapsed_us; /* 最大码率窗口持续时间。 */
    uint64_t reset_count;          /* pacer 时间基准被重置的次数。 */
    uint32_t last_reset_reason;    /* 最近一次重置原因：1=首次/未初始化，2=落后超过保护阈值。 */
    uint64_t last_reset_lag_us;    /* 最近一次落后重置时，当前时间超过计划发送时间的微秒数。 */
    uint64_t last_reset_now_us;    /* 最近一次重置发生时的单调时间。 */
    uint64_t last_reset_next_send_ts_us; /* 最近一次重置前的计划发送时间。 */
    uint64_t last_reset_window_bytes; /* 最近一次重置时当前统计窗口内已经发送的 RTP 字节数。 */
    uint32_t last_reset_window_packets; /* 最近一次重置时当前统计窗口内已经发送的 RTP 包数。 */
} RtspVideoPacerClientStats;

typedef struct {
    RtspVideoPacerMode mode;       /* 当前媒体流的 pacer 开关。 */
    int pacing_rate_bps;           /* 当前媒体流的 pacer 目标码率。 */
    int total_client_count;        /* 当前媒体流的客户端总数。 */
    int reported_client_count;     /* 本快照实际填充的客户端数量。 */
    RtspVideoPacerClientStats clients[RTSP_VIDEO_PACER_STATS_MAX_CLIENTS];
} RtspVideoPacerStats;
#endif

#ifndef RTSP_MEDIA_FRAME_DEFINED
#define RTSP_MEDIA_FRAME_DEFINED
typedef struct RtspMediaFrame {
    uint8_t *data;
    int data_len;
    uint64_t pts_us;
} RtspMediaFrame;
#endif
struct RtcpSenderContext
{
    uint32_t packet_count;
    uint32_t octet_count;
    uint32_t last_rtp_timestamp;
    uint64_t last_ntp_timestamp;
    uint64_t last_sr_time_ms;
};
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
/*Record the data channel and packets of the client*/
struct clientinfo_st
{
    socket_t sd;          // client tcp socket
    // video
    socket_t udp_sd_rtp;  // server rtp udp socket
    socket_t udp_sd_rtcp; // server rtcp udp socket
    // audio
    socket_t udp_sd_rtp_1;
    socket_t udp_sd_rtcp_1;

    event_data_ptr_t *event_data[5]; // tcp/rtp1/rtcp1/rtp2/rtcp2

    char client_ip[40];
    int client_rtp_port;
    int client_rtcp_port;
    int client_rtp_port_1;
    int client_rtcp_port_1;

    int transport; // enum TRANSPORT_e

    // RTP_OVER_TCP-->rtp sig
    int sig_0; // video 视频rtp通道号
    int sig_1; // video rtcp 视频rtcp通道号
    int sig_2; // audio 音频rtp通道号
    int sig_3; // audio rtcp 音频rtcp通道号
    int playflag; // 0:not play 1:play

    void (*send_call_back)(void *arg); // Audio and video processing callback function
    int events;                        // EPOLLIN, EPLLOUT, EPOLLERR ,EPOLLRDHUP
    RtspStream *stream;                 /* 当前客户端归属的媒体流。 */

    struct RtpPacket *rtp_packet;   // video
    struct RtpPacket *rtp_packet_1; // audio
    struct rtp_tcp_header *tcp_header;
    RtpPacer video_pacer;              /* 视频 RTP 包级 pacer，每个客户端独立维护发送节奏。 */
    struct RtcpSenderContext rtcp_video;
    struct RtcpSenderContext rtcp_audio;
    struct RtcpReceiverContext rtcp_rx_video; // 视频 RTCP 接收统计
    struct RtcpReceiverContext rtcp_rx_audio; // 音频 RTCP 接收统计

    // RTCP, RTSP MESSAGE(heartbeat or TEARDOWN)
    char buffer[1024];
    int len;
    int pos;
};
/** @brief 注册媒体流及其轨道、回调和客户端状态。 */
struct rtsp_stream
{
    /* 显式注册的 RTSP URL 路径，不具有文件系统含义。 */
    char *stream_path;
    mthread_mutex_t mut;
    RtspStreamPlayCallback play_callback; /* 随流注册，删除开始时清空。 */
    void *play_userdata;                  /* 由注册流的调用方持有。 */
    unsigned int play_callbacks_in_flight; /* 已取出但尚未完成的回调数，受 mut 保护。 */
    mthread_cond_t play_callbacks_idle;    /* 最后一条回调收尾后唤醒删流线程。 */
    struct clientinfo_st clientinfo[CLIENTMAX]; /* 此媒体流的客户端槽位。 */
    int count;
    int pos;

    /* 媒体轨道配置。 */
    enum VIDEO_e video_type;
    enum AUDIO_e audio_type;
    int profile;
    int sample_rate;
    int channels;
    RtspVideoPacerMode video_pacer_mode; /* 当前媒体流的 pacer 开关。 */
    int video_pacing_rate_bps;          /* 当前媒体流的视频 RTP pacer 目标码率，单位 bit/s。 */
};
/**
 * initialization, must be called at the beginning of the program
 * @return 0:ok <0:error
 */
int moduleInit();
int startSessionIo(void);
void stopSessionIo(void);
/**
 * destroy, it can be called or not called. If called, it must be called at the end of the program
 */
void moduleDel();
/**
 * Initialize the client and set default information
 * @return 0:ok <0:error
 */
int initClient(RtspStream *stream, struct clientinfo_st *clientinfo);
/**
 * Clear client connection
 * @return 0:ok <0:error
 */
int clearClient(struct clientinfo_st *clientinfo);


/**
 * Create client RTP connection
 * @return 0:ok <0:error
 */
int createClient(struct clientinfo_st *clientinfo,
    socket_t client_sock_fd, int sig_0, int sig_1, int sig_2, int sig_3, int ture_of_tcp, /*tcp*/
    socket_t server_rtp_fd, socket_t server_rtcp_fd, socket_t server_rtp_fd_1, socket_t server_rtcp_fd_1, char *client_ip, int client_rtp_port, int client_rtcp_port, int client_rtp_port_1, int client_rtcp_port_1 /*udp*/
    );
/** @brief 注册媒体流并返回其句柄。 */
RtspStream *registerStream(const char *stream_path, RtspStreamPlayCallback callback, void *userdata);
/** @brief 删除媒体流并回收相关客户端。 */
void deleteStream(RtspStream *stream);
/**
 * 为媒体流配置视频轨道。
 * @return 0:ok <0:error
 */
int addVideo(RtspStream *stream, enum VIDEO_e type);
/**
 * 为媒体流配置音频轨道；profile 用于 AAC。
 * @return 0:ok <0:error
 */
int addAudio(RtspStream *stream, enum AUDIO_e type, int profile, int sample_rate, int channels);
/**
 * 设置媒体流的视频 RTP 包级 pacer。
 * @param stream registerStream 返回的媒体流句柄。
 * @param mode pacer 开关状态。
 * @param pacing_rate_bps 目标码率，单位 bit/s；mode 为 RTSP_VIDEO_PACER_ENABLED 时必须大于 0。
 * @return 0:ok <0:error
 */
int setVideoPacer(RtspStream *stream, RtspVideoPacerMode mode, int pacing_rate_bps);
int getVideoPacerStats(RtspStream *stream, RtspVideoPacerStats *stats);
/**
 * 发送一帧编码视频。H264 Annex-B 帧在 RTSP server 内部拆成 RTP NALU/FU-A 包，
 * 并使用 frame->pts_us 作为 RTP timestamp 的换算基准。
 * @return 0:ok <0:error
 */
int sendVideoFrame(RtspStream *stream, const RtspMediaFrame *frame);
/**
 * 发送一帧编码音频。AAC payload 不含 ADTS；PCMA 为原始 G711A 数据。
 * @return 0:ok <0:error
 */
int sendAudioFrame(RtspStream *stream, const RtspMediaFrame *frame);

int getStreamAudioType(RtspStream *stream);
int getStreamAudioInfo(RtspStream *stream, int *sample_rate, int *channels, int *profile);
int getStreamVideoType(RtspStream *stream);
/**
 * Check whether the stream named by the RTSP URL path exists.
 * Only registered stream paths are accepted; no filesystem lookup occurs.
 * @param suffix URL path after the host's first '/', without the leading '/'.
 * @return 1 if found, 0 otherwise.
 */
int streamIsRegistered(char* suffix);
/**
 * generate SDP
 * @return 0:ok <0:error
 */
int streamGenerateSDP(char *suffix, char *localIp, char *buffer, int buffer_len);

/**
 * add client
 * @return 0:ok <0:error
 */
int addClient(char* suffix,
            socket_t client_sock_fd, int sig_0, int sig_1, int sig_2, int sig_3, int ture_of_tcp, /*tcp*/
            char *client_ip, int client_rtp_port, int client_rtcp_port, int client_rtp_port_1, int client_rtcp_port_1, /*client udp info*/
            socket_t server_udp_socket_rtp, socket_t server_udp_socket_rtcp, socket_t server_udp_socket_rtp_1, socket_t server_udp_socket_rtcp_1 /*udp socket*/
            );
/**
 * otal number of client connections
 * @return client numbers
 */
int getClientNum();
int getStreamClientCount(RtspStream *stream);

#endif
