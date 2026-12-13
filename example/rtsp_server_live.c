/**
 * @file rtsp_server_live.c
 * @brief 从 H.264 Annex B 文件读取完整视频访问单元并发布为 RTSP 流。
 */
#include "h264_file_source.h"
#include "platform/mthread.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#define SERVER_IP   "0.0.0.0"
#define SERVER_PORT 8554
#define USER        "admin"
#define PASSWORD    "123456"

/**
 * @brief 初始化模块、注册 H.264 轨道并运行示例服务。
 * @param argc 参数数量。
 * @param argv 鉴权开关和 H.264 Annex B 文件路径。
 * @return 服务正常退出时返回成功，初始化或启动失败时返回失败。
 */
int main(int argc, char *argv[]) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <auth:0|1> <h264-file>\n", argv[0]);
        return EXIT_FAILURE;
    }

    H264FileSource video;
    if (h264FileSourceOpen(&video, argv[2]) < 0) return EXIT_FAILURE;
    if (rtspModuleInit() < 0) {
        h264FileSourceClose(&video);
        return EXIT_FAILURE;
    }

    RtspStreamConfig stream_config = RTSP_STREAM_CONFIG_INIT;
    stream_config.stream_path = "live";
    stream_config.video_codec = VIDEO_H264;
    stream_config.on_play = h264FileSourceOnPlay;
    stream_config.userdata = &video;
    video.stream = rtspRegisterStream(&stream_config);
    if (video.stream == NULL) {
        rtspModuleDel();
        h264FileSourceClose(&video);
        return EXIT_FAILURE;
    }

    mthread_t video_thread;
    if (mthread_create(&video_thread, NULL, h264FileSourceSend, &video) != 0) {
        fprintf(stderr, "Failed to start the H.264 producer\n");
        rtspModuleDel();
        h264FileSourceClose(&video);
        return EXIT_FAILURE;
    }

    printf("rtsp://%s:%d/live\n", SERVER_IP, SERVER_PORT);
    int result = rtspStartServer(atoi(argv[1]), SERVER_IP, SERVER_PORT, USER, PASSWORD);

    /* 等待送帧线程及 PLAY 回调退出后，再释放文件和回调上下文。 */
    atomic_store_explicit(&video.stopping, true, memory_order_relaxed);
    mthread_join(video_thread, NULL);
    rtspModuleDel();
    h264FileSourceClose(&video);
    return result < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}
