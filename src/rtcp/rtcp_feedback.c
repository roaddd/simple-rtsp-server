/**
 * @file rtcp_feedback.c
 * @brief RTCP 接收反馈解析与上报。
 *
 * 按音视频 SSRC 归属统计，并使用注册的流路径标识反馈来源。
 */
#include "server/rtsp_stream.h"
#include "rtcp_feedback.h"
#include "logger.h"

#include <string.h>

static RtspRtcpReportCallback g_rtcp_report_callback = NULL;
static void *g_rtcp_report_userdata = NULL;

/**
 * @brief 注册 RTCP RR 反馈回调，传空回调可清除注册。
 * @param callback 接收报告及其上下文的回调，由客户端事件线程同步调用。
 * @param userdata 上层持有的上下文，须覆盖回调的执行期。
 * @note 接收路径直接读取这两个字段，宿主应在启动事件线程前或停服后更新回调。
 */
void rtspSetRtcpReportCallback(RtspRtcpReportCallback callback, void *userdata){
    g_rtcp_report_callback = callback;
    g_rtcp_report_userdata = userdata;
}

/** @brief 从网络字节序读出 16 位无符号字段，输入不要求对齐。 */
static uint16_t readBe16(const uint8_t *p){
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
/** @brief 从网络字节序读出 32 位无符号字段，输入不要求对齐。 */
static uint32_t readBe32(const uint8_t *p){
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
/** @brief 读取 RR 中以 24 位有符号数编码的累计丢包数，并将其符号扩展到 32 位。 */
static int32_t readSigned24(const uint8_t *p){
    int32_t value = ((int32_t)p[0] << 16) | ((int32_t)p[1] << 8) | (int32_t)p[2];
    if(value & 0x00800000){
        value |= (int32_t)0xFF000000;
    }
    return value;
}
/** @brief 提取 NTP 时间戳中间 32 位，得到与 LSR 相同的 16.16 紧凑格式。 */
static uint32_t ntpMiddle32(uint64_t ntp64){
    return (uint32_t)((ntp64 >> 16) & 0xFFFFFFFFU);
}
/** @brief 将 16.16 格式的 NTP 时差换算成整毫秒。 */
static uint32_t ntpDiffToMs(uint32_t ntp_diff_16_16){
    uint32_t sec = ntp_diff_16_16 >> 16;
    uint32_t frac = ntp_diff_16_16 & 0xFFFFU;
    return sec * 1000U + (frac * 1000U) / 65536U;
}
/** @brief 根据交织的 RTCP 通道确定轨道，忽略 RTP 通道。 */
static struct RtcpReceiverContext *selectRtcpRxContextByChannel(struct rtsp_client *client, uint8_t channel) {
    for (size_t i = 0; i < RTSP_TRACK_COUNT; ++i) {
        const RtspTrackTransport *track = &client->transport.tracks[i];
        if (track->configured && channel == track->peer.rtcp) return &client->media[i].receiver;
    }
    return NULL;
}

/** @brief 优先按报告块中的源 SSRC 归类，找不到时沿用传输轨道。 */
static struct RtcpReceiverContext *selectRtcpRxContextBySsrc(struct rtsp_client *client, uint32_t ssrc,
                                                           struct RtcpReceiverContext *fallback) {
    if (ssrc != 0) {
        for (size_t i = 0; i < RTSP_TRACK_COUNT; ++i) {
            if (client->media[i].source.ssrc == ssrc) return &client->media[i].receiver;
        }
    }
    return fallback;
}
/**
 * @brief 解析 RR 报告块，更新丢包、序号、抖动和 RTT 统计。
 * @param clientinfo 接收该反馈的观看连接。
 * @param ctx 由交织通道或 UDP 接收套接字选出的默认轨道状态。
 * @param packet 从 RTCP 公共头起算的一个 RR 子包。
 * @param packet_len 子包字节数。
 * @param report_count 公共头声明的报告块数量。
 * @note 每个完整报告块可触发一次回调。报告结构及其中的借用指针仅供回调期间读取。
 */
static void updateRtcpReceiverReport(struct rtsp_client *clientinfo, struct RtcpReceiverContext *ctx, const uint8_t *packet, int packet_len, int report_count){
    int i = 0;
    const uint8_t *p = NULL;
    struct RtcpReceiverContext *target_ctx = NULL;
    uint32_t source_ssrc = 0;
    uint32_t arrival_ntp_middle = 0;
    uint32_t lsr = 0;
    uint32_t dlsr = 0;
    uint64_t lsr_dlsr = 0;
    uint32_t rtt_ntp = 0;
    RtspRtcpReceiverReport report;
    if(clientinfo == NULL || ctx == NULL || packet == NULL){
        return;
    }
    if(packet_len < 8){
        LOG_DEBUG("Ignored truncated RTCP receiver report bytes=%d", packet_len);
        return;
    }
    // 一条 RR 可以包含多个报告块，包级计数和接收时间先记录在入口轨道。
    ctx->rr_count++;
    ctx->last_rx_time_ms = getTimeMs();
    /*
     * RTCP Receiver Report 固定头（RFC 3550 6.4.2）：
     *
     *  0                   1                   2                   3
     *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
     * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
     * |V=2|P|    RC   |   PT=201 (RR) |             length            |
     * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
     * |                     SSRC of packet sender                     |
     * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
     * |                         report block(s)                       |
     * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
     *
     * 前 8 字节是公共 RTCP 头和 RR 发送方 SSRC，RC 表示后续 report block 数量。
     */
    p = packet + 8;
    // 每个 report block 固定为 24 字节，同时受头部 report_count 和实际包长双重约束。
    for(i = 0; i < report_count && packet + packet_len - p >= 24; i++){
        target_ctx = ctx;
        // report block 的 source_ssrc 表示被统计的 RTP 源，而不是发送该 RR 的接收端 SSRC。
        source_ssrc = readBe32(p);
        arrival_ntp_middle = ntpMiddle32(getNtpTimestamp64());
        lsr = 0;
        dlsr = 0;
        lsr_dlsr = 0;
        rtt_ntp = 0;
        // 以 reportee SSRC 与本端音视频 RTP SSRC 匹配，修正 socket/channel 初步分流的结果。
        target_ctx = selectRtcpRxContextBySsrc(clientinfo, source_ssrc, target_ctx);
        if (target_ctx != ctx) {
            // block 被重新归类时，对真正的媒体上下文补记本次 RR。
            target_ctx->rr_count++;
        }
        /*
         * 单个 reception report block 固定为 24 字节（RFC 3550 6.4.1）：
         *
         *  0                   1                   2                   3
         *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * |                 SSRC_1 (被报告的 RTP 源)                    | +0
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * | fraction lost |       cumulative packets lost (24 bit)       | +4
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * |           extended highest sequence number received          | +8
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * |                      interarrival jitter                      | +12
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * |                         last SR (LSR)                         | +16
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         * |                   delay since last SR (DLSR)                  | +20
         * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
         *
         * fraction lost 为最近统计周期的丢包比例；cumulative lost 是有符号
         * 24-bit 累计丢包数；highest sequence 包含序列号回绕次数；jitter 的
         * 单位是对应媒体的 RTP timestamp tick；LSR/DLSR 用于估算 RTT。
         */
        target_ctx->last_reportee_ssrc = source_ssrc;
        target_ctx->fraction_lost = p[4];
        target_ctx->cumulative_lost = readSigned24(p + 5);
        target_ctx->highest_seq = readBe32(p + 8);
        target_ctx->jitter = readBe32(p + 12);
        lsr = readBe32(p + 16);
        dlsr = readBe32(p + 20);
        target_ctx->lsr = lsr;
        target_ctx->dlsr = dlsr;
        // RTT 估算: RTT = A - LSR - DLSR (单位 16.16 NTP)
        if(lsr != 0 && dlsr != 0){
            lsr_dlsr = (uint64_t)lsr + (uint64_t)dlsr;
            if((uint64_t)arrival_ntp_middle > lsr_dlsr){
                // A、LSR、DLSR 都采用 NTP 16.16 格式，作差后再换算成毫秒。
                rtt_ntp = arrival_ntp_middle - (uint32_t)lsr_dlsr;
                target_ctx->rtt_ms = ntpDiffToMs(rtt_ntp);
            }
        }
        // 若发生 SSRC 重分类，仍沿用本次 RR packet 的实际接收时间。
        target_ctx->last_rx_time_ms = ctx->last_rx_time_ms;
        /* 每个 Receiver Report block 都打印，方便按 client 观察 QoS 指标。 */
        LOG_INFO("[RTCP_RR] client=%s media=%s reportee_ssrc=%u fraction_lost=%u cumulative_lost=%d highest_seq=%u jitter=%u lsr=%u dlsr=%u rtt_ms=%u rr_count=%llu",
                 clientinfo->transport.peer_ip,
                 (target_ctx == &clientinfo->media[RTSP_TRACK_AUDIO].receiver) ? "audio" : "video",
                 source_ssrc,
                 target_ctx->fraction_lost,
                 target_ctx->cumulative_lost,
                 target_ctx->highest_seq,
                 target_ctx->jitter,
                 target_ctx->lsr,
                 target_ctx->dlsr,
                 target_ctx->rtt_ms,
                 (unsigned long long)target_ctx->rr_count);
        if(g_rtcp_report_callback != NULL){
            // 将内部统计转换为稳定的对外结构，并按实际归类结果设置音视频标志。
            memset(&report, 0, sizeof(report));
            report.stream_path = clientinfo->stream->stream_path;
            report.client_ip = clientinfo->transport.peer_ip;
            report.is_audio = (target_ctx == &clientinfo->media[RTSP_TRACK_AUDIO].receiver) ? 1 : 0;
            report.fraction_lost = target_ctx->fraction_lost;
            report.cumulative_lost = target_ctx->cumulative_lost;
            report.jitter = target_ctx->jitter;
            report.rtt_ms = target_ctx->rtt_ms;
            report.rr_count = target_ctx->rr_count;
            g_rtcp_report_callback(&report, g_rtcp_report_userdata);
        }
        // 移到下一个 Receiver Report block。
        p += 24;
    }
}
/**
 * @brief 遍历复合 RTCP 中的子包，统计 SR、RR、SDES、BYE 并上报 RR 指标。
 * @param clientinfo 子包所属的观看连接。
 * @param ctx 按传输端点确定的默认接收状态。
 * @param payload UDP 数据报内容或已经去掉 TCP 交织头的包体。
 * @param payload_len 包体字节数。
 * @note 每次按当前子包的长度前进。遇到格式错误或未收齐的子包时停止遍历。
 */
static void rtcpHandlePacket(struct rtsp_client *clientinfo, struct RtcpReceiverContext *ctx, const uint8_t *payload, int payload_len){
    const uint8_t *p = payload;
    int remain = payload_len;
    int version = 0;
    int report_count = 0;
    int packet_type = 0;
    int words = 0;
    int packet_len = 0;

    if(clientinfo == NULL || ctx == NULL || payload == NULL || payload_len <= 0){
        LOG_DEBUG("Ignored invalid RTCP input: missing receiver context or payload bytes=%d", payload_len);
        return;
    }
    ctx->packet_count++;
    ctx->last_rx_time_ms = getTimeMs();
    while(remain >= 4){
        /* compound RTCP 中每个子包都从公共头开始（RFC 3550 6.1）：
         *  bit  0 1 2 3 4 5 6 7 | 8             15 | 16             31
         *      +---------------+-----------------+-------------------+
         *      |V=2|P| RC/count | PT (200..203)   | length (16 bit)   |
         *      +---------------+-----------------+-------------------+
         * RC 对 SR/RR 是 report block 数；length 是本子包 32-bit word
         * 总数减 1，所以下面先加 1 再乘 4。
         */
        version = (p[0] >> 6) & 0x03;
        report_count = p[0] & 0x1F;
        packet_type = p[1];
        // length 字段单位是 32-bit words - 1
        words = readBe16(p + 2) + 1;
        packet_len = words * 4;
        if(version != RTP_VERSION || packet_len < 4 || packet_len > remain){
            LOG_DEBUG("Failed to parse RTCP subpacket: invalid version or length version=%d type=%d packet_bytes=%d remaining_bytes=%d",
                      version, packet_type, packet_len, remain);
            return;
        }
        switch(packet_type){
            case 200:
                ctx->sr_count++;
                break;
            case 201:
                updateRtcpReceiverReport(clientinfo, ctx, p, packet_len, report_count);
                break;
            case 202:
                ctx->sdes_count++;
                break;
            case 203:
                ctx->bye_count++;
                break;
            default:
                break;
        }
        p += packet_len;
        remain -= packet_len;
    }
    if (remain != 0) {
        LOG_DEBUG("Ignored truncated RTCP common header remaining_bytes=%d", remain);
    }
}
/** @brief 将交织帧按协商通道交给 RTCP 解析。 */
void rtcpHandleInterleaved(struct rtsp_client *clientinfo, uint8_t channel, const uint8_t *payload, int payload_len){
    if (clientinfo == NULL || clientinfo->stream == NULL) {
        LOG_ERROR("Failed to handle interleaved RTCP: client or stream is missing");
        return;
    }
    struct RtcpReceiverContext *ctx = selectRtcpRxContextByChannel(clientinfo, channel);
    if (ctx == NULL) {
        LOG_DEBUG("Ignored interleaved RTCP on an unnegotiated channel fd=%llu channel=%u",
                  (unsigned long long)clientinfo->transport.control, (unsigned)channel);
        return;
    }
    rtcpHandlePacket(clientinfo, ctx, payload, payload_len);
}
/** @brief 根据 UDP 套接字所属轨道确定初始反馈归属。 */
void rtcpHandleUdp(struct rtsp_client *clientinfo, RtspTrack track, const uint8_t *payload, int payload_len){
    if (clientinfo == NULL || clientinfo->stream == NULL || (unsigned int)track >= RTSP_TRACK_COUNT) {
        LOG_ERROR("Failed to handle UDP RTCP: missing client or stream, or invalid track=%d", track);
        return;
    }
    struct RtcpReceiverContext *ctx = &clientinfo->media[track].receiver;
    rtcpHandlePacket(clientinfo, ctx, payload, payload_len);
}
