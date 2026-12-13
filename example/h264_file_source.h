/**
 * @file h264_file_source.h
 * @brief 两个文件示例共用的 H.264 Annex B 视频生产者。
 */
#ifndef RTSP_EXAMPLE_H264_FILE_SOURCE_H
#define RTSP_EXAMPLE_H264_FILE_SOURCE_H

#include "rtsp_server_api.h"
#include <stdatomic.h>
#include <stdio.h>

struct H264AccessUnit;

/** @brief 文件索引和送帧线程状态，由示例程序持有。 */
typedef struct {
    FILE *file;
    struct H264AccessUnit *units;
    size_t unit_count;
    size_t unit_capacity;
    size_t first_keyframe;
    size_t max_unit_size;
    uint8_t *frame;
    RtspStream *stream;
    atomic_bool stopping;
    atomic_bool restart_requested;
} H264FileSource;

/** @brief 打开并索引码流，成功后由调用方绑定 stream 并启动送帧线程。 */
int h264FileSourceOpen(H264FileSource *source, const char *path);

/** @brief 在送帧线程和 PLAY 回调均结束后释放文件及缓冲区。 */
void h264FileSourceClose(H264FileSource *source);

/** @brief 首次 PLAY 通知送帧线程在下一个节拍发布可独立解码的 IDR。 */
void h264FileSourceOnPlay(RtspStream *stream, void *userdata);

/** @brief 线程入口，按 25 fps 循环提交完整访问单元。 */
void *h264FileSourceSend(void *arg);

#endif
