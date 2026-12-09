/**
 * @file test_socket.h
 * @brief 为测试提供跨平台的本机 TCP 连接和有限时长的可读等待。
 */
#ifndef RTSP_TEST_SOCKET_H
#define RTSP_TEST_SOCKET_H

#include <chrono>
#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace rtsp_test {

#ifdef _WIN32
using SocketFd = SOCKET;
constexpr SocketFd invalid_socket = INVALID_SOCKET;
#else
using SocketFd = int;
constexpr SocketFd invalid_socket = -1;
#endif

/** @brief 持有一个测试套接字，断言失败时随作用域退出自动关闭。 */
class Socket {
public:
    /** @brief 接管传入的套接字，默认构造空对象。 */
    explicit Socket(SocketFd fd = invalid_socket) : fd_(fd) {}
    /** @brief 转移套接字的所有权。 */
    Socket(Socket &&other) noexcept : fd_(other.fd_) { other.fd_ = invalid_socket; }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    /** @brief 关闭当前套接字，再接管另一个对象的描述符。 */
    Socket &operator=(Socket &&other) noexcept {
        if (this != &other) {
            reset(other.fd_);
            other.fd_ = invalid_socket;
        }
        return *this;
    }
    /** @brief 关闭仍由本对象持有的套接字。 */
    ~Socket() { reset(); }

    /** @brief 返回借用的描述符。 */
    SocketFd get() const { return fd_; }
    /** @brief 判断对象是否持有有效套接字。 */
    bool valid() const { return fd_ != invalid_socket; }
    /** @brief 关闭旧套接字，并接管新描述符（如有）。 */
    void reset(SocketFd next = invalid_socket) {
        if (valid()) {
#ifdef _WIN32
            closesocket(fd_);
#else
            close(fd_);
#endif
        }
        fd_ = next;
    }

private:
    SocketFd fd_;
};

/** @brief 构造 IPv4 回环地址，端口 0 表示由系统分配。 */
inline sockaddr_in loopbackAddress(int port) {
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<unsigned short>(port));
    return addr;
}

/** @brief 监听系统分配的空闲端口，并通过返回的套接字保持端口占用。 */
inline Socket listenOnUnusedPort(int &port) {
    Socket listener(socket(AF_INET, SOCK_STREAM, 0));
    auto addr = loopbackAddress(0);
    if (!listener.valid() ||
        bind(listener.get(), reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
        listen(listener.get(), 4) != 0) {
        return Socket();
    }
#ifdef _WIN32
    int size = sizeof(addr);
#else
    socklen_t size = sizeof(addr);
#endif
    if (getsockname(listener.get(), reinterpret_cast<sockaddr *>(&addr), &size) != 0) {
        return Socket();
    }
    port = ntohs(addr.sin_port);
    return listener;
}

/** @brief 获取一个本机端口并释放占用，返回 0 表示获取失败。 */
inline int findUnusedPort() {
    int port = 0;
    auto listener = listenOnUnusedPort(port);
    return listener.valid() ? port : 0;
}

/** @brief 连接本机测试服务，可缩小接收缓冲区以模拟读取较慢的客户端。 */
inline Socket connectToLoopback(int port, int receive_buffer = 0) {
    Socket client(socket(AF_INET, SOCK_STREAM, 0));
    if (!client.valid()) {
        return Socket();
    }
    if (receive_buffer > 0 &&
        setsockopt(client.get(), SOL_SOCKET, SO_RCVBUF,
                   reinterpret_cast<const char *>(&receive_buffer), sizeof(receive_buffer)) != 0) {
        return Socket();
    }
    auto addr = loopbackAddress(port);
    if (connect(client.get(), reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        return Socket();
    }
    return client;
}

/** @brief 等待接收数据或连接关闭，返回 select 的就绪、超时或错误结果。 */
inline int waitReadable(SocketFd fd, std::chrono::milliseconds timeout) {
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(fd, &readable);
    timeval wait = {static_cast<long>(timeout.count() / 1000),
                    static_cast<long>(timeout.count() % 1000 * 1000)};
#ifdef _WIN32
    return select(0, &readable, nullptr, nullptr, &wait);
#else
    return select(fd + 1, &readable, nullptr, nullptr, &wait);
#endif
}

}  // namespace rtsp_test

#endif  // RTSP_TEST_SOCKET_H
