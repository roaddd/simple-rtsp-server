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
    auto session = setupVideo(fd, url, "RTP/AVP/TCP;unicast;interleaved=0-1");
    if (session.empty()) {
        return {};
    }
    auto response = sessionRequest(fd, url, session, "PLAY", 2);
    return response.find("200 OK") != std::string::npos ? session : std::string();
}

/** @brief 在有限时间内等待握手线程注册或 IO 线程移除客户端。 */
bool waitForClientCount(RtspStream *stream, int expected_count) {
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + std::chrono::seconds(2);
    do {
        if (rtspStreamGetClientCount(stream) == expected_count) {
            return true;
        }
#ifdef _WIN32
        Sleep(5);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif
    } while (Clock::now() < deadline);
    return rtspStreamGetClientCount(stream) == expected_count;
}

/**
 * @brief 在两秒内读到通道 0 上带 marker 的 RTP 包。
 * @param fd 协商过视频 TCP 交织传输的客户端连接。
 * @param received 跨调用保留的字节缓冲。消费完整交织帧，保留之后的数据。
 */
void receiveVideoFrame(SocketFd fd, std::vector<uint8_t> &received) {
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + std::chrono::seconds(2);
    for (;;) {
        while (received.size() >= 4) {
            // TCP 交织头为 [$ 1B][通道 1B][包长 2B，大端]，之后才是 RTP 或 RTCP 包体。
            ASSERT_EQ('$', received[0]);
            size_t length = (static_cast<size_t>(received[2]) << 8) | received[3];
            if (received.size() < length + 4) {
                break;
            }

            // 视频 RTP 走通道 0。交织帧偏移 5 对应 RTP 偏移 1，最高位是 marker。
            // 通道 1 的 RTCP 也按交织帧消费，使它不会影响本次视频帧的结束判断。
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

/**
 * @brief 验证不再读取的客户端触发队列超限时，健康端仍可持续收帧。
 * @details 两个客户端在各自 TCP 连接上完成 SETUP/PLAY。逐帧断言提交调用
 *          低于 250 ms，健康端读到对应的 marker。最终观看数由 2 降为 1。
 */
TEST_F(RtspTcpTransport, NonReadingClientCannotBlockFrameSubmissionOrAnotherViewer) {
    auto stream = registerVideoStream("live");
    ASSERT_NE(nullptr, stream);
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));

    // 缩小慢端接收缓冲。它收完 PLAY 响应后保持连接打开，但不再读取交织帧。
    auto slow = connectToLoopback(port, 4096);
    auto healthy = connectToLoopback(port);
    ASSERT_TRUE(slow.valid());
    ASSERT_TRUE(healthy.valid());
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";
    ASSERT_FALSE(play(slow.get(), url).empty());
    ASSERT_FALSE(play(healthy.get(), url).empty());
    // 收到 PLAY 成功响应时，客户端已加入媒体流。
    ASSERT_TRUE(waitForClientCount(stream, 2));

    // 每帧用 128 KiB 的合成 IDR NAL 触发 H.264 FU-A 分片。健康端每轮读到 marker 再提交下一帧，
    // 慢端持续累积待发送字节。计时只包围送帧接口，接收等待由另一条断言处理。
    std::vector<uint8_t> data(128 * 1024, 0x55);
    data[0] = 0x65;
    std::vector<uint8_t> received;
    for (int frame_number = 0; frame_number < 64; ++frame_number) {
        SCOPED_TRACE(frame_number);
        RtspMediaFrame frame = {data.data(), static_cast<int>(data.size()),
                                static_cast<uint64_t>(frame_number) * 40000};
        auto start = std::chrono::steady_clock::now();
        ASSERT_EQ(0, rtspStreamSendVideoFrame(stream, &frame));
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(250));
        ASSERT_NO_FATAL_FAILURE(receiveVideoFrame(healthy.get(), received));
    }

    // 积压超限只断开慢客户端，正常客户端保留到服务器停止。
    EXPECT_TRUE(waitForClientCount(stream, 1));
    rtspStopServer();
    EXPECT_EQ(0, rtspStreamGetClientCount(stream));
}

/**
 * @brief 验证播放中的 TCP 连接先收到 TEARDOWN 响应再关闭。
 * @details 通过 CSeq=3 将 200 OK 和本次 TEARDOWN 对应。随后直接读到 EOF
 *          才表示连接在本次协议交互中关闭。
 */
TEST_F(RtspTcpTransport, TeardownReplyIsDeliveredBeforeClosingTheClient) {
    auto stream = registerVideoStream("live");
    ASSERT_NE(nullptr, stream);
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
