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

/**
 * @brief 校验一个 UDP 数据报内的完整 H.264 单 NAL RTP 包。
 * @param fd SETUP 中声明的客户端视频 RTP 套接字。
 * @param payload 预期的 NAL 字节，从 NAL 头开始。
 * @param payload_size 预期的 NAL 字节数。
 * @param last_packet 为真时，断言 RTP marker 置位。
 * @param sequence 输出 16 位 RTP 序号，用于和同帧的另一包比较。
 */
void expectVideoPacket(SocketFd fd, const uint8_t *payload, size_t payload_size,
                       bool last_packet, uint16_t &sequence) {
    ASSERT_GT(waitReadable(fd, std::chrono::seconds(2)), 0);
    uint8_t bytes[2048];
    int count = recv(fd, reinterpret_cast<char *>(bytes), sizeof(bytes), 0);
    /*
     * UDP 数据报从 RTP 偏移 0 开始。
     *   0       0x80 表示 V=2，P/X/CC 均为 0
     *   1       [M 1 位][PT 7 位]，本例 PT=96
     *   2～3    序号，16 位大端
     *   4～7    时间戳，32 位大端。本例 PTS=1 秒，对应视频 90000 tick
     *   8～11   SSRC
     *   12 起   预期的完整 NAL，包含 1 字节 H.264 NAL 头
     */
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

/**
 * @brief 验证 H.264 从 UDP SETUP、PLAY、接收 RTP 到 TEARDOWN 的流程。
 * @details RTSP 仍通过 TCP 控制连接。SETUP 的 client_port 声明本地 RTP 和 RTCP
 *          接收端口。本例从 RTP 端验证媒体，并通过 TCP 验证 TEARDOWN 响应和 EOF。
 */
TEST_F(RtspUdpTransport, PlaysH264OnNegotiatedUdpPort) {
    auto stream = registerVideoStream("live");
    ASSERT_NE(nullptr, stream);
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));

    // 先绑定两个接收端口并保留套接字，再向服务器提供 client_port=RTP端口-RTCP端口。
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
    // 同一访问单元由两个带 00 00 00 01 起始码的 NAL 组成。接收端预期每个 NAL 各占一包。
    uint8_t access_unit[] = {0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x65, 0xe0};
    RtspMediaFrame frame = {access_unit, sizeof(access_unit), 1000000};
    ASSERT_EQ(0, rtspStreamSendVideoFrame(stream, &frame));

    const uint8_t first_payload[] = {0x67, 0x42};
    const uint8_t last_payload[] = {0x65, 0xe0};
    // 两个 RTP 包共用时间戳，末包置位 marker，序号连续递增并允许 16 位回绕。
    uint16_t first_sequence = 0;
    uint16_t last_sequence = 0;
    ASSERT_NO_FATAL_FAILURE(expectVideoPacket(rtp.get(), first_payload, sizeof(first_payload), false, first_sequence));
    ASSERT_NO_FATAL_FAILURE(expectVideoPacket(rtp.get(), last_payload, sizeof(last_payload), true, last_sequence));
    EXPECT_EQ(static_cast<uint16_t>(first_sequence + 1), last_sequence);

    // 停止播放通过 TCP 发送。先收完整 200 OK，随后控制连接应返回 EOF。
    ASSERT_EQ(0U, sessionRequest(control.get(), url, session, "TEARDOWN", 4).find("RTSP/1.0 200 OK\r\n"));
    ASSERT_GT(waitReadable(control.get(), std::chrono::seconds(2)), 0);
    char byte;
    EXPECT_EQ(0, recv(control.get(), &byte, 1, 0));
}

}  // namespace
}  // namespace rtsp_test
