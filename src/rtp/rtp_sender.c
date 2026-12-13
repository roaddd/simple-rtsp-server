/**
 * @file rtp_sender.c
 * @brief 统一序列化 RTP 头、发送完整数据报并记录发送量。
 */
#include "rtp.h"
#include "platform/rtsp_result.h"
#include "logger.h"

/**
 * @brief 序列化 RTP 固定头，拼接编码专用前缀和负载后交给轨道传输。
 * @param sender 本帧的目标轨道、时钟和该观看端独立的 RTP 源状态。
 * @param payload 编码负载及可选前缀。字节只在本次调用期间借用。
 * @return 成功提交返回 0，包长、分配或传输失败时返回负值。
 * @note TCP 成功表示整包入队。序号、包数和负载字节统计仅在传输层接受后推进。
 *
 * RTP 包偏移
 *   0       [V 2 位][P 1 位][X 1 位][CC 4 位]，本实现只置 V=2
 *   1       [M 1 位][PT 7 位]，分别为 marker 和负载类型
 *   2～3    16 位序号，逐包递增
 *   4～7    32 位 RTP 时间戳，同一输入帧的所有分包共用
 *   8～11   32 位同步源标识 SSRC
 *   12 起   [可选的编码专用前缀][编码负载]
 *
 * 多字节头字段统一使用大端序。
 */
int rtpSendPacket(const RtpSender *sender, const RtpPayload *payload) {
    /* 前缀和数据分段在长度为零时可以为空。 */
    if (sender == NULL || sender->source == NULL || sender->transport == NULL || payload == NULL ||
        (payload->prefix_size != 0 && payload->prefix == NULL) ||
        (payload->size != 0 && payload->data == NULL)) {
        LOG_ERROR("Failed to packetize RTP: sender or payload is incomplete");
        return RTSP_RESULT_ERROR;
    }
    const size_t limit = 65535U - RTP_HEADER_SIZE;
    if (payload->prefix_size > limit || payload->size > limit - payload->prefix_size) {
        LOG_DEBUG("Failed to packetize RTP: payload exceeds limit track=%d prefix_bytes=%zu payload_bytes=%zu",
                  sender->track, payload->prefix_size, payload->size);
        return RTSP_RESULT_ERROR;
    }

    size_t payload_size = payload->prefix_size + payload->size;
    size_t packet_size = RTP_HEADER_SIZE + payload_size;
    uint8_t small[1500];
    uint8_t *packet = packet_size <= sizeof(small) ? small : malloc(packet_size);
    if (packet == NULL) {
        LOG_ERROR("Failed to allocate RTP packet buffer track=%d bytes=%zu", sender->track, packet_size);
        return RTSP_RESULT_ERROR;
    }

    RtpSource *source = sender->source;
    packet[0] = RTP_VERSION << 6;
    packet[1] = (uint8_t)(sender->payload_type | (payload->marker ? 0x80 : 0));
    packet[2] = (uint8_t)(source->sequence >> 8);
    packet[3] = (uint8_t)source->sequence;
    uint32_t network_timestamp = htonl(sender->timestamp);
    uint32_t network_ssrc = htonl(source->ssrc);
    memcpy(packet + 4, &network_timestamp, sizeof(network_timestamp));
    memcpy(packet + 8, &network_ssrc, sizeof(network_ssrc));
    if (payload->prefix_size != 0) memcpy(packet + RTP_HEADER_SIZE, payload->prefix, payload->prefix_size);
    if (payload->size != 0) {
        memcpy(packet + RTP_HEADER_SIZE + payload->prefix_size, payload->data, payload->size);
    }

    int written = rtspTransportSendPacket(sender->transport, sender->track, 0, packet, packet_size);
    if (packet != small) free(packet);
    if (written == 0) {
        LOG_WARN("Failed to submit RTP packet: transport accepted zero bytes track=%d packet_bytes=%zu",
                 sender->track, packet_size);
    }
    if (written <= 0) return RTSP_RESULT_ERROR;
    ++source->sequence;
    ++source->packet_count;
    /* RTCP Sender Report 的 octet count 以 RTP 负载为单位，包含编码前缀。 */
    source->octet_count += (uint32_t)payload_size;
    if (sender->pacer != NULL) rtpPacerRecordPacket(sender->pacer, (uint32_t)written);
    return RTSP_RESULT_OK;
}
