/**
 * @file rtsp_server_live_av.c
 * @brief 从 H.264 和 AAC 文件供帧，并发布到同一条 RTSP 流。
 */
#include "h264_file_source.h"
#include "protocol/common.h"
#include "platform/mthread.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SERVER_IP   "0.0.0.0"
#define SERVER_PORT 8554
#define USER        "admin"
#define PASSWORD    "123456"

#define ADTS_HEADER_SIZE 7U /* ADTS 的基础头部长度，不含 CRC。 */
#define AAC_SEND_PERIOD_MS 23 /* 44.1 kHz AAC-LC 示例的近似送帧间隔。 */

typedef struct adts_header_info_st {
    // fixed
    unsigned int syncword;
    unsigned int id;
    unsigned int layer;
    unsigned int protection_absent;
    unsigned int profile;
    unsigned int sampling_frequency_index;
    unsigned int private_bit;
    unsigned int channel_configuration;
    unsigned int original_copy;
    unsigned int home;
    // variable
    unsigned int copyright_identification_bit;
    unsigned int copyright_identification_start;
    unsigned int aac_frame_length;
    unsigned int adts_buffer_fullness;
    unsigned int number_of_raw_data_block_in_frame;
}adts_header_info;
static int parseAdtsHeader(uint8_t *in, int len, adts_header_info *res){
    memset(res, 0, sizeof(*res));
    if(len < 7){
        return -1;
    }
    if ((in[0] == 0xFF) && ((in[1] & 0xF0) == 0xF0)){ // syncword
        res->id = (in[1] & 0x08) >> 3;
        res->layer = (in[1] & 0x06) >> 1;
        res->protection_absent = in[1] & 0x01;
        res->profile = (in[2] & 0xc0) >> 6;
        res->sampling_frequency_index = (in[2] & 0x3c) >> 2;
        res->private_bit = (in[2] & 0x02) >> 1;
        res->channel_configuration = ((in[2] & 0x01) << 2) | ((in[3] & 0xc0) >> 6);
        res->original_copy = (in[3] & 0x20) >> 5;
        res->home = (in[3] & 0x10) >> 4;

        res->copyright_identification_bit = (in[3] & 0x08) >> 3;
        res->copyright_identification_start = (in[3] & 0x04) >> 2;
        res->aac_frame_length = ((((in[3]) & 0x03) << 11) |
                               ((in[4] & 0xFF) << 3) |
                               (in[5] & 0xE0) >> 5);
        res->adts_buffer_fullness = ((in[5] & 0x1f) << 6 |
                                   (in[6] & 0xfc) >> 2);
        res->number_of_raw_data_block_in_frame = (in[6] & 0x03);
        return 0;
    } 
    else{
        return -1;
    }
    return 0;
}

typedef struct {
    FILE *file;
    RtspStream *stream;
    atomic_bool stopping;
} AacFileSource;

/**
 * @brief 循环读取 AAC 文件并提交去掉 ADTS 头的音频访问单元。
 * @param arg 调用方保留至线程结束的音频来源。
 * @return 线程结束时返回 NULL。
 */
static void *sendAudioDataThd(void *arg) {
    AacFileSource *source = arg;
    uint8_t frame[4 * 1024];

    while (!atomic_load_explicit(&source->stopping, memory_order_relaxed)) {
        size_t header_bytes = fread(frame, 1, ADTS_HEADER_SIZE, source->file);
        if (header_bytes == 0 && feof(source->file)) {
            if (fseek(source->file, 0, SEEK_SET) != 0) {
                fprintf(stderr, "Failed to rewind the AAC input\n");
                break;
            }
            header_bytes = fread(frame, 1, ADTS_HEADER_SIZE, source->file);
        }
        adts_header_info header;
        if (header_bytes != ADTS_HEADER_SIZE || parseAdtsHeader(frame, (int)header_bytes, &header) != 0) {
            fprintf(stderr, "Failed to read the AAC ADTS header\n");
            break;
        }

        /* ADTS CRC 属于传输头，读取后从交给库的 AAC 负载中剔除。 */
        size_t crc_bytes = header.protection_absent ? 0U : 2U;
        size_t adts_size = ADTS_HEADER_SIZE + crc_bytes;
        if (header.aac_frame_length <= adts_size ||
            header.aac_frame_length - adts_size > sizeof(frame)) {
            fprintf(stderr, "Invalid AAC access unit size\n");
            break;
        }
        size_t payload_size = header.aac_frame_length - adts_size;
        if (fread(frame, 1, crc_bytes, source->file) != crc_bytes ||
            fread(frame, 1, payload_size, source->file) != payload_size) {
            fprintf(stderr, "Failed to read the AAC access unit\n");
            break;
        }

        RtspMediaFrame media = {frame, (int)payload_size, getTimeMs() * 1000ULL};
        if (rtspStreamSendAudioFrame(source->stream, &media) < 0) {
            fprintf(stderr, "Failed to submit the AAC access unit\n");
            break;
        }
        m_sleep(AAC_SEND_PERIOD_MS);
    }
    return NULL;
}

/**
 * @brief 注册 H.264/AAC 轨道，再启动两个媒体生产线程和 RTSP 服务。
 * @param argc 参数数量。
 * @param argv 鉴权开关、H.264 Annex B 文件路径和 AAC ADTS 文件路径。
 * @return 服务正常退出时返回成功，初始化或启动失败时返回失败。
 */
int main(int argc, char *argv[]) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <auth:0|1> <h264-file> <aac-file>\n", argv[0]);
        return EXIT_FAILURE;
    }

    H264FileSource video;
    if (h264FileSourceOpen(&video, argv[2]) < 0) return EXIT_FAILURE;
    AacFileSource audio = {0};
    atomic_init(&audio.stopping, false);
    audio.file = fopen(argv[3], "rb");
    if (audio.file == NULL) {
        fprintf(stderr, "Failed to open the AAC input\n");
        h264FileSourceClose(&video);
        return EXIT_FAILURE;
    }

    int result = EXIT_FAILURE;
    if (rtspModuleInit() < 0) goto close_inputs;

    RtspStreamConfig stream_config = RTSP_STREAM_CONFIG_INIT;
    stream_config.stream_path = "live";
    stream_config.video_codec = VIDEO_H264;
    stream_config.audio.codec = AUDIO_AAC;
    stream_config.audio.profile = 1;
    stream_config.audio.sample_rate = 44100;
    stream_config.audio.channels = 2;
    stream_config.on_play = h264FileSourceOnPlay;
    stream_config.userdata = &video;
    video.stream = rtspRegisterStream(&stream_config);
    if (video.stream == NULL) goto close_module;
    audio.stream = video.stream;

    mthread_t video_thread;
    if (mthread_create(&video_thread, NULL, h264FileSourceSend, &video) != 0) {
        fprintf(stderr, "Failed to start the H.264 producer\n");
        goto close_module;
    }
    mthread_t audio_thread;
    if (mthread_create(&audio_thread, NULL, sendAudioDataThd, &audio) != 0) {
        fprintf(stderr, "Failed to start the AAC producer\n");
        goto stop_video;
    }

    printf("rtsp://%s:%d/live\n", SERVER_IP, SERVER_PORT);
    if (rtspStartServer(atoi(argv[1]), SERVER_IP, SERVER_PORT, USER, PASSWORD) == 0) {
        result = EXIT_SUCCESS;
    }

    atomic_store_explicit(&audio.stopping, true, memory_order_relaxed);
    mthread_join(audio_thread, NULL);
stop_video:
    atomic_store_explicit(&video.stopping, true, memory_order_relaxed);
    mthread_join(video_thread, NULL);
close_module:
    /* 等待在途 PLAY 回调退出后再关闭文件并释放回调上下文。 */
    rtspModuleDel();
close_inputs:
    fclose(audio.file);
    h264FileSourceClose(&video);
    return result;
}
