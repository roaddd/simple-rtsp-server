/**
 * @file rtsp_test_fixture.h
 * @brief 为公开 RTSP 接口测试管理模块生命周期和本机控制请求。
 */
#ifndef RTSP_TEST_FIXTURE_H
#define RTSP_TEST_FIXTURE_H

#include "test_socket.h"
#include "rtsp_server_api.h"
#include <gtest/gtest.h>
#include <string>

namespace rtsp_test {

/** @brief 为每个用例提供独立的 RTSP 模块，回收该用例启动的线程和媒体流。 */
class RtspTest : public testing::Test {
protected:
    /** @brief 初始化模块，由模块负责初始化平台网络环境。 */
    void SetUp() override { ASSERT_EQ(0, rtspModuleInit()); }

    /** @brief 停止模块并释放资源，包括断言提前结束的用例。 */
    void TearDown() override { rtspModuleDel(); }

    /** @brief 按默认配置在本机指定端口启动服务。 */
    int startServer(int port) {
        RtspServerConfig config = RTSP_SERVER_CONFIG_INIT;
        config.server_ip = "127.0.0.1";
        config.server_port = port;
        return rtspStartServerAsync(&config);
    }
};

/** @brief 发送完整的控制请求，在两秒内收齐 RTSP 响应头。 */
inline std::string request(SocketFd fd, const std::string &message) {
    size_t sent = 0;
    while (sent < message.size()) {
        int count = send(fd, message.data() + sent, static_cast<int>(message.size() - sent), 0);
        if (count <= 0) {
            return {};
        }
        sent += static_cast<size_t>(count);
    }

    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + std::chrono::seconds(2);
    std::string response;
    while (response.find("\r\n\r\n") == std::string::npos) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining.count() <= 0 || waitReadable(fd, remaining) <= 0) {
            return {};
        }
        char bytes[4096];
        int count = recv(fd, bytes, sizeof(bytes), 0);
        if (count <= 0) {
            return {};
        }
        response.append(bytes, static_cast<size_t>(count));
    }
    return response;
}

/** @brief 协商视频传输，返回供 PLAY 和 TEARDOWN 使用的会话标识。 */
inline std::string setupVideo(SocketFd fd, const std::string &url, const std::string &transport) {
    auto response = request(fd, "SETUP " + url + "/track0 RTSP/1.0\r\nCSeq: 1\r\nTransport: " +
                            transport + "\r\n\r\n");
    auto begin = response.find("\r\nSession: ");
    if (response.find("RTSP/1.0 200 OK\r\n") != 0 || begin == std::string::npos) {
        return {};
    }
    begin += sizeof("\r\nSession: ") - 1;
    return response.substr(begin, response.find_first_of(";\r\n", begin) - begin);
}

/** @brief 对已协商的会话发送控制请求。 */
inline std::string sessionRequest(SocketFd fd, const std::string &url, const std::string &session,
                                  const char *method, int cseq) {
    return request(fd, std::string(method) + " " + url + " RTSP/1.0\r\nCSeq: " +
                   std::to_string(cseq) + "\r\nSession: " + session + "\r\n\r\n");
}

}  // namespace rtsp_test

#endif  // RTSP_TEST_FIXTURE_H
