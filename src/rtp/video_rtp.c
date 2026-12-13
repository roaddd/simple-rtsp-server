/**
 * @file video_rtp.c
 * @brief H.264/H.265 共用 Annex-B 切分和 RTP 分片循环。
 */
#include "rtp.h"
#include "platform/rtsp_result.h"
#include "logger.h"

/* 单包编码负载预算，分片时包含 FU 前缀，RTP 固定头由发送层另加。 */
#define RTP_VIDEO_PAYLOAD_LIMIT 1400

typedef struct {
    const uint8_t *data;
    size_t size;
} VideoNal;

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t offset;
    int annex_b;
} AnnexBReader;

/**
 * @brief 在 Annex-B 字节流中查找下一个三字节或四字节起始码。
 * @param start 输出起始码自身的偏移。
 * @return 返回起始码之后的偏移。找不到时返回 size，start 也设为 size。
 */
static size_t findStartCode(const uint8_t *data, size_t size, size_t offset, size_t *start) {
    while (offset + 2 < size) {
        if (data[offset] == 0 && data[offset + 1] == 0) {
            if (data[offset + 2] == 1) {
                *start = offset;
                return offset + 3;
            }
            if (offset + 3 < size && data[offset + 2] == 0 && data[offset + 3] == 1) {
                *start = offset;
                return offset + 4;
            }
        }
        ++offset;
    }
    *start = size;
    return size;
}

/** @brief 读取下一个非空 NAL；无起始码的输入作为一个原始 NAL。 */
static VideoNal readNal(AnnexBReader *reader) {
    while (reader->offset < reader->size) {
        size_t begin = reader->offset;
        size_t end = reader->size;
        if (reader->annex_b) {
            reader->offset = findStartCode(reader->data, reader->size, begin, &end);
            while (end > begin && reader->data[end - 1] == 0) --end;
        } else {
            reader->offset = reader->size;
        }
        if (end > begin) return (VideoNal){reader->data + begin, end - begin};
    }
    return (VideoNal){0};
}

/**
 * @brief 依据负载预算，以单 NAL 包或 FU 分片包发送一个 NAL。
 * @param nal 含原始 NAL 头的完整单元，切分 Annex-B 时已剥离起始码。
 * @param last_nal 为真时，仅将本 NAL 的最后一个 RTP 包标记为访问单元结束。
 * @return 成功返回 0，NAL 头无效或发送失败时返回负值。
 *
 * RTP 固定头之后的负载形态
 *   单 NAL   [原始 NAL 头][原始 NAL 数据]
 *   H.264   [FU 指示字节，类型 28][FU 头 1B][分片字节]
 *   H.265   [负载头 2B，类型 49][FU 头 1B][分片字节]
 *
 * FU 头的高两位分别为 S/E。剩余位携带原始 NAL 类型，H.264 的 FU 头 bit 5 保留为 0。
 * 分片从原始 NAL 头之后起算，FU 头负责携带重组所需的信息。
 */
static int sendNal(const RtpSender *sender, enum VIDEO_e codec, VideoNal nal, int last_nal) {
    size_t header_size = codec == VIDEO_H264 ? 1 : 2;
    if (nal.size < header_size) {
        LOG_DEBUG("Failed to packetize video: truncated NAL header codec=%d nal_bytes=%zu", codec, nal.size);
        return RTSP_RESULT_ERROR;
    }
    if (nal.size <= RTP_VIDEO_PAYLOAD_LIMIT) {
        RtpPayload single = {NULL, 0, nal.data, nal.size, last_nal};
        return rtpSendPacket(sender, &single);
    }

    uint8_t prefix[3];
    size_t prefix_size = header_size + 1;
    uint8_t nal_type;
    if (codec == VIDEO_H264) {
        nal_type = nal.data[0] & 0x1f;
        prefix[0] = (nal.data[0] & 0xe0) | 28; /* FU-A */
    } else {
        nal_type = (nal.data[0] >> 1) & 0x3f;
        prefix[0] = (nal.data[0] & 0x81) | (49 << 1); /* FU */
        prefix[1] = nal.data[1];
    }

    for (size_t offset = header_size; offset < nal.size;) {
        size_t remaining = nal.size - offset;
        size_t limit = RTP_VIDEO_PAYLOAD_LIMIT - prefix_size;
        size_t count = remaining < limit ? remaining : limit;
        int last_fragment = count == remaining;
        prefix[prefix_size - 1] = (uint8_t)(nal_type |
                                          (offset == header_size ? 0x80 : 0) |
                                          (last_fragment ? 0x40 : 0));
        RtpPayload fragment = {prefix, prefix_size, nal.data + offset, count, last_nal && last_fragment};
        if (rtpSendPacket(sender, &fragment) < 0) return RTSP_RESULT_ERROR;
        offset += count;
    }
    return RTSP_RESULT_OK;
}

/** @brief 提交一个视频访问单元，整帧共用时间戳，最后一包才设置 marker。 */
int rtpSendVideo(const RtpSender *sender, enum VIDEO_e codec, const RtspMediaFrame *frame) {
    if (sender == NULL || frame == NULL || frame->data == NULL || frame->data_len <= 0) {
        LOG_ERROR("Failed to packetize video: sender or frame data is missing");
        return RTSP_RESULT_ERROR;
    }
    if (codec != VIDEO_H264 && codec != VIDEO_H265) {
        LOG_ERROR("Failed to packetize video: unsupported codec=%d", codec);
        return RTSP_RESULT_ERROR;
    }
    size_t size = (size_t)frame->data_len;
    size_t start;
    size_t offset = findStartCode(frame->data, size, 0, &start);
    AnnexBReader reader = {frame->data, size, start < size ? offset : 0, start < size};
    VideoNal current = readNal(&reader);
    if (current.size == 0) {
        LOG_DEBUG("Failed to packetize video: access unit has no valid NAL units input_bytes=%zu", size);
        return RTSP_RESULT_ERROR;
    }

    do {
        /* 向前读取下一个 NAL，只有当前 NAL 是访问单元末尾时才允许置位 marker。 */
        VideoNal next = readNal(&reader);
        if (sendNal(sender, codec, current, next.size == 0) < 0) return RTSP_RESULT_ERROR;
        current = next;
    } while (current.size != 0);
    return RTSP_RESULT_OK;
}
