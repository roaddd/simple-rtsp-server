/**
 * @file udp_transport_test.cpp
 * @brief 通过控制连接协商 UDP 传输，校验收到的 H.264 RTP 数据。
 */
#include "rtsp_test_fixture.h"
#include <cstring>

namespace rtsp_test {
namespace {

using RtspUdpTransport = RtspTest;

/** @brief 绑定本机 UDP 端口并保持套接字打开，确保协商后可立即收包。 */
Socket bindUdpReceiver(int &port) {
    Socket receiver(socket(AF_INET, SOCK_DGRAM, 0));
    auto address = loopbackAddress(0);
    if (!receiver.valid() ||
        bind(receiver.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        return Socket();
    }
#ifdef _WIN32
    int size = sizeof(address);
#else
    socklen_t size = sizeof(address);
#endif
    if (getsockname(receiver.get(), reinterpret_cast<sockaddr *>(&address), &size) != 0) {
        return Socket();
    }
    port = ntohs(address.sin_port);
    return receiver;
}

/** @brief 收取一个 RTP 包，验证包头、时间戳与载荷，并输出序号。 */
void expectVideoPacket(SocketFd fd, const uint8_t *payload, size_t payload_size,
                       bool last_packet, uint16_t &sequence) {
    ASSERT_GT(waitReadable(fd, std::chrono::seconds(2)), 0);
    uint8_t bytes[2048];
    int count = recv(fd, reinterpret_cast<char *>(bytes), sizeof(bytes), 0);
    constexpr size_t header_size = 12;
    ASSERT_EQ(static_cast<int>(header_size + payload_size), count);
    EXPECT_EQ(0x80, bytes[0]);
    EXPECT_EQ(96 | (last_packet ? 0x80 : 0), bytes[1]);
    sequence = static_cast<uint16_t>((bytes[2] << 8) | bytes[3]);
    uint32_t timestamp;
    std::memcpy(&timestamp, bytes + 4, sizeof(timestamp));
    EXPECT_EQ(90000U, ntohl(timestamp));
    EXPECT_EQ(0, std::memcmp(payload, bytes + header_size, payload_size));
}

/** @brief 验证 UDP 视频从 SETUP、PLAY、收取同一帧的 RTP 包到 TEARDOWN 的完整流程。 */
TEST_F(RtspUdpTransport, PlaysH264OnNegotiatedUdpPort) {
    auto stream = rtspAddStream("live");
    ASSERT_NE(nullptr, stream);
    ASSERT_EQ(0, rtspStreamAddVideo(stream, VIDEO_H264));
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));

    int rtp_port = 0;
    int rtcp_port = 0;
    auto rtp = bindUdpReceiver(rtp_port);
    auto rtcp = bindUdpReceiver(rtcp_port);
    auto control = connectToLoopback(port);
    ASSERT_TRUE(rtp.valid());
    ASSERT_TRUE(rtcp.valid());
    ASSERT_TRUE(control.valid());
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";
    auto session = setupVideo(control.get(), url, "RTP/AVP/UDP;unicast;client_port=" +
                              std::to_string(rtp_port) + "-" + std::to_string(rtcp_port));
    ASSERT_FALSE(session.empty());
    ASSERT_EQ(0U, sessionRequest(control.get(), url, session, "PLAY", 2).find("RTSP/1.0 200 OK\r\n"));

    // 控制请求由接管后的 IO 线程处理，确保送帧前客户端已经加入媒体流。
    ASSERT_EQ(0U, sessionRequest(control.get(), url, session, "OPTIONS", 3).find("RTSP/1.0 200 OK\r\n"));
    uint8_t access_unit[] = {0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x65, 0xe0};
    RtspMediaFrame frame = {access_unit, sizeof(access_unit), 1000000};
    ASSERT_EQ(0, rtspStreamSendVideoFrame(stream, &frame));

    const uint8_t first_payload[] = {0x67, 0x42};
    const uint8_t last_payload[] = {0x65, 0xe0};
    uint16_t first_sequence = 0;
    uint16_t last_sequence = 0;
    ASSERT_NO_FATAL_FAILURE(expectVideoPacket(rtp.get(), first_payload, sizeof(first_payload), false, first_sequence));
    ASSERT_NO_FATAL_FAILURE(expectVideoPacket(rtp.get(), last_payload, sizeof(last_payload), true, last_sequence));
    EXPECT_EQ(static_cast<uint16_t>(first_sequence + 1), last_sequence);

    ASSERT_EQ(0U, sessionRequest(control.get(), url, session, "TEARDOWN", 4).find("RTSP/1.0 200 OK\r\n"));
    ASSERT_GT(waitReadable(control.get(), std::chrono::seconds(2)), 0);
    char byte;
    EXPECT_EQ(0, recv(control.get(), &byte, 1, 0));
}

}  // namespace
}  // namespace rtsp_test
