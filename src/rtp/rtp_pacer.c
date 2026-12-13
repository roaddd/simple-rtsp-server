/**
 * @file rtp_pacer.c
 * @brief 根据单调时钟记录各视频轨道的 RTP 发送统计。
 */
#include "rtp.h"
#include "logger.h"

#include <string.h>
#include <time.h>

#define RTP_PACER_STATS_WINDOW_US 100000U /* 发送码率统计窗口，单位微秒。 */

/**
 * @brief 获取 RTP 统计使用的单调时钟，单位微秒。
 */
static uint64_t rtp_pacer_now_us(void)
{
    struct timespec ts = {0};

    clock_gettime(CLOCK_MONOTONIC, &ts); /* 单调时钟不受系统时间校时影响。 */
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/**
 * @brief 初始化 RTP 统计状态。
 * @param pacer 每个客户端独立持有的 pacer 状态。
 */
void rtpPacerInit(RtpPacer *pacer)
{
    if (!pacer) {
        LOG_ERROR("Failed to initialize RTP pacer: pacer is null");
        return;
    }
    memset(pacer, 0, sizeof(*pacer));
}

/**
 * @brief 设置报告中的目标码率，变化时开启新的统计窗口。
 * @param pacer 每个客户端独立持有的 pacer 状态。
 * @param rate_bps 目标发送码率，单位 bit/s，<=0 表示关闭 pacing。
 */
void rtpPacerSetRate(RtpPacer *pacer, int rate_bps)
{
    if (!pacer)
    {
        LOG_ERROR("Failed to set RTP pacing rate: pacer is null");
        return;
    }

    if (rate_bps <= 0)
    {
        pacer->rate_bps = 0;
        memset(&pacer->stats, 0, sizeof(pacer->stats));
        pacer->stats.rate_bps = 0;
        return;
    }

    if (pacer->rate_bps != rate_bps)
        memset(&pacer->stats, 0, sizeof(pacer->stats));
    pacer->rate_bps = rate_bps;
    pacer->stats.rate_bps = rate_bps;
}

/**
 * @brief 更新 RTP 窗口统计，按实际经过时间计算码率。
 * @param pacer 每个客户端独立持有的 pacer 状态。
 * @param packet_bytes 本次传输接受的字节数，TCP 路径包含交织头。
 * @param send_ts_us 本次提交成功后的单调时钟读数，单位微秒。
 */
static void rtp_pacer_update_stats(RtpPacer *pacer,
                                   uint32_t packet_bytes,
                                   uint64_t send_ts_us)
{
    uint64_t elapsed_us = 0;
    uint64_t window_bps = 0;

    if (!pacer) {
        LOG_ERROR("Failed to record RTP packet statistics: pacer is null");
        return;
    }

    if (pacer->stats.window_start_ts_us == 0)
        pacer->stats.window_start_ts_us = send_ts_us;

    elapsed_us = send_ts_us >= pacer->stats.window_start_ts_us ?
                 send_ts_us - pacer->stats.window_start_ts_us :
                 0;
    if (elapsed_us >= RTP_PACER_STATS_WINDOW_US)
    {
        /*
         * 窗口由到达的包触发滚动，阈值为 100 ms，实际跨度可更长。
         * 用已过的微秒数折算 bit/s，再开始记录当前包所属的新窗口。
         */
        if (elapsed_us > 0)
        {
            window_bps = pacer->stats.window_bytes * 8ULL * 1000000ULL / elapsed_us;
            pacer->stats.last_window_bps = window_bps;
            pacer->stats.last_window_bytes = pacer->stats.window_bytes;
            pacer->stats.last_window_packets = pacer->stats.window_packets;
            pacer->stats.last_window_elapsed_us = elapsed_us;
            if (window_bps > pacer->stats.max_window_bps)
            {
                pacer->stats.max_window_bps = window_bps;
                pacer->stats.max_window_bytes = pacer->stats.window_bytes;
                pacer->stats.max_window_packets = pacer->stats.window_packets;
                pacer->stats.max_window_elapsed_us = elapsed_us;
            }
        }
        pacer->stats.window_start_ts_us = send_ts_us;
        pacer->stats.window_bytes = 0;
        pacer->stats.window_packets = 0;
    }

    pacer->stats.rate_bps = pacer->rate_bps;
    pacer->stats.packet_count++;
    pacer->stats.byte_count += packet_bytes;
    pacer->stats.last_packet_bytes = packet_bytes;
    pacer->stats.last_send_ts_us = send_ts_us;
    pacer->stats.window_bytes += packet_bytes;
    pacer->stats.window_packets++;

    elapsed_us = send_ts_us >= pacer->stats.window_start_ts_us ?
                 send_ts_us - pacer->stats.window_start_ts_us :
                 0;
    if (elapsed_us > 0)
        pacer->stats.current_window_bps = pacer->stats.window_bytes * 8ULL * 1000000ULL / elapsed_us;
}

/**
 * @brief 记录传输层已接受的 RTP 包。
 * @note TCP 口径是发送队列接受，UDP 口径是套接字发送返回。当前统计路径不调度发包时刻。
 */
void rtpPacerRecordPacket(RtpPacer *pacer, uint32_t packet_bytes)
{
    rtp_pacer_update_stats(pacer, packet_bytes, rtp_pacer_now_us());
}

/** @brief 复制客户端的 RTP 发送统计快照。 */
void rtpPacerGetStats(const RtpPacer *pacer, RtpPacerStats *stats)
{
    if (!pacer || !stats) {
        LOG_ERROR("Failed to read RTP pacing statistics: pacer or output is null");
        return;
    }
    *stats = pacer->stats;
}
