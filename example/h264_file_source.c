/**
 * @file h264_file_source.c
 * @brief 按访问单元读取 H.264 Annex B 文件，并为新播放连接提供带参数集的 IDR。
 *
 * 启动时用文件偏移建立索引。播放时只读取当次需要提交的一帧。
 * 帧序号决定 PTS，循环文件或跳到关键帧时媒体时间轴继续递增。
 */
#include "h264_file_source.h"
#include "platform/mthread.h"
#include "platform/rtsp_result.h"
#include "protocol/common.h"
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

#define H264_FRAME_PERIOD_MS 40U /* 文件示例的 25 fps 发送周期。 */
#define H264_FILE_INITIAL_UNITS 256U /* 首次分配的访问单元索引容量。 */

/* 使用平台的 64 位文件位置，避免大文件的绝对偏移被截断。 */
#ifdef _WIN32
#define h264FileSeek _fseeki64
#define h264FileTell _ftelli64
#else
#define h264FileSeek fseeko
#define h264FileTell ftello
#endif

enum {
    H264_NAL_SLICE = 1,
    H264_NAL_PARTITION_A = 2,
    H264_NAL_IDR = 5,
    H264_NAL_SEI = 6,
    H264_NAL_SPS = 7,
    H264_NAL_PPS = 8,
    H264_NAL_AUD = 9
};

typedef enum {
    H264_NAL_ERROR = -1, /* 文件读取失败或 NAL 头不完整。 */
    H264_NAL_EOF = 0,    /* 已扫描到文件末尾。 */
    H264_NAL_READY = 1   /* 已定位下一个 NAL 的文件偏移。 */
} H264NalReadResult;

struct H264AccessUnit {
    int64_t offset; /* 包含 Annex B 起始码的文件绝对偏移。 */
    int size;       /* 整个访问单元的字节数。 */
};

typedef struct {
    int64_t offset;
    int type;
    bool first_slice; /* first_mb_in_slice 等于 0。 */
} H264FileNal;

/**
 * @brief 扫描下一个 Annex B 起始码和切片首字段。
 * @note 只读取建立索引所需的 NAL 头。访问单元的实际负载在发送时读取。
 */
static H264NalReadResult readNextNal(FILE *file, H264FileNal *nal) {
    int zero_count = 0;
    int byte;
    while ((byte = fgetc(file)) != EOF) {
        if (byte == 1 && zero_count >= 2) {
            int64_t header_offset = h264FileTell(file);
            int header = fgetc(file);
            if (header_offset < 0 || header == EOF) return H264_NAL_ERROR;

            nal->offset = header_offset - zero_count - 1;
            nal->type = header & 0x1f;
            nal->first_slice = false;
            if (nal->type == H264_NAL_SLICE || nal->type == H264_NAL_PARTITION_A || nal->type == H264_NAL_IDR) {
                int slice_header = fgetc(file);
                if (slice_header == EOF) return H264_NAL_ERROR;
                /* Exp-Golomb 编码的 0 以 1 开头，可直接判断首切片。 */
                nal->first_slice = (slice_header & 0x80) != 0;
            }
            return H264_NAL_READY;
        }
        zero_count = byte == 0 ? (zero_count < 3 ? zero_count + 1 : zero_count) : 0;
    }
    return ferror(file) ? H264_NAL_ERROR : H264_NAL_EOF;
}

/** @brief 判断当前 NAL 是否属于后一访问单元。 */
static bool startsAccessUnit(const H264FileNal *nal) {
    return nal->first_slice ||
           (nal->type >= H264_NAL_SEI && nal->type <= H264_NAL_AUD) ||
           (nal->type >= 14 && nal->type <= 18);
}

/** @brief 追加文件索引，并记录第一个自带 SPS/PPS 的 IDR 访问单元。 */
static int appendAccessUnit(H264FileSource *source, int64_t start, int64_t end, bool can_start) {
    if (end <= start || end - start > INT_MAX) return RTSP_RESULT_ERROR;

    if (source->unit_count == source->unit_capacity) {
        size_t capacity = source->unit_capacity ? source->unit_capacity * 2 : H264_FILE_INITIAL_UNITS;
        if (capacity <= source->unit_capacity || capacity > SIZE_MAX / sizeof(*source->units)) {
            return RTSP_RESULT_ERROR;
        }
        struct H264AccessUnit *units = realloc(source->units, capacity * sizeof(*units));
        if (units == NULL) return RTSP_RESULT_ERROR;
        source->units = units;
        source->unit_capacity = capacity;
    }

    int size = (int)(end - start);
    if (can_start && source->first_keyframe == SIZE_MAX) source->first_keyframe = source->unit_count;
    if ((size_t)size > source->max_unit_size) source->max_unit_size = (size_t)size;
    source->units[source->unit_count++] = (struct H264AccessUnit){start, size};
    return RTSP_RESULT_OK;
}

/** @brief 将参数集、SEI 和同一画面的多个切片纳入同一个访问单元。 */
static int indexAccessUnits(H264FileSource *source) {
    H264FileNal nal;
    H264NalReadResult result = readNextNal(source->file, &nal);
    if (result != H264_NAL_READY) return RTSP_RESULT_ERROR;

    int64_t start = nal.offset;
    bool has_picture = false;
    bool has_sps = false;
    bool has_pps = false;
    bool has_idr = false;
    do {
        if (has_picture && startsAccessUnit(&nal)) {
            if (appendAccessUnit(source, start, nal.offset, has_sps && has_pps && has_idr) < 0) {
                return RTSP_RESULT_ERROR;
            }
            /* 新访问单元从前缀 NAL 开始，参数集跟随接下来的画面发送。 */
            start = nal.offset;
            has_picture = has_sps = has_pps = has_idr = false;
        }
        has_sps |= nal.type == H264_NAL_SPS;
        has_pps |= nal.type == H264_NAL_PPS;
        has_idr |= nal.type == H264_NAL_IDR;
        has_picture |= nal.type >= H264_NAL_SLICE && nal.type <= H264_NAL_IDR;
        result = readNextNal(source->file, &nal);
    } while (result == H264_NAL_READY);

    if (result == H264_NAL_ERROR) return RTSP_RESULT_ERROR;
    if (has_picture) {
        return appendAccessUnit(source, start, h264FileTell(source->file), has_sps && has_pps && has_idr);
    }
    return RTSP_RESULT_OK;
}

int h264FileSourceOpen(H264FileSource *source, const char *path) {
    *source = (H264FileSource){0};
    atomic_init(&source->stopping, false);
    atomic_init(&source->restart_requested, false);
    source->first_keyframe = SIZE_MAX;
    source->file = fopen(path, "rb");
    if (source->file == NULL) {
        fprintf(stderr, "Failed to open the H.264 input\n");
        return RTSP_RESULT_ERROR;
    }
    if (indexAccessUnits(source) < 0 || source->first_keyframe == SIZE_MAX) {
        fprintf(stderr, "Failed to index H.264 input: expected an Annex B IDR with SPS and PPS\n");
        h264FileSourceClose(source);
        return RTSP_RESULT_ERROR;
    }
    source->frame = malloc(source->max_unit_size);
    if (source->frame == NULL) {
        fprintf(stderr, "Failed to allocate the H.264 access unit buffer\n");
        h264FileSourceClose(source);
        return RTSP_RESULT_ERROR;
    }
    return RTSP_RESULT_OK;
}

void h264FileSourceClose(H264FileSource *source) {
    if (source->file != NULL) fclose(source->file);
    free(source->units);
    free(source->frame);
}

void h264FileSourceOnPlay(RtspStream *stream, void *userdata) {
    (void)stream;
    H264FileSource *source = userdata;
    atomic_store_explicit(&source->restart_requested, true, memory_order_relaxed);
}

/** @brief 读取用于发送节拍的单调毫秒时间。 */
static uint64_t playbackTimeMs(void) {
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000U + (uint64_t)now.tv_nsec / 1000000U;
}

void *h264FileSourceSend(void *arg) {
    H264FileSource *source = arg;
    size_t index = source->first_keyframe;
    uint64_t next_ms = playbackTimeMs();
    uint64_t pts_us = getTimeMs() * 1000ULL;

    while (!atomic_load_explicit(&source->stopping, memory_order_relaxed)) {
        /* PLAY 只请求重新起播。视频线程在自己的发送节拍切到带参数集的 IDR。 */
        if (atomic_exchange_explicit(&source->restart_requested, false, memory_order_relaxed)) {
            index = source->first_keyframe;
        }
        const struct H264AccessUnit *unit = &source->units[index];
        if (h264FileSeek(source->file, unit->offset, SEEK_SET) != 0 ||
            fread(source->frame, 1, (size_t)unit->size, source->file) != (size_t)unit->size) {
            fprintf(stderr, "Failed to read the indexed H.264 access unit\n");
            break;
        }

        RtspMediaFrame frame = {source->frame, unit->size, pts_us};
        if (rtspStreamSendVideoFrame(source->stream, &frame) < 0) {
            fprintf(stderr, "Failed to submit the H.264 access unit\n");
            break;
        }
        /* 换 GOP 或文件回绕时保留媒体时间轴。每帧 40 ms 对应 3600 个 RTP tick。 */
        pts_us += H264_FRAME_PERIOD_MS * 1000U;
        if (++index == source->unit_count) index = source->first_keyframe;

        next_ms += H264_FRAME_PERIOD_MS;
        uint64_t now = playbackTimeMs();
        if (next_ms > now) {
            m_sleep((int)(next_ms - now));
        } else {
            /* 处理超时后从当前时刻继续，避免追赶节拍时集中送帧。 */
            next_ms = now;
        }
    }
    return NULL;
}
