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

/**
 * @brief 注册测试用的视频流，可附带 PLAY 通知回调。
 * @param path 媒体流 URL 路径。
 * @param callback 首次 PLAY 的通知回调，可为空。
 * @param userdata 回调使用的测试上下文。
 * @return 注册完成的流句柄，失败时返回 nullptr。
 */
inline RtspStream *registerVideoStream(const char *path, RtspStreamPlayCallback callback = nullptr,
                                       void *userdata = nullptr) {
    RtspStreamConfig config = RTSP_STREAM_CONFIG_INIT;
    config.stream_path = path;
    config.video_codec = VIDEO_H264;
    config.on_play = callback;
    config.userdata = userdata;
    return rtspRegisterStream(&config);
}

/** @brief 发送测试请求的全部字节，连接写入失败时返回 false。 */
inline bool sendBytes(SocketFd fd, const std::string &message) {
    size_t sent = 0;
    while (sent < message.size()) {
        int count = send(fd, message.data() + sent, static_cast<int>(message.size() - sent), 0);
        if (count <= 0) {
            return false;
        }
        sent += static_cast<size_t>(count);
    }
    return true;
}

/**
 * @brief 在两秒内读取到指定数量的 RTSP 头部结束空行。
 * @param fd 客户端的控制连接。
 * @param expected 预期的响应头数量。连续读取多个响应时用于无正文的响应测试。
 * @return 返回已读取的全部字节，可能包含同一次读取带来的正文。超时或连接失败返回空字符串。
 * @note 带正文的用例应依据 Content-Length 补齐并验证正文。
 */
inline std::string readResponses(SocketFd fd, size_t expected = 1) {
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + std::chrono::seconds(2);
    std::string response;
    size_t offset = 0;
    while (expected != 0) {
        size_t end = response.find("\r\n\r\n", offset);
        if (end != std::string::npos) {
            offset = end + 4;
            --expected;
            continue;
        }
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

/** @brief 发送完整的控制请求，在两秒内收齐 RTSP 响应头。 */
inline std::string request(SocketFd fd, const std::string &message) {
    return sendBytes(fd, message) ? readResponses(fd) : std::string();
}

/**
 * @brief 对 track0 发送首次 SETUP，从 200 OK 的 Session 头提取会话标识。
 * @param url 整条流的 RTSP URL，函数拼接视频轨道后缀。
 * @param transport 请求中声明的 Transport 值。
 * @return 可供后续音频 SETUP、PLAY 或 TEARDOWN 使用的会话标识，失败返回空字符串。
 */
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
