/**
 * @file lifecycle_test.cpp
 * @brief RTSP 公开接口与本机网络回归测试。
 *
 * 验证监听结果、线程回收、慢客户端隔离、流路径约束和有序关闭，不依赖设备采集硬件。
 */
#include <gtest/gtest.h>
#include "rtsp_server_api.h"
#include <chrono>
#include <string>
#include <vector>
#ifdef _WIN32
#include <winsock2.h>
using TestSocket = SOCKET;
static void closeTestSocket(TestSocket fd) { closesocket(fd); }
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
using TestSocket = int;
static void closeTestSocket(TestSocket fd) { close(fd); }
#endif

class RtspLifecycle : public testing::Test {
protected:
    /** @brief 为每个用例初始化独立的网络环境和 RTSP 模块，避免用例共享运行状态。 */
    void SetUp() override {
#ifdef _WIN32
        WSADATA data;
        ASSERT_EQ(0, WSAStartup(MAKEWORD(2, 2), &data));
#endif
        ASSERT_EQ(0, rtspModuleInit());
    }
    /** @brief 无论断言是否失败，都先回收库线程，再释放本用例的网络初始化引用。 */
    void TearDown() override {
        rtspStopServer();
        rtspModuleDel();
#ifdef _WIN32
        WSACleanup();
#endif
    }
    /** @brief 使用公开的默认配置初始化宏启动本机服务，其他用例复用同一调用约定。 */
    int startServer(int port) {
        RtspServerConfig config = RTSP_SERVER_CONFIG_INIT;
        config.server_ip = "127.0.0.1";
        config.server_port = port;
        return rtspStartServerAsync(&config);
    }
    /** @brief 由操作系统分配空闲端口，并通过监听套接字保持端口占用。 */
    TestSocket listenOnUnusedPort(int &port) {
        auto fd = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
            listen(fd, 4) != 0) { closeTestSocket(fd); return static_cast<TestSocket>(-1); }
#ifdef _WIN32
        int size = sizeof(addr);
#else
        socklen_t size = sizeof(addr);
#endif
        getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &size);
        port = ntohs(addr.sin_port);
        return fd;
    }
    /** @brief 连接本机测试服务，可缩小接收缓冲以构造不读取数据的慢观看端。 */
    TestSocket connectTo(int port, int receive_buffer = 0) {
        auto fd = socket(AF_INET, SOCK_STREAM, 0);
        if (receive_buffer) setsockopt(fd, SOL_SOCKET, SO_RCVBUF,
            reinterpret_cast<const char *>(&receive_buffer), sizeof(receive_buffer));
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            closeTestSocket(fd); return static_cast<TestSocket>(-1);
        }
        return fd;
    }
    /** @brief 发送一条测试请求，并在有限等待时间内收齐 RTSP 响应头。 */
    std::string request(TestSocket fd, const std::string &message) {
        if (send(fd, message.data(), static_cast<int>(message.size()), 0) != static_cast<int>(message.size())) return "";
        std::string response;
        while (response.find("\r\n\r\n") == std::string::npos) {
            fd_set readable;
            FD_ZERO(&readable); FD_SET(fd, &readable);
            timeval timeout = {2, 0};
            if (select(static_cast<int>(fd) + 1, &readable, nullptr, nullptr, &timeout) <= 0) return "";
            char bytes[4096];
            int count = recv(fd, bytes, sizeof(bytes), 0);
            if (count <= 0) return "";
            response.append(bytes, count);
        }
        return response;
    }
    /** @brief 通过真实 SETUP、PLAY 交互进入视频交织传输，避免绕过协议状态构造客户端。 */
    std::string play(TestSocket fd, int port) {
        auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";
        auto setup = request(fd, "SETUP " + url + "/track0 RTSP/1.0\r\nCSeq: 1\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
        if (setup.find("200 OK") == std::string::npos) return setup;
        auto begin = setup.find("Session: ");
        if (begin == std::string::npos) return "";
        begin += 9;
        auto session = setup.substr(begin, setup.find("\r\n", begin) - begin);
        return request(fd, "PLAY " + url + " RTSP/1.0\r\nCSeq: 2\r\nSession: " + session + "\r\n\r\n");
    }
};

/** @brief 验证端口占用时启动失败、释放端口后可启动，并且停止不会卡在静默握手客户端上。 */
TEST_F(RtspLifecycle, StartReportsOccupiedPortAndCanRetry) {
    int port = 0;
    auto occupied = listenOnUnusedPort(port);
    ASSERT_NE(static_cast<TestSocket>(-1), occupied);
    EXPECT_LT(startServer(port), 0);
    closeTestSocket(occupied);
    ASSERT_EQ(0, startServer(port));
    auto client = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    EXPECT_EQ(0, connect(client, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
    // 静默观看端不能让停止操作无限等待握手读取。
    auto start = std::chrono::steady_clock::now();
    rtspStopServer();
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
    closeTestSocket(client);
    EXPECT_EQ(0, startServer(port));
}

/** @brief 空配置和字节数不足的配置必须在访问配置内容或创建监听前被拒绝。 */
TEST_F(RtspLifecycle, StartRejectsMissingOrTruncatedConfiguration) {
    EXPECT_LT(rtspStartServerAsync(nullptr), 0);
    RtspServerConfig config = RTSP_SERVER_CONFIG_INIT;
    config.struct_size = 0;
    EXPECT_LT(rtspStartServerAsync(&config), 0);
    config.struct_size = static_cast<uint32_t>(sizeof(config) - 1);
    EXPECT_LT(rtspStartServerAsync(&config), 0);
    // 参数校验失败后仍允许使用完整配置正常启动。
    int port = 0;
    auto reservation = listenOnUnusedPort(port);
    ASSERT_NE(static_cast<TestSocket>(-1), reservation);
    closeTestSocket(reservation);
    EXPECT_EQ(0, startServer(port));
}

/** @brief 允许未来调用方追加配置字段，当前库只读取自己支持的字段。 */
TEST_F(RtspLifecycle, StartAcceptsExtendedConfiguration) {
    struct ExtendedConfig {
        RtspServerConfig config;
        uint32_t future_fields[4];
    } extended = {RTSP_SERVER_CONFIG_INIT, {0}};
    int port = 0;
    auto reservation = listenOnUnusedPort(port);
    ASSERT_NE(static_cast<TestSocket>(-1), reservation);
    closeTestSocket(reservation);
    extended.config.struct_size = static_cast<uint32_t>(sizeof(extended));
    extended.config.server_ip = "127.0.0.1";
    extended.config.server_port = port;
    ASSERT_EQ(0, rtspStartServerAsync(&extended.config));
    auto client = connectTo(port);
    EXPECT_NE(static_cast<TestSocket>(-1), client);
    if (client != static_cast<TestSocket>(-1)) closeTestSocket(client);
}

/** @brief 验证停止会等待已建立的空闲连接退出，并支持多次启动和停止。 */
TEST_F(RtspLifecycle, StopJoinsAnEstablishedIdleHandshakeAndAllowsRepeatedRestart) {
    auto stream = rtspAddSession("live");
    ASSERT_NE(nullptr, stream);
    ASSERT_EQ(0, sessionAddVideo(stream, VIDEO_H264));
    int port = 0;
    auto reservation = listenOnUnusedPort(port);
    closeTestSocket(reservation);
    for (int iteration = 0; iteration < 5; ++iteration) {
        ASSERT_EQ(0, startServer(port));
        auto client = connectTo(port);
        ASSERT_NE(static_cast<TestSocket>(-1), client);
        ASSERT_NE(std::string::npos, request(client,
            "OPTIONS rtsp://127.0.0.1/live RTSP/1.0\r\nCSeq: 1\r\n\r\n").find("200 OK"));
        auto start = std::chrono::steady_clock::now();
        rtspStopServer();
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
        char byte;
        EXPECT_LE(recv(client, &byte, 1, 0), 0);
        closeTestSocket(client);
    }
}

/** @brief 验证不读取数据的慢客户端不会阻塞媒体提交或正常客户端，且仅清理慢客户端。 */
TEST_F(RtspLifecycle, NonReadingClientCannotBlockFrameSubmissionOrAnotherViewer) {
    auto stream = rtspAddSession("live");
    ASSERT_NE(nullptr, stream);
    ASSERT_EQ(0, sessionAddVideo(stream, VIDEO_H264));
    int port = 0;
    auto reservation = listenOnUnusedPort(port);
    closeTestSocket(reservation);
    ASSERT_EQ(0, startServer(port));
    auto slow = connectTo(port, 4096);
    auto fast = connectTo(port);
    ASSERT_NE(std::string::npos, play(slow, port).find("200 OK"));
    ASSERT_NE(std::string::npos, play(fast, port).find("200 OK"));
    // 使用需要 FU-A 分片的原始 IDR NALU，验证整帧持续发送。
    std::vector<uint8_t> data(128 * 1024, 0x55);
    data[0] = 0x65;
    std::vector<uint8_t> received;
    for (int frame_number = 0; frame_number < 64; ++frame_number) {
        RtspMediaFrame frame = {data.data(), static_cast<int>(data.size()),
                               static_cast<uint64_t>(frame_number) * 40000};
        auto start = std::chrono::steady_clock::now();
        ASSERT_EQ(0, sessionSendVideoFrame(stream, &frame));
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(250));
        bool complete = false;
        while (!complete) {
            while (received.size() >= 4) {
                ASSERT_EQ('$', received[0]);
                size_t length = (static_cast<size_t>(received[2]) << 8) | received[3];
                if (received.size() < length + 4) break;
                if (received[1] == 0 && length >= 12 && (received[5] & 0x80)) complete = true;
                received.erase(received.begin(), received.begin() + length + 4);
            }
            if (complete) break;
            fd_set readable;
            FD_ZERO(&readable); FD_SET(fast, &readable);
            timeval timeout = {2, 0};
            ASSERT_GT(select(static_cast<int>(fast) + 1, &readable, nullptr, nullptr, &timeout), 0);
            uint8_t bytes[65536];
            int count = recv(fast, reinterpret_cast<char *>(bytes), sizeof(bytes), 0);
            ASSERT_GT(count, 0);
            received.insert(received.end(), bytes, bytes + count);
        }
    }
    // 积压超限只断开慢观看端，正常观看端仍保留。
    EXPECT_EQ(1, rtspSessionGetClientNum(stream));
    rtspStopServer();
    EXPECT_EQ(0, rtspSessionGetClientNum(stream));
    closeTestSocket(slow);
    closeTestSocket(fast);
}

/** @brief 验证流路径格式约束、重复注册拒绝，以及删除后重新注册成功。 */
TEST_F(RtspLifecycle, StreamRegistrationRejectsAmbiguousOwnershipAndInvalidPaths) {
    EXPECT_EQ(nullptr, rtspAddSession(""));
    EXPECT_EQ(nullptr, rtspAddSession("/live"));
    EXPECT_EQ(nullptr, rtspAddSession("live\r\nInjected: header"));
    auto stream = rtspAddSession("camera/main");
    ASSERT_NE(nullptr, stream);
    EXPECT_EQ(nullptr, rtspAddSession("camera/main"));
    rtspDelSession(stream);
    stream = rtspAddSession("camera/main");
    ASSERT_NE(nullptr, stream);
}

/** @brief 验证 TEARDOWN 响应先发送完成，再关闭对应客户端连接。 */
TEST_F(RtspLifecycle, TeardownReplyIsDeliveredBeforeClosingTheClient) {
    auto stream = rtspAddSession("live");
    ASSERT_NE(nullptr, stream);
    ASSERT_EQ(0, sessionAddVideo(stream, VIDEO_H264));
    int port = 0;
    auto reservation = listenOnUnusedPort(port);
    closeTestSocket(reservation);
    ASSERT_EQ(0, startServer(port));
    auto client = connectTo(port);
    ASSERT_NE(std::string::npos, play(client, port).find("200 OK"));
    EXPECT_NE(std::string::npos, request(client,
        "TEARDOWN rtsp://127.0.0.1/live RTSP/1.0\r\nCSeq: 3\r\n\r\n").find("200 OK"));
    rtspStopServer();
    closeTestSocket(client);
}
