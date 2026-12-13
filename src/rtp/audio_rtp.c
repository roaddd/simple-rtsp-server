/**
 * @file audio_rtp.c
 * @brief AAC 和 PCMA 只描述编码负载，统一交由 RTP 发送层封包。
 */
#include "rtp.h"
#include "platform/rtsp_result.h"
#include "logger.h"

/**
 * @brief 将一个 AAC AU 或一段 PCMA 编码数据提交为一个 RTP 包。
 * @param sender 已绑定目标轨道及本次 RTP 时间戳的发送上下文。
 * @param codec 音频轨道编码，仅处理 AAC 和 PCMA。
 * @param frame 原始 AAC AU 或 PCMA 字节，AAC 输入从编码负载开始，调用方先剥离 ADTS。
 * @return 成功提交返回 0。编码不支持、AU 超长或发送失败时返回负值。
 *
 * AAC-hbr 单 AU 的 RTP 负载布局
 *   RTP 偏移 12～13   AU-headers-length，大端值 0x0010，表示随后 AU 头为 16 位
 *   RTP 偏移 14～15   [AU-size 13 位][AU-index 3 位]，长度按字节计，单 AU 索引为 0
 *   RTP 偏移 16 起    原始 AAC AU
 *
 * PCMA 的 RTP 负载从偏移 12 开始，直接复制输入字节。
 */
int rtpSendAudio(const RtpSender *sender, enum AUDIO_e codec, const RtspMediaFrame *frame) {
    if (sender == NULL || frame == NULL || frame->data == NULL || frame->data_len <= 0) {
        LOG_ERROR("Failed to packetize audio: sender or frame data is missing");
        return RTSP_RESULT_ERROR;
    }
    size_t size = (size_t)frame->data_len;
    RtpPayload audio = {NULL, 0, frame->data, size, 1};
    if (codec == AUDIO_AAC) {
        if (size > 0x1fffU) {
            LOG_DEBUG("Failed to packetize AAC: AU size exceeds 13-bit AU-size field bytes=%zu", size);
            return RTSP_RESULT_ERROR;
        }
        /* AU-size 占 16 位字段的高 13 位，因此左移 3 位后按大端序存放。 */
        uint8_t au_header[] = {0, 16, (uint8_t)(size >> 5), (uint8_t)(size << 3)};
        audio.prefix = au_header;
        audio.prefix_size = sizeof(au_header);
        return rtpSendPacket(sender, &audio);
    }
    if (codec == AUDIO_PCMA) return rtpSendPacket(sender, &audio);
    LOG_ERROR("Failed to packetize audio: unsupported codec=%d", codec);
    return RTSP_RESULT_ERROR;
}
