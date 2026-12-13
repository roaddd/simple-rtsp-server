/**
 * @file rtsp_client_media.c
 * @brief 观看端轨道的 RTP 发送状态、时间戳换算和 RTCP Sender Report。
 */
#include "server/rtsp_stream.h"
#include "platform/rtsp_result.h"
#include "logger.h"

#include <stdatomic.h>

/* 成功发送后到下一次尝试报告的最小间隔，单位毫秒。 */
#define RTCP_SR_INTERVAL_MS 5000

/** @brief 为每条实际协商的轨道分配独立的 RTP 源标识。 */
void rtspClientPrepareMedia(struct rtsp_client *client) {
    if (client == NULL || client->stream == NULL) {
        LOG_ERROR("Failed to prepare RTSP client media: client or stream is missing");
        return;
    }
    static atomic_uint seed = ATOMIC_VAR_INIT(0x13572468U);
    memset(client->media, 0, sizeof(client->media));
    for (size_t i = 0; i < RTSP_TRACK_COUNT; ++i) {
        if (!client->transport.tracks[i].configured) continue;

        uint32_t ssrc = atomic_fetch_add_explicit(&seed, 0x9e3779b9U, memory_order_relaxed);
        ssrc ^= (uint32_t)getTimeMs();
        ssrc ^= (uint32_t)client->transport.control;
        ssrc ^= ssrc << 13;
        ssrc ^= ssrc >> 17;
        ssrc ^= ssrc << 5;
        client->media[i].source.ssrc = ssrc != 0 ? ssrc : 1;
    }
    rtpPacerInit(&client->video_pacer);
    rtpPacerSetRate(&client->video_pacer, client->stream->video_pacing_rate_bps);
}

/**
 * @brief 在成功提交 RTP 后生成轨道的 RTCP Sender Report。
 * @details 首次发送后可立即生成 SR。后续送帧触发检查，达到间隔后才再次发送。
 *
 * 不带接收报告块的 SR 共 28 字节，多字节字段均为大端。
 *   0～3     公共头，V=2，报告块数为 0，PT=200，长度字段为 6（7 个 32 位字减 1）
 *   4～7     发送源 SSRC
 *   8～15    NTP 时间戳，秒和小数各占 32 位
 *   16～19   同次报告对应的 RTP 时钟值
 *   20～23   已提交的 RTP 包计数
 *   24～27   已提交的 RTP 负载字节数
 */
static void reportSender(const RtpSender *sender, RtspTrackState *state) {
    uint64_t now = getTimeMs();
    if (state->last_sr_time_ms != 0 && now - state->last_sr_time_ms < RTCP_SR_INTERVAL_MS) return;
    uint64_t ntp = getNtpTimestamp64();
    if (ntp == RTSP_TIME_UNAVAILABLE) return;

    const uint32_t words[] = {
        htonl(0x80c80006U),                     /* V=2，PT=200，SR 不带接收报告块。 */
        htonl(state->source.ssrc),
        htonl((uint32_t)(ntp >> 32)),
        htonl((uint32_t)ntp),
        htonl(sender->timestamp),
        htonl(state->source.packet_count),
        htonl(state->source.octet_count),
    };
    if (rtspTransportSendPacket(sender->transport, sender->track, 1, words, sizeof(words)) > 0) {
        state->last_sr_time_ms = now;
    }
}

/** @brief 将微秒 PTS 换成轨道时钟，保留 RTP 时间戳的自然回绕。 */
static uint32_t frameTimestamp(uint64_t pts_us, uint32_t clock_rate) {
    return (uint32_t)((pts_us / 1000000U) * clock_rate +
                      ((pts_us % 1000000U) * clock_rate) / 1000000U);
}

/**
 * @brief 用该观看端的轨道状态打包并提交一帧媒体。
 * @param client 已完成 PLAY 接管的观看连接。
 * @param track 目标媒体轨道，须已通过 SETUP 才会发送。
 * @param frame 编码帧和微秒 PTS，调用期间借用。
 * @note 调用者持有流锁。视频时钟为 90 kHz，音频时钟取注册采样率。
 */
void rtspClientSendFrame(struct rtsp_client *client, RtspTrack track, const RtspMediaFrame *frame) {
    if (client == NULL || client->stream == NULL || frame == NULL ||
        (unsigned int)track >= RTSP_TRACK_COUNT) {
        LOG_ERROR("Failed to submit frame to RTSP client: missing client, stream or frame, or invalid track");
        return;
    }
    if (!client->transport.tracks[track].configured) return;

    RtspStream *stream = client->stream;
    int video = track == RTSP_TRACK_VIDEO;
    uint32_t clock = video ? 90000U : (uint32_t)stream->audio.sample_rate;
    if (clock == 0) {
        LOG_ERROR("Failed to submit frame to RTSP client: track clock rate is zero track=%d fd=%llu",
                  track, (unsigned long long)client->transport.control);
        return;
    }

    RtspTrackState *state = &client->media[track];
    RtpSender sender = {
        .transport = &client->transport,
        .track = track,
        .source = &state->source,
        .pacer = video ? &client->video_pacer : NULL,
        .timestamp = frameTimestamp(frame->pts_us, clock),
        .payload_type = video ? RTP_PAYLOAD_TYPE_H26X :
                        stream->audio.codec == AUDIO_AAC ? RTP_PAYLOAD_TYPE_AAC : RTP_PAYLOAD_TYPE_PCMA,
    };
    int result = video ? rtpSendVideo(&sender, stream->video_codec, frame) :
                        rtpSendAudio(&sender, stream->audio.codec, frame);
    if (result == RTSP_RESULT_OK) reportSender(&sender, state);
}
