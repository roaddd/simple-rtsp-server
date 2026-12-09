/**
 * @file tcp_transport_test.cpp
 * @brief 使用本机 TCP 连接验证交织媒体传输和有序关闭。
 */
#include "rtsp_test_fixture.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <thread>
#endif
#include <vector>

namespace rtsp_test {
namespace {

using RtspTcpTransport = RtspTest;

/** @brief 通过 SETUP 和 PLAY 建立 TCP 交织传输，返回后续请求使用的会话标识。 */
std::string play(SocketFd fd, const std::string &url) {
    auto setup = request(fd, "SETUP " + url + "/track0 RTSP/1.0\r\nCSeq: 1\r\n"
                         "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
    auto begin = setup.find("Session: ");
    if (setup.find("200 OK") == std::string::npos || begin == std::string::npos) {
        return {};
    }
    begin += sizeof("Session: ") - 1;
    auto session = setup.substr(begin, setup.find("\r\n", begin) - begin);
    auto response = request(fd, "PLAY " + url + " RTSP/1.0\r\nCSeq: 2\r\nSession: " + session + "\r\n\r\n");
    return response.find("200 OK") != std::string::npos ? session : std::string();
}

/** @brief 在有限时间内等待握手线程注册或 IO 线程移除客户端。 */
bool waitForClientCount(void *stream, int expected_count) {
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + std::chrono::seconds(2);
    do {
        if (rtspSessionGetClientNum(stream) == expected_count) {
            return true;
        }
#ifdef _WIN32
        Sleep(5);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif
    } while (Clock::now() < deadline);
    return rtspSessionGetClientNum(stream) == expected_count;
}

/** @brief 接收交织包直到视频 RTP marker 置位，保留尚未收齐的数据。 */
void receiveVideoFrame(SocketFd fd, std::vector<uint8_t> &received) {
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + std::chrono::seconds(2);
    for (;;) {
        while (received.size() >= 4) {
            ASSERT_EQ('$', received[0]);
            size_t length = (static_cast<size_t>(received[2]) << 8) | received[3];
            if (received.size() < length + 4) {
                break;
            }

            // 交织通道 0 承载视频 RTP，marker 表示这个访问单元的最后一包。
            bool frame_end = received[1] == 0 && length >= 12 && (received[5] & 0x80);
            received.erase(received.begin(), received.begin() + length + 4);
            if (frame_end) {
                return;
            }
        }

        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        ASSERT_GT(remaining.count(), 0);
        ASSERT_GT(waitReadable(fd, remaining), 0);
        uint8_t bytes[65536];
        int count = recv(fd, reinterpret_cast<char *>(bytes), sizeof(bytes), 0);
        ASSERT_GT(count, 0);
        received.insert(received.end(), bytes, bytes + count);
    }
}

/** @brief 慢客户端积压时，媒体提交及时返回，健康客户端仍持续收到完整视频帧。 */
TEST_F(RtspTcpTransport, NonReadingClientCannotBlockFrameSubmissionOrAnotherViewer) {
    auto stream = rtspAddSession("live");
    ASSERT_NE(nullptr, stream);
    ASSERT_EQ(0, sessionAddVideo(stream, VIDEO_H264));
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));

    auto slow = connectToLoopback(port, 4096);
    auto healthy = connectToLoopback(port);
    ASSERT_TRUE(slow.valid());
    ASSERT_TRUE(healthy.valid());
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";
    ASSERT_FALSE(play(slow.get(), url).empty());
    ASSERT_FALSE(play(healthy.get(), url).empty());
    // PLAY 响应发出后，握手线程才会完成客户端注册。
    ASSERT_TRUE(waitForClientCount(stream, 2));

    // 使用需要 FU-A 分片的 IDR NALU，验证正常客户端每帧都能收到最后一个 RTP 包。
    std::vector<uint8_t> data(128 * 1024, 0x55);
    data[0] = 0x65;
    std::vector<uint8_t> received;
    for (int frame_number = 0; frame_number < 64; ++frame_number) {
        SCOPED_TRACE(frame_number);
        RtspMediaFrame frame = {data.data(), static_cast<int>(data.size()),
                                static_cast<uint64_t>(frame_number) * 40000};
        auto start = std::chrono::steady_clock::now();
        ASSERT_EQ(0, sessionSendVideoFrame(stream, &frame));
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(250));
        ASSERT_NO_FATAL_FAILURE(receiveVideoFrame(healthy.get(), received));
    }

    // 积压超限只断开慢客户端，正常客户端保留到服务器停止。
    EXPECT_TRUE(waitForClientCount(stream, 1));
    rtspStopServer();
    EXPECT_EQ(0, rtspSessionGetClientNum(stream));
}

/** @brief 客户端收到完整 TEARDOWN 响应后，能在服务器继续运行时读到连接 EOF。 */
TEST_F(RtspTcpTransport, TeardownReplyIsDeliveredBeforeClosingTheClient) {
    auto stream = rtspAddSession("live");
    ASSERT_NE(nullptr, stream);
    ASSERT_EQ(0, sessionAddVideo(stream, VIDEO_H264));
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));

    auto client = connectToLoopback(port);
    ASSERT_TRUE(client.valid());
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";
    auto session = play(client.get(), url);
    ASSERT_FALSE(session.empty());
    auto response = request(client.get(), "TEARDOWN " + url + " RTSP/1.0\r\nCSeq: 3\r\nSession: " +
                            session + "\r\n\r\n");
    ASSERT_EQ(0U, response.find("RTSP/1.0 200 OK\r\n"));
    EXPECT_NE(std::string::npos, response.find("\r\nCSeq: 3\r\n"));

    // 在服务器仍运行时等待关闭，防止停服动作掩盖 TEARDOWN 未关闭连接的问题。
    ASSERT_GT(waitReadable(client.get(), std::chrono::seconds(2)), 0);
    char byte;
    EXPECT_EQ(0, recv(client.get(), &byte, 1, 0));
}

}  // namespace
}  // namespace rtsp_test
