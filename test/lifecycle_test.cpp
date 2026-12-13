/**
 * @file lifecycle_test.cpp
 * @brief 验证 RTSP 服务的启动配置、端口监听、停止和重启。
 */
#include "rtsp_test_fixture.h"

namespace rtsp_test {
namespace {

using RtspLifecycle = RtspTest;

/**
 * @brief 验证监听失败传回调用者，且失败后可以用相同配置重试。
 * @details 先用独立 TCP 监听占住系统分配的端口，启动接口应返回负值。
 *          关闭占位套接字后，启动应返回 0，实际 TCP 连接也应成功。
 */
TEST_F(RtspLifecycle, StartReportsOccupiedPortAndCanRetry) {
    int port = 0;
    auto reservation = listenOnUnusedPort(port);
    ASSERT_TRUE(reservation.valid());
    EXPECT_LT(startServer(port), 0);

    reservation.reset();
    ASSERT_EQ(0, startServer(port));
    EXPECT_TRUE(connectToLoopback(port).valid());
}

/**
 * @brief 验证启动接口在读取配置字段前检查指针和结构体长度。
 * @details 空指针、长度 0、比当前结构体少 1 字节都应失败，合法配置随后仍能启动。
 */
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

/**
 * @brief 验证启动接口接受尾部扩展的配置。
 * @details 以当前结构体作为前缀，末尾附加 4 个非零值，struct_size 传入整个扩展结构的大小。
 *          预期当前库使用已知字段，在指定地址和端口完成监听。
 */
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

/**
 * @brief 验证停服会中断并回收已建立但尚未 PLAY 的连接。
 * @details 连续五次在同一端口启动。每轮用 OPTIONS /live 收到 200 确认连接已进入握手，
 *          随后停服。断言停服耗时小于两秒，且客户端读到 EOF 或连接错误。
 */
TEST_F(RtspLifecycle, StopJoinsAnEstablishedIdleHandshakeAndAllowsRepeatedRestart) {
    auto stream = registerVideoStream("live");
    ASSERT_NE(nullptr, stream);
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
