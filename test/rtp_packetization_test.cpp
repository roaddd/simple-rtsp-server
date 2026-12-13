/**
 * @file rtp_packetization_test.cpp
 * @brief 通过协商后的 TCP 交织轨道验证 H.265 分片和 AAC 负载。
 */
#include "rtsp_test_fixture.h"

namespace rtsp_test {
namespace {

using RtspPacketization = RtspTest;

/** @brief 在两秒内读取指定字节数，连接中断或超时则返回空字符串。 */
std::string readBytes(SocketFd fd, size_t size) {
    std::string bytes(size, '\0');
    size_t offset = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (offset < size) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0 || waitReadable(fd, remaining) <= 0) return {};
        int count = recv(fd, &bytes[offset], static_cast<int>(size - offset), 0);
        if (count <= 0) return {};
        offset += static_cast<size_t>(count);
    }
    return bytes;
}

/**
 * @brief 读取并校验 TCP 交织帧头，返回帧内的 RTP 或 RTCP 包。
 * @param fd 承载 RTSP 请求和交织帧的同一条 TCP 连接。
 * @param channel SETUP 协商得到的 RTP 或 RTCP 通道号。
 * @return 包体从偏移 0 开始，读取失败、头部无效或通道号不匹配时返回空字符串。
 *
 * TCP 交织帧的字节布局
 *   0      '$'（0x24），标记交织帧起点
 *   1      交织通道号
 *   2～3   包体长度，16 位大端整数，仅计 RTP 或 RTCP 包的字节数
 *   4 起   完整 RTP 或 RTCP 包
 *
 * 本函数读掉外层 4 字节头后返回包体。后续的 RTP 字节下标均从包体起点计算。
 */
std::string readInterleaved(SocketFd fd, unsigned int channel) {
    auto header = readBytes(fd, 4);
    if (header.size() != 4 || header[0] != '$' || static_cast<uint8_t>(header[1]) != channel) return {};
    size_t size = (static_cast<uint8_t>(header[2]) << 8) | static_cast<uint8_t>(header[3]);
    return readBytes(fd, size);
}

/**
 * @brief 校验 H.265/AAC 的 SDP 字段，以及 TCP 交织帧中的通道号、RTP 负载类型和包格式。
 * @details 先 DESCRIBE 获取双轨 SDP，再 SETUP 视频取得 Session，复用该 Session
 *          SETUP 音频，最后对整条流发起 PLAY。所有请求和交织帧共用同一条 TCP 连接。
 *          视频 RTP/RTCP 使用通道 0/1，音频 RTP/RTCP 使用通道 2/3。
 *          SDP 和实际 RTP 包分别与预期的 PT=96/97 对照。SETUP 校验两条轨道的请求成功，
 *          通道号在读取视频 RTP、视频 RTCP Sender Report 和音频 RTP 时校验。
 */
TEST_F(RtspPacketization, DescribesAndSendsH265AndAacOnSeparateChannels) {
    RtspStreamConfig config = RTSP_STREAM_CONFIG_INIT;
    config.stream_path = "av";
    config.video_codec = VIDEO_H265;
    config.audio = {AUDIO_AAC, 1, 22050, 4};
    auto stream = rtspRegisterStream(&config);
    ASSERT_NE(nullptr, stream);
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));
    auto client = connectToLoopback(port);
    ASSERT_TRUE(client.valid());
    auto fd = client.get();
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/av";

    // DESCRIBE 请求整条流的 SDP。TCP 可以分段到达，按 Content-Length 收齐正文后再校验。
    auto sdp = request(fd, "DESCRIBE " + url + " RTSP/1.0\r\nCSeq: 0\r\n\r\n");
    const std::string length_header = "\r\nContent-Length: ";
    auto length_at = sdp.find(length_header);
    auto header_end = sdp.find("\r\n\r\n");
    ASSERT_NE(std::string::npos, length_at);
    ASSERT_NE(std::string::npos, header_end);
    size_t length = std::stoul(sdp.substr(length_at + length_header.size()));
    ASSERT_LE(length, 1024U);
    size_t received = sdp.size() - (header_end + 4);
    if (received < length) sdp += readBytes(fd, length - received);
    ASSERT_EQ(length, sdp.size() - (header_end + 4));

    // SDP 声明视频 PT=96、时钟 90 kHz，音频 PT=97、采样率 22050 Hz、4 声道。
    // config=13a0 是 AAC AudioSpecificConfig 的十六进制文本，对象类型 2（AAC-LC）、
    // 采样率索引 7（22050 Hz）、声道配置 4。选用含字母的值，也能识别误按十进制输出的问题。
    EXPECT_NE(std::string::npos, sdp.find("a=rtpmap:96 H265/90000"));
    EXPECT_NE(std::string::npos, sdp.find("a=rtpmap:97 MPEG4-GENERIC/22050/4"));
    EXPECT_NE(std::string::npos, sdp.find("config=13a0;"));

    // 首次 SETUP 请求 /av/track0，期望 200 OK。setupVideo 从响应头提取 Session。
    auto session = setupVideo(fd, url, "RTP/AVP/TCP;unicast;interleaved=0-1");
    ASSERT_FALSE(session.empty());

    // SETUP /av/track1 时携带同一个 Session，将音频通道 2/3 加入这次播放。
    auto audio_setup = request(fd, "SETUP " + url + "/track1 RTSP/1.0\r\nCSeq: 2\r\nSession: " + session +
                               "\r\nTransport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n");
    ASSERT_EQ(0U, audio_setup.find("RTSP/1.0 200 OK\r\n"));

    // PLAY 使用整条流地址 /av 和同一个 Session，收到 200 OK 后开始提交媒体帧。
    ASSERT_EQ(0U, sessionRequest(fd, url, session, "PLAY", 3).find("RTSP/1.0 200 OK\r\n"));

    /*
     * 本用例的音视频 RTP 包均使用 12 字节固定头。多字节整数使用大端序。
     *
     * RTP 偏移   字段
     *   0        [V 2 位][P 1 位][X 1 位][CC 4 位]
     *            本例 V=2，P=0（填充）、X=0（头扩展）、CC=0（CSRC 数量）
     *   1        [M 1 位][PT 7 位]。M 是 marker，PT 是 RTP 负载类型
     *   2～3     序列号 sequence number
     *   4～7     RTP 时间戳 timestamp
     *   8～11    同步源标识 SSRC
     *   12 起    编解码负载，从 TCP 交织帧开头计算时对应偏移 16
     */

    // 输入是一个 1502 字节的合成 H.265 NAL，前 2 字节为 NAL 头，类型为 19。
    // 它超过当前 RTP 视频负载上限，预期在通道 0 收到两个 FU（分片单元）。
    std::string nal(1502, '\xab');
    nal[0] = '\x26';
    nal[1] = '\x01';
    RtspMediaFrame video = {reinterpret_cast<uint8_t *>(&nal[0]), static_cast<int>(nal.size()), 1000000};
    ASSERT_EQ(0, rtspStreamSendVideoFrame(stream, &video));
    auto first = readInterleaved(fd, 0);
    auto last = readInterleaved(fd, 0);
    ASSERT_GT(first.size(), 15U);
    ASSERT_GT(last.size(), 15U);

    /*
     * H.265 FU 包布局，每行偏移均从 RTP 包起算
     *   0～11    RTP 固定头。M/PT 字节首包为 0x60，尾包为 0xe0
     *   12～13   H.265 负载头 [F 1 位][Type 6 位][LayerId 6 位][TID 3 位]
     *            FU 的 Type=49。本例首字节为 0x62
     *   14       FU 头 [S 1 位][E 1 位][原始 NAL 类型 6 位]
     *            首包为 0x93（S=1，类型 19），尾包为 0x53（E=1，类型 19）
     *   15 起    当前分片的数据，从原始 NAL 的 2 字节头之后切分
     *
     * S/E 标识 NAL 分片边界。M 标识访问单元的最后一个 RTP 包，本例恰好是尾分片。
     */
    EXPECT_EQ(96U, static_cast<uint8_t>(first[1]));
    EXPECT_EQ(0xe0U, static_cast<uint8_t>(last[1]));
    EXPECT_EQ(98U, static_cast<uint8_t>(first[12]));
    EXPECT_EQ(0x93U, static_cast<uint8_t>(first[14]));
    EXPECT_EQ(0x53U, static_cast<uint8_t>(last[14]));

    // 偏移 4～11 为 RTP 时间戳和 SSRC，同一 NAL 的两个分片应一致。
    // 拼接两个包偏移 15 起的分片字节，应恢复原始 NAL 中 2 字节头之后的负载。
    EXPECT_EQ(first.substr(4, 8), last.substr(4, 8));
    EXPECT_EQ(nal.substr(2), first.substr(15) + last.substr(15));

    // 视频分片之后，通道 1 应收到 28 字节的 RTCP Sender Report。
    // RTCP 偏移 1 是包类型，200 表示 Sender Report。当前 SR 不带接收报告块。
    auto video_sr = readInterleaved(fd, 1);
    ASSERT_EQ(28U, video_sr.size());
    EXPECT_EQ(200U, static_cast<uint8_t>(video_sr[1]));

    // 提交一个包含 3 字节编码负载的合成 AAC 访问单元（AU），从音频 RTP 通道 2 读取。
    uint8_t encoded[] = {0x21, 0x34, 0x56};
    RtspMediaFrame audio = {encoded, sizeof(encoded), 1000000};
    ASSERT_EQ(0, rtspStreamSendAudioFrame(stream, &audio));
    auto packet = readInterleaved(fd, 2);

    /*
     * AAC-hbr 单 AU 包布局，每行偏移均从 RTP 包起算
     *   0～11    RTP 固定头。M/PT 字节为 0xe1（M=1，PT=97）
     *   12～13   AU-headers-length 为 00 10，表示后面的 AU 头共 16 位
     *   14～15   AU 头为 00 18，高 13 位 AU-size=3 字节，低 3 位 AU-index=0
     *   16～18   AAC 编码数据 21 34 56，与提交的字节逐个对应
     *
     * 整个 RTP 包是 19 字节。它外面的 TCP 交织头为 24 02 00 13
     * （'$'、通道 2、长度 0x0013）。
     */
    ASSERT_EQ(19U, packet.size());
    EXPECT_EQ(0xe1U, static_cast<uint8_t>(packet[1]));
    EXPECT_EQ(std::string("\x00\x10\x00\x18\x21\x34\x56", 7), packet.substr(12));
}

}  // namespace
}  // namespace rtsp_test
