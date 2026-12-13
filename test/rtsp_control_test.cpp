/**
 * @file rtsp_control_test.cpp
 * @brief 验证 RTSP 控制消息的分段接收、连续处理和轨道协商。
 */
#include "rtsp_test_fixture.h"

namespace rtsp_test {
namespace {

using RtspControl = RtspTest;

/**
 * @brief 验证 PLAY 前后使用同一条 TCP 字节流，并按消息边界依次响应。
 * @details SETUP 后先写入完整 PLAY（CSeq=2）和缺 3 字节正文的
 *          SET_PARAMETER（CSeq=3）。待 PLAY 完成再补正文并紧接 OPTIONS（CSeq=4）。
 *          期望 CSeq=2 先返回，3 在正文齐全后才返回，4 排在 3 后。
 */
TEST_F(RtspControl, ProcessesSplitAndPipelinedRequestsAcrossPlay) {
    auto stream = registerVideoStream("live");
    ASSERT_NE(nullptr, stream);
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));
    auto client = connectToLoopback(port);
    ASSERT_TRUE(client.valid());
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";
    auto session = setupVideo(client.get(), url, "RTP/AVP/TCP;unicast;interleaved=0-1");
    ASSERT_FALSE(session.empty());

    // 第一批字节包含 [PLAY 完整消息][SET_PARAMETER 头部][正文 ab]。
    // 小写 content-length 也应被识别。声明的 5 字节正文仍缺 3 字节。
    auto play = "PLAY " + url + " RTSP/1.0\r\nCSeq: 2\r\nSession: " + session + "\r\n\r\n";
    auto parameter = "SET_PARAMETER " + url + " RTSP/1.0\r\nCSeq: 3\r\nSession: " + session +
                     "\r\ncontent-length: 5\r\n\r\nab";
    auto response = request(client.get(), play + parameter);
    ASSERT_EQ(0U, response.find("RTSP/1.0 200 OK\r\n"));
    EXPECT_NE(std::string::npos, response.find("\r\nCSeq: 2\r\n"));
    EXPECT_EQ(std::string::npos, response.find("\r\nCSeq: 3\r\n"));
    EXPECT_EQ(1, rtspStreamGetClientCount(stream));
    EXPECT_EQ(0, waitReadable(client.get(), std::chrono::milliseconds(30)));

    // 第二批字节包含 [剩余正文 cde][OPTIONS 完整消息]。正文齐全后，解析应继续到下一条请求。
    auto options = "OPTIONS " + url + " RTSP/1.0\r\nCSeq: 4\r\n\r\n";
    ASSERT_TRUE(sendBytes(client.get(), "cde" + options));
    auto replies = readResponses(client.get(), 2);
    auto first = replies.find("\r\nCSeq: 3\r\n");
    auto second = replies.find("\r\nCSeq: 4\r\n");
    ASSERT_NE(std::string::npos, first);
    ASSERT_NE(std::string::npos, second);
    EXPECT_LT(first, second);
}

/**
 * @brief 验证 TCP 通道冲突返回 461，随后可以在同一 Session 上重试。
 * @details 视频已占用 0/1，第一次音频 SETUP 的 1/2 与视频 RTCP 通道冲突。
 *          改为 2/3 后应返回 200 OK 并回显该通道对，随后同一 Session 可以 PLAY。
 */
TEST_F(RtspControl, OverlappingTrackChannelsCanBeRenegotiated) {
    RtspStreamConfig config = RTSP_STREAM_CONFIG_INIT;
    config.stream_path = "live";
    config.video_codec = VIDEO_H264;
    config.audio.codec = AUDIO_PCMA;
    config.audio.sample_rate = 8000;
    config.audio.channels = 1;
    ASSERT_NE(nullptr, rtspRegisterStream(&config));
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));
    auto client = connectToLoopback(port);
    ASSERT_TRUE(client.valid());
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";
    auto session = setupVideo(client.get(), url, "RTP/AVP/TCP;unicast;interleaved=0-1");
    ASSERT_FALSE(session.empty());

    // 音频 RTP 试图使用已经分给视频 RTCP 的通道 1。预期 461 Unsupported Transport。
    auto overlap = request(client.get(), "SETUP " + url + "/track1 RTSP/1.0\r\nCSeq: 2\r\nSession: " +
                            session + "\r\nTransport: RTP/AVP/TCP;unicast;interleaved=1-2\r\n\r\n");
    EXPECT_EQ(0U, overlap.find("RTSP/1.0 461 "));
    // 在原控制连接及原 Session 上发送新的 SETUP，验证协商失败后可以就地恢复。
    auto retry = request(client.get(), "SETUP " + url + "/track1 RTSP/1.0\r\nCSeq: 3\r\nSession: " +
                          session + "\r\nTransport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n");
    ASSERT_EQ(0U, retry.find("RTSP/1.0 200 OK\r\n"));
    EXPECT_NE(std::string::npos, retry.find("interleaved=2-3"));
    EXPECT_EQ(0U, sessionRequest(client.get(), url, session, "PLAY", 4).find("RTSP/1.0 200 OK\r\n"));
}

}  // namespace
}  // namespace rtsp_test
