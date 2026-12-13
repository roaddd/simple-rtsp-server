/**
 * @file rtsp_sdp.c
 * @brief 将注册的音视频轨道写成 DESCRIBE 响应使用的 SDP。
 */
#include "common.h"
#include "platform/rtsp_result.h"
#include "logger.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

typedef struct {
    char *next;
    size_t available;
} SdpOutput;

/** @brief 向输出追加完整字段，超出缓冲区时返回负值。 */
static int appendSdp(SdpOutput *output, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int count = vsnprintf(output->next, output->available, format, args);
    va_end(args);
    if (count < 0 || (size_t)count >= output->available) {
        LOG_ERROR("Failed to format RTSP SDP: formatting error or insufficient output space format_result=%d remaining_capacity=%zu",
                  count, output->available);
        return RTSP_RESULT_ERROR;
    }
    output->next += count;
    output->available -= (size_t)count;
    return RTSP_RESULT_OK;
}

/** @brief 生成 AAC 的两字节 AudioSpecificConfig，调用方以十六进制写入 SDP。 */
static unsigned int aacConfig(const RtspAudioTrackConfig *audio) {
    static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                22050, 16000, 12000, 11025, 8000, 7350};
    int rate = audio->sample_rate;
    if (audio->profile == 4 || audio->profile == 28) {
        /* HE-AAC 用兼容 AAC-LC 的核心配置，核心采样率是输出采样率的一半。 */
        rate /= 2;
    }
    unsigned int index = 4;
    for (unsigned int i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i) {
        if (rates[i] == rate) {
            index = i;
            break;
        }
    }
    unsigned int object_type = 2;
    if (audio->profile >= 0 && audio->profile <= 3) object_type = (unsigned int)audio->profile + 1U;
    unsigned int channel_config = audio->channels == 8 ? 7U : (unsigned int)audio->channels;
    if (audio->profile == 28) channel_config /= 2;
    /* AudioSpecificConfig 两字节从高位到低位依次为对象类型 5 位、频率索引 4 位、
     * 声道配置 4 位和本实现留零的 3 位。例如 AAC-LC/22050 Hz/4 声道写作 13a0。 */
    return (object_type << 11) | (index << 7) | ((channel_config & 15U) << 3);
}

/** @brief 追加视频 RTP 负载映射和 SETUP 使用的 track0 地址。 */
static int appendVideo(SdpOutput *output, enum VIDEO_e video) {
    if (video == VIDEO_NONE) return RTSP_RESULT_OK;
    int payload = RTP_PAYLOAD_TYPE_H26X;
    if (appendSdp(output, "m=video 0 RTP/AVP %d\r\na=rtpmap:%d %s/90000\r\n",
                  payload, payload, video == VIDEO_H264 ? "H264" : "H265") < 0) return RTSP_RESULT_ERROR;
    /* packetization-mode 属于 H.264 的 fmtp，H.265 轨道不使用该属性。 */
    if (video == VIDEO_H264 &&
        appendSdp(output, "a=fmtp:%d packetization-mode=1\r\n", payload) < 0) return RTSP_RESULT_ERROR;
    return appendSdp(output, "a=control:track0\r\n");
}

/** @brief 追加音频 RTP 时钟、AAC 专用参数及 SETUP 使用的 track1 地址。 */
static int appendAudio(SdpOutput *output, const RtspAudioTrackConfig *audio) {
    if (audio->codec == AUDIO_NONE) return RTSP_RESULT_OK;
    int payload = audio->codec == AUDIO_AAC ? RTP_PAYLOAD_TYPE_AAC : RTP_PAYLOAD_TYPE_PCMA;
    if (appendSdp(output, "m=audio 0 RTP/AVP %d\r\na=rtpmap:%d %s/%d/%d\r\n", payload, payload,
                  audio->codec == AUDIO_AAC ? "MPEG4-GENERIC" : "PCMA",
                  audio->sample_rate, audio->channels) < 0) return RTSP_RESULT_ERROR;
    if (audio->codec == AUDIO_AAC &&
        appendSdp(output, "a=fmtp:%d streamtype=5;profile-level-id=1;mode=AAC-hbr;config=%04x;"
                  "sizelength=13;indexlength=3;indexdeltalength=3\r\n", payload, aacConfig(audio)) < 0) return RTSP_RESULT_ERROR;
    return appendSdp(output, "a=control:track1\r\n");
}

/**
 * @brief 写入 SDP 会话信息和已配置轨道。
 * @param buffer 用于返回 SDP 文本的缓冲区。
 * @param capacity 输出缓冲容量，包含结尾 NUL。
 * @param local_ip 控制连接的本地 IPv4 地址。
 * @param video 视频轨道编码，无视频时传 VIDEO_NONE。
 * @param audio 音频轨道配置。
 * @return 成功返回 0，缓冲空间不足时返回负值。
 */
int rtspWriteSdp(char *buffer, size_t capacity, const char *local_ip, enum VIDEO_e video,
                 const RtspAudioTrackConfig *audio) {
    if (buffer == NULL || local_ip == NULL || audio == NULL) {
        LOG_ERROR("Failed to write SDP: output buffer, local address or audio configuration is null");
        return RTSP_RESULT_ERROR;
    }
    SdpOutput output = {buffer, capacity};
    /* 会话级 a=control:* 对应整流控制。媒体级 a=control:track0/track1 供各轨道 SETUP。 */
    if (appendSdp(&output, "v=0\r\no=- 9%ld 1 IN IP4 %s\r\nc=IN IP4 %s\r\n"
                  "t=0 0\r\na=control:*\r\n", (long)time(NULL), local_ip, local_ip) < 0) return RTSP_RESULT_ERROR;
    if (appendVideo(&output, video) < 0) return RTSP_RESULT_ERROR;
    return appendAudio(&output, audio);
}
