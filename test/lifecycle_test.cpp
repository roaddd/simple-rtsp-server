/**
 * @file lifecycle_test.cpp
 * @brief 验证 RTSP 服务的启动配置、端口监听、停止和重启。
 */
#include "rtsp_test_fixture.h"

namespace rtsp_test {
namespace {

using RtspLifecycle = RtspTest;

/** @brief 端口占用时启动失败，释放端口后可以重试并接受连接。 */
TEST_F(RtspLifecycle, StartReportsOccupiedPortAndCanRetry) {
    int port = 0;
    auto reservation = listenOnUnusedPort(port);
    ASSERT_TRUE(reservation.valid());
    EXPECT_LT(startServer(port), 0);

    reservation.reset();
    ASSERT_EQ(0, startServer(port));
    EXPECT_TRUE(connectToLoopback(port).valid());
}

/** @brief 拒绝空配置和截断配置，随后仍可使用合法配置正常启动。 */
TEST_F(RtspLifecycle, StartRejectsMissingOrTruncatedConfiguration) {
    EXPECT_LT(rtspStartServerAsync(nullptr), 0);
    RtspServerConfig config = RTSP_SERVER_CONFIG_INIT;
    config.struct_size = 0;
    EXPECT_LT(rtspStartServerAsync(&config), 0);
    config.struct_size = static_cast<uint32_t>(sizeof(config) - 1);
    EXPECT_LT(rtspStartServerAsync(&config), 0);

    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    EXPECT_EQ(0, startServer(port));
}

/** @brief 接受在现有结构体尾部追加字段的配置，并在指定端口监听。 */
TEST_F(RtspLifecycle, StartAcceptsExtendedConfiguration) {
    struct ExtendedConfig {
        RtspServerConfig config;
        uint32_t future_fields[4];
    } extended = {RTSP_SERVER_CONFIG_INIT, {1, 2, 3, 4}};
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    extended.config.struct_size = static_cast<uint32_t>(sizeof(extended));
    extended.config.server_ip = "127.0.0.1";
    extended.config.server_port = port;
    ASSERT_EQ(0, rtspStartServerAsync(&extended.config));
    EXPECT_TRUE(connectToLoopback(port).valid());
}

/** @brief 客户端停在握手阶段时，服务器仍能完成停止并多次在同端口重启。 */
TEST_F(RtspLifecycle, StopJoinsAnEstablishedIdleHandshakeAndAllowsRepeatedRestart) {
    auto stream = rtspAddStream("live");
    ASSERT_NE(nullptr, stream);
    ASSERT_EQ(0, rtspStreamAddVideo(stream, VIDEO_H264));
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";

    for (int iteration = 0; iteration < 5; ++iteration) {
        SCOPED_TRACE(iteration);
        ASSERT_EQ(0, startServer(port));
        auto client = connectToLoopback(port);
        ASSERT_TRUE(client.valid());

        // 先通过 OPTIONS 确认服务端已接受连接，再保持空闲，不进入 SETUP/PLAY。
        ASSERT_NE(std::string::npos, request(client.get(),
            "OPTIONS " + url + " RTSP/1.0\r\nCSeq: 1\r\n\r\n").find("200 OK"));
        auto start = std::chrono::steady_clock::now();
        rtspStopServer();
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
        ASSERT_GT(waitReadable(client.get(), std::chrono::seconds(2)), 0);
        char byte;
        EXPECT_LE(recv(client.get(), &byte, 1, 0), 0);
    }
}

}  // namespace
}  // namespace rtsp_test
