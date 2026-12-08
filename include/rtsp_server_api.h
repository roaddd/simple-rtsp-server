/**
 * @file rtsp_server_api.h
 * @brief 可嵌入应用的 RTSP 服务器公开接口。
 *
 * 上层提供完整编码帧并控制流生命周期；库负责协议协商、网络分发和内部线程回收。
 */
/**
 * @file rtsp_server_api.h
 * @brief RTSP server 对外 C 接口。
 *
 * 上层通过本文件创建 RTSP session、添加音视频 track、发送编码帧，
 * 并接收 RTCP Receiver Report 网络反馈。
 */
#ifndef _RTSP_SERVER_API_H_
#define _RTSP_SERVER_API_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum VIDEO_e
{
    VIDEO_H264 = 1,
    VIDEO_H265,
    VIDEO_NONE,
};

enum AUDIO_e
{
    AUDIO_AAC = 1,
    AUDIO_PCMA,
    AUDIO_NONE,
};

#ifndef RTSP_VIDEO_PACER_MODE_DEFINED
#define RTSP_VIDEO_PACER_MODE_DEFINED
/*
 * RTSP session 视频 RTP pacer 开关状态。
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
    RtspVideoPacerMode mode;       /* 当前 session pacer 开关。 */
    int pacing_rate_bps;           /* 当前 session 目标 pacing rate。 */
    int total_client_count;        /* 当前 session 总客户端数量。 */
    int reported_client_count;     /* 本快照实际填充的客户端数量。 */
    RtspVideoPacerClientStats clients[RTSP_VIDEO_PACER_STATS_MAX_CLIENTS];
} RtspVideoPacerStats;
#endif

#ifndef RTSP_MEDIA_FRAME_DEFINED
#define RTSP_MEDIA_FRAME_DEFINED
/*
 * 上游媒体流水线传入的一帧编码数据。
 * data/data_len 指向完整帧缓存。H264 Annex-B 帧内可以包含多个 NALU；
 * RTSP server 负责在内部做 RTP 打包。
 * pts_us 是媒体显示时间戳，单位微秒，不是 RTP tick。
 */
typedef struct RtspMediaFrame {
    uint8_t *data;
    int data_len;
    uint64_t pts_us;
} RtspMediaFrame;
#endif

/* RTCP Receiver Report 解析后的网络反馈快照，由 RTSP server 通过回调通知上层。 */
typedef struct RtspRtcpReceiverReport {
    const char *session_name;     /* RTSP session 名称，用于上层把反馈归属到具体输出流。 */
    const char *client_ip;        /* 反馈来源客户端 IP。 */
    int is_audio;                 /* 0 表示视频 RTCP，1 表示音频 RTCP。 */
    uint8_t fraction_lost;        /* RTCP RR fraction lost，0~255 对应 0~100%。 */
    int32_t cumulative_lost;      /* RTCP RR 累计丢包数，24-bit signed 扩展到 int32。 */
    uint32_t jitter;              /* RTCP RR interarrival jitter，单位为对应 RTP 时钟 tick。 */
    uint32_t rtt_ms;              /* 根据 LSR/DLSR 估算出的 RTT，单位毫秒。 */
    uint64_t rr_count;            /* 当前客户端/媒体方向累计收到的 RR 数量。 */
} RtspRtcpReceiverReport;

/* RTCP RR 反馈回调。RTSP server 只上报指标，不参与上层自适应策略决策。 */
typedef void (*RtspRtcpReportCallback)(const RtspRtcpReceiverReport *report, void *userdata);

int rtspModuleInit(void);
void rtspModuleDel(void);

/**
 * @description: 注册 RTSP 流路径，可在启动前注册；不进行任何文件系统查找。
 * 路径必须为不带前导斜杠的非空 URL path，长度小于 100 字节，不能含空白、?、#。
 * 重复路径返回 NULL。返回句柄由调用者独占，删除前必须停止该流的送帧。
 * @param {char*} session_name
 * @return {*}
 */
void* rtspAddSession(const char* session_name);
void rtspDelSession(void *context);

/**
 * @brief 后台服务器启动配置。
 * @note 使用 RTSP_SERVER_CONFIG_INIT 初始化，预留字段保持为零。
 * 字符串仅需在启动调用期间有效，库不会在返回后保留配置对象或字符串指针。
 */
typedef struct RtspServerConfig {
    uint32_t struct_size;       /* 当前调用方的结构体字节数，用于校验及后续扩展兼容。 */
    const char *server_ip;      /* IPv4 监听地址；默认 0.0.0.0。 */
    int server_port;           /* 监听端口，范围 1～65535；默认 8554。 */
    int auth_enable;           /* 1 表示启用鉴权，0 表示关闭；默认关闭。 */
    const char *user;          /* 鉴权用户名，必须非空指针；当前最多 29 字节。 */
    const char *password;      /* 鉴权密码，必须非空指针；当前最多 29 字节。 */
    uint32_t reserved[8];      /* 预留扩展空间，调用方必须清零，当前版本不读取。 */
} RtspServerConfig;

/* 统一设置结构体大小、监听默认值及全零预留字段，适用于 C 和 C++。 */
#define RTSP_SERVER_CONFIG_INIT \
    { (uint32_t)sizeof(RtspServerConfig), "0.0.0.0", 8554, 0, "", "", {0} }

int rtspStartServer(int auth, const char *server_ip, int server_port, const char *user, const char *password);
/**
 * @brief 启动库托管的后台服务器，绑定、监听和线程创建全部成功才返回 0。
 * @note 调用方串行控制生命周期；停止会等待接入、握手及事件线程退出，之后不再触发回调。
 * 删除流或销毁模块之前须停止相应送帧线程；禁止在库回调中停止服务或销毁对象。
 * 启动失败返回负值且允许重试；重复启动一个运行中的服务返回负值。
 * @param config 启动配置，不得为空；struct_size 至少为本版本结构体大小。
 * 大于本版本的结构体允许传入，当前版本只读取已定义字段。
 */
int rtspStartServerAsync(const RtspServerConfig *config);
void rtspStopServer(void);
/* 注册 RTCP RR 反馈回调；传 NULL 可取消注册。 */
void rtspSetRtcpReportCallback(RtspRtcpReportCallback callback, void *userdata);

int sessionAddVideo(void *context, enum VIDEO_e type);
int sessionAddAudio(void *context, enum AUDIO_e type, int profile, int sample_rate, int channels);
/*
 * 设置指定 session 的视频 RTP 包级 pacer。
 * mode 为 RTSP_VIDEO_PACER_DISABLED 表示关闭 pacer，此时忽略 pacing_rate_bps；
 * mode 为 RTSP_VIDEO_PACER_ENABLED 表示开启 pacer，此时 pacing_rate_bps 必须大于 0。
 * 音频 RTP 不受该接口影响。
 */
int rtspSetSessionVideoPacer(void *context, RtspVideoPacerMode mode, int pacing_rate_bps);
int rtspGetSessionVideoPacerStats(void *context, RtspVideoPacerStats *stats);

/*
 * 整帧发送 API。server 会把 frame->pts_us 换算到对应媒体的 RTP 时钟域，
 * 并保证同一帧拆出的所有 RTP 包使用同一个 timestamp。
 */
int sessionSendVideoFrame(void *context, const RtspMediaFrame *frame);
int sessionSendAudioFrame(void *context, const RtspMediaFrame *frame);
int rtspSessionGetClientNum(void *context);

#ifdef __cplusplus
}
#endif

#endif
