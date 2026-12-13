/**
 * @file socket_io.c
 * @brief 跨平台套接字操作。
 *
 * 已接管客户端的 TCP 写入进入队列；握手写入具有完整写入语义和有限等待时间。
 */
#include "socket_io.h"
#include "platform/rtsp_result.h"
#include "socket_outbox.h"
#include "logger.h"
#include <time.h>
#include <stdint.h>

#define SOCKET_RECV_TIMEOUT 0 /* 可读等待超时，兼用 recv 的零字节返回值。 */

/** @brief 初始化平台网络资源，Windows 获取一次 Winsock 使用引用。 */
int socketInit(){
#if defined(__linux__) || defined(__linux)
    return RTSP_RESULT_OK;
#elif defined(_WIN32) || defined(_WIN64)
    WSADATA wsadata;
    return WSAStartup(MAKEWORD(2, 2), &wsadata);
#endif
}
/** @brief 释放 socketInit 获取的网络资源，调用前应关闭本模块持有的套接字。 */
int socketDestroy(){
#if defined(__linux__) || defined(__linux)
    return RTSP_RESULT_OK;
#elif defined(_WIN32) || defined(_WIN64)
    int result = WSACleanup();
    if (result < 0) LOG_ERROR("Failed to clean up Winsock error=%d", socketLastError());
    return result;
#endif
}

int socketLastError(void) {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

int socketErrorIsTransient(int error) {
#ifdef _WIN32
    return error == WSAEWOULDBLOCK || error == WSAEINTR;
#else
    return error == EAGAIN || error == EWOULDBLOCK || error == EINTR;
#endif
}

/** @brief 创建 IPv4 TCP 套接字，并尝试启用地址复用，创建失败返回 INVALID_SOCKET。 */
socket_t createTcpSocket()
{
    socket_t sockfd;
    int on = 1;

    sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd == INVALID_SOCKET) {
        LOG_ERROR("Failed to create IPv4 TCP socket error=%d", socketLastError());
        return INVALID_SOCKET;
    }
    setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
    return sockfd;
}
/** @brief 创建 IPv4 UDP 套接字，并尝试启用地址复用，创建失败返回 INVALID_SOCKET。 */
socket_t createUdpSocket()
{
    socket_t sockfd;
    int on = 1;
    sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    if ((sockfd == INVALID_SOCKET) || (sockfd < 0)) {
        LOG_ERROR("Failed to create IPv4 UDP socket error=%d", socketLastError());
        return INVALID_SOCKET;
    }
    setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
    return sockfd;
}
/**
 * @brief 释放套接字及其待发送数据。
 * @note 必须先从发送队列注册表移除，再关闭底层描述符，避免描述符复用引发数据串流。
 */
int closeSocket(socket_t sockfd){
    if((sockfd == INVALID_SOCKET) || (sockfd < 0)){
        LOG_ERROR("Failed to close socket: invalid descriptor fd=%llu", (unsigned long long)sockfd);
        return RTSP_RESULT_ERROR;
    }
    socketOutboxRemove(sockfd);
#if defined(__linux__) || defined(__linux)
    int result = close(sockfd);
#elif defined(_WIN32) || defined(_WIN64)
    int result = closesocket(sockfd);
#endif
    if (result < 0) {
        LOG_ERROR("Failed to close socket fd=%llu error=%d", (unsigned long long)sockfd, socketLastError());
    }
    return result;
}
/** @brief 启用非阻塞模式；Linux 下保留描述符已有的状态标志。 */
int setNonBlock(socket_t fd){
#if defined(__linux) || defined(__linux__)
    int flags = fcntl(fd, F_GETFL, 0);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#elif defined(_WIN32) || defined(_WIN64)
    unsigned long on = 1;
    return ioctlsocket(fd, FIONBIO, &on);
#endif
}

/** @brief 恢复阻塞模式，Linux 下保留其余文件状态标志。 */
void setBlock(socket_t fd){
#if defined(__linux) || defined(__linux__)
    int flags = fcntl(fd, F_GETFL, 0);
    int result = flags < 0 ? RTSP_RESULT_ERROR : fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
#elif defined(_WIN32) || defined(_WIN64)
    unsigned long on = 0;
    int result = ioctlsocket(fd, FIONBIO, &on);
#endif
    if (result < 0) {
        LOG_ERROR("Failed to restore blocking socket mode fd=%llu error=%d",
                  (unsigned long long)fd, socketLastError());
    }
}
/** @brief 绑定 IPv4 地址和主机字节序端口，端口 0 由系统选择。 */
int bindSocketAddr(socket_t sockfd, const char *ip, int port)
{
    if (ip == NULL) {
        LOG_ERROR("Failed to bind socket: local address is null fd=%llu", (unsigned long long)sockfd);
        return RTSP_RESULT_ERROR;
    }
    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
#if defined(__linux__) || defined(__linux)
    addr.sin_addr.s_addr = inet_addr(ip);
#elif defined(_WIN32) || defined(_WIN64)
    addr.sin_addr.S_un.S_addr = inet_addr(ip);
#endif
    return bind(sockfd, (struct sockaddr *)&addr, sizeof(struct sockaddr));
}
/** @brief 开始监听已绑定的 TCP 套接字，num 是传给 listen 的等待队列长度。 */
int serverListen(socket_t sockfd, int num){
    return listen(sockfd, num);
}

/**
 * @brief 发起 TCP 连接，并可按指定毫秒数等待套接字可写。
 * @param sockfd 调用方已创建的 IPv4 TCP 套接字。
 * @param ip 目标 IPv4 文本地址。
 * @param port 目标端口，使用主机字节序。
 * @param timeout 正值时改用非阻塞连接等待。传 0 时按套接字当前模式直接连接。
 * @return connect 立即成功或等待结果出现可写时返回 0，否则返回负值。
 */
int connectToServer(socket_t sockfd, const char *ip, int port, int timeout/*ms*/){
    if (ip == NULL) {
        LOG_ERROR("Failed to connect TCP socket: remote address is null fd=%llu", (unsigned long long)sockfd);
        return RTSP_RESULT_ERROR;
    }
    int is_connected = 1;
    if (timeout > 0) {
        if (setNonBlock(sockfd) < 0) {
            LOG_ERROR("Failed to set TCP connect socket to nonblocking mode fd=%llu error=%d",
                      (unsigned long long)sockfd, socketLastError());
            return RTSP_RESULT_ERROR;
        }
    }
    struct sockaddr_in addr = { 0 };
    socklen_t addrlen = sizeof(addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr(ip);

    if(connect(sockfd, (struct sockaddr *)&addr, addrlen) < 0){
        int error = socketLastError();
        if(timeout > 0){
            is_connected = 0;
            fd_set fd_write;
            FD_ZERO(&fd_write);
            FD_SET(sockfd, &fd_write);
            struct timeval tv = {timeout / 1000, timeout % 1000 * 1000};
            int ready = select((int)sockfd + 1, NULL, &fd_write, NULL, &tv);
            if(FD_ISSET(sockfd, &fd_write)){
                is_connected = 1;
            }
            if (!is_connected) {
                if (ready < 0) error = socketLastError();
                if (ready == 0) {
                    LOG_WARN("TCP connection timed out fd=%llu port=%d timeout_ms=%d",
                             (unsigned long long)sockfd, port, timeout);
                } else {
                    LOG_ERROR("Failed to wait for a writable TCP connect socket fd=%llu port=%d error=%d",
                              (unsigned long long)sockfd, port, error);
                }
            }
            setBlock(sockfd);
        }
        else{
            LOG_ERROR("Failed to initiate TCP connection fd=%llu port=%d error=%d",
                      (unsigned long long)sockfd, port, error);
            is_connected = 0;
        }
    }
    if(is_connected == 1){
        return RTSP_RESULT_OK;
    }
    return RTSP_RESULT_ERROR;
}
/**
 * @brief 有界等待并接受一条新的 TCP 连接。
 * @param sockfd 已进入监听状态的套接字。
 * @param ip 输出客户端 IPv4 文本，缓冲区至少 16 字节。
 * @param port 输出客户端端口，使用主机字节序。
 * @param timeout 等待毫秒数。0 表示立即检查。
 * @return 成功时返回新连接描述符并转移给调用方，超时或失败时返回 INVALID_SOCKET。
 */
socket_t acceptClient(socket_t sockfd, char *ip, int *port, int timeout/*ms*/)
{
    if (ip == NULL || port == NULL) {
        LOG_ERROR("Failed to accept TCP client: address or port output is null fd=%llu", (unsigned long long)sockfd);
        return INVALID_SOCKET;
    }
    socket_t clientfd;
    struct sockaddr_in addr;
#if defined(__linux__) || defined(__linux)
    socklen_t len = 0;
#elif defined(_WIN32) || defined(_WIN64)
    int len = 0;
#endif
    fd_set read_fds;
    struct timeval timeout_convert;
    int ret;

    memset(&addr, 0, sizeof(addr));
    len = sizeof(addr);

    timeout_convert.tv_sec = timeout / 1000;
    timeout_convert.tv_usec = (timeout % 1000) * 1000;

    FD_ZERO(&read_fds);
    FD_SET(sockfd, &read_fds);

    ret = select(sockfd + 1, &read_fds, NULL, NULL, &timeout_convert);
    if(ret < 0){
        int error = socketLastError();
        if (!socketErrorIsTransient(error)) {
            LOG_ERROR("Failed to wait for an incoming RTSP connection fd=%llu error=%d", (unsigned long long)sockfd, error);
        }
        return INVALID_SOCKET;
    }
    else if(ret == 0){
        return INVALID_SOCKET;
    } 
    else{
        clientfd = accept(sockfd, (struct sockaddr *)&addr, &len);
        if((clientfd == INVALID_SOCKET) || (clientfd < 0)){
            int error = socketLastError();
            if (!socketErrorIsTransient(error)) {
                LOG_ERROR("Failed to accept RTSP TCP connection listen_fd=%llu error=%d",
                          (unsigned long long)sockfd, error);
            }
            return INVALID_SOCKET;
        }
        const char *peer_ip = inet_ntoa(addr.sin_addr);
        if (peer_ip == NULL) {
            LOG_ERROR("Failed to format accepted TCP client address fd=%llu", (unsigned long long)clientfd);
            closeSocket(clientfd);
            return INVALID_SOCKET;
        }
        strcpy(ip, peer_ip);
        *port = ntohs(addr.sin_port);
        return clientfd;
    }
    return INVALID_SOCKET;
}
/**
 * @brief 至多执行一次 TCP 读取，按需先等待可读。
 * @param sockfd 待接收的套接字。
 * @param buffer 接收缓冲区。
 * @param len 最多读取的字节数。
 * @param timeout 等待毫秒数。0 表示直接调用 recv，由套接字当前模式决定是否阻塞。
 * @return 正数为实收字节数，0 表示 EOF 或可读等待超时，负值表示失败。
 */
int recvWithTimeout(socket_t sockfd, char *buffer, size_t len, int timeout/*ms*/){
    if (len != 0 && buffer == NULL) {
        LOG_ERROR("Failed to receive TCP data: buffer is null fd=%llu", (unsigned long long)sockfd);
        return RTSP_RESULT_ERROR;
    }
    fd_set read_fds;
    struct timeval timeout_convert;
    int ret;
    if(timeout == 0){
        return recv(sockfd, buffer, len, 0);
    }
    timeout_convert.tv_sec = timeout / 1000;
    timeout_convert.tv_usec = (timeout % 1000) * 1000;

    FD_ZERO(&read_fds);
    FD_SET(sockfd, &read_fds);

    ret = select(sockfd + 1, &read_fds, NULL, NULL, &timeout_convert);
    if(ret < 0){
        int error = socketLastError();
        if (!socketErrorIsTransient(error)) {
            LOG_DEBUG("Failed to wait for a readable TCP socket fd=%llu error=%d", (unsigned long long)sockfd, error);
        }
        return RTSP_RESULT_ERROR;
    }
    else if(ret == 0){
        return SOCKET_RECV_TIMEOUT;
    }
    else{
        int count = recv(sockfd, buffer, len, 0);
        if (count < 0) {
            int error = socketLastError();
            if (!socketErrorIsTransient(error)) {
                LOG_DEBUG("Failed to receive TCP data fd=%llu error=%d", (unsigned long long)sockfd, error);
            }
        }
        return count;
    }
}
/**
 * @brief 读取不受系统校时影响的毫秒时钟。
 * @note 仅用于计算握手发送的绝对截止时间。
 */
static uint64_t monotonicMs(void) {
#ifdef _WIN32
    LARGE_INTEGER counter, frequency;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return (uint64_t)(counter.QuadPart / frequency.QuadPart) * 1000 +
           (uint64_t)(counter.QuadPart % frequency.QuadPart) * 1000 / frequency.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}
/**
 * @brief 完整发送握手字节或排队已接管连接的字节。
 * @param fd 待发送的 TCP 套接字。
 * @param buffer 待发送数据，调用期间借用。
 * @param len 数据字节数。
 * @param timeout 握手直接发送的等待毫秒数，传 0 使用 250 ms。
 * @return 完整发送或入队时返回字节数，失败返回负值。
 * @note 队列路径不等待网络。握手路径的短写及暂不可写重试共用同一截止时间。
 */
int sendWithTimeout(socket_t fd, const char *buffer, size_t len, int timeout) {
    int handled;
    int queued = socketOutboxSend(fd, buffer, len, &handled);
    if (handled) return queued;
    if (len != 0 && buffer == NULL) {
        LOG_ERROR("Failed to send TCP data: buffer is null fd=%llu", (unsigned long long)fd);
        return RTSP_RESULT_ERROR;
    }
    /* 握手连接使用非阻塞套接字；发送覆盖短写重试，并共用有限的绝对截止时间。
     * 单次写入屏蔽 SIGPIPE，不修改宿主进程的信号处理。 */
    uint64_t deadline = monotonicMs() + (timeout > 0 ? timeout : 250);
    size_t offset = 0;
    while (offset < len) {
        uint64_t now = monotonicMs();
        if (now >= deadline) break;
        uint64_t remaining = deadline - now;
        fd_set writable;
        FD_ZERO(&writable); FD_SET(fd, &writable);
        struct timeval wait = {(long)(remaining / 1000), (long)(remaining % 1000) * 1000};
        int ready = select((int)fd + 1, NULL, &writable, NULL, &wait);
        if (ready < 0) {
            LOG_DEBUG("Failed to wait for a writable RTSP handshake socket fd=%llu error=%d",
                      (unsigned long long)fd, socketLastError());
            return RTSP_RESULT_ERROR;
        }
        if (ready == 0) break;
#ifdef MSG_NOSIGNAL
        int count = send(fd, buffer + offset, len - offset, MSG_NOSIGNAL | MSG_DONTWAIT);
#else
        int count = send(fd, buffer + offset, (int)(len - offset), 0);
#endif
        if (count < 0) {
            int error = socketLastError();
            if (socketErrorIsTransient(error)) continue;
            LOG_DEBUG("Failed to send RTSP handshake response fd=%llu error=%d",
                      (unsigned long long)fd, error);
            return RTSP_RESULT_ERROR;
        }
        if (!count) {
            LOG_DEBUG("RTSP handshake response send interrupted fd=%llu sent_bytes=%zu total_bytes=%zu",
                      (unsigned long long)fd, offset, len);
            return RTSP_RESULT_ERROR;
        }
        offset += count;
    }
    if (offset < len) {
        LOG_DEBUG("RTSP handshake response send timed out fd=%llu sent_bytes=%zu total_bytes=%zu",
                  (unsigned long long)fd, offset, len);
        return RTSP_RESULT_ERROR;
    }
    return (int)offset;
}
/**
 * @brief 将完整的数据报发送到指定 IPv4 地址和端口。
 * @param sockfd UDP 套接字。实时媒体路径已设置为非阻塞。
 * @param message 数据报内容。
 * @param length 数据报字节数。
 * @param ip 目标 IPv4 文本地址。
 * @param port 目标端口，使用主机字节序。
 * @param timeout 可写等待毫秒数。0 表示直接尝试 sendto。
 * @return sendto 返回的字节数，等待超时或发送失败时返回负值。
 */
int sendUDP(socket_t sockfd, const char *message, size_t length, const char *ip, int port, int timeout/*ms*/){
    if (ip == NULL || (length != 0 && message == NULL)) {
        LOG_ERROR("Failed to send UDP data: address or message is null fd=%llu", (unsigned long long)sockfd);
        return RTSP_RESULT_ERROR;
    }
    struct sockaddr_in dest_addr;
    memset(&dest_addr, 0, sizeof(dest_addr));
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_port = htons(port);
#if defined(__linux__) || defined(__linux)
    dest_addr.sin_addr.s_addr = inet_addr(ip);
#elif defined(_WIN32) || defined(_WIN64)
    dest_addr.sin_addr.S_un.S_addr = inet_addr(ip);
#endif
    if(timeout != 0){
        fd_set write_fds;
        struct timeval tv;
        tv.tv_sec = timeout / 1000;
        tv.tv_usec = (timeout % 1000) * 1000;

        FD_ZERO(&write_fds);
        FD_SET(sockfd, &write_fds);

        int ret = select(sockfd + 1, NULL, &write_fds, NULL, &tv);
        if(ret <= 0){
            if (ret < 0) {
                LOG_DEBUG("Failed to wait for a writable UDP socket fd=%llu error=%d",
                          (unsigned long long)sockfd, socketLastError());
            } else {
                LOG_DEBUG("UDP send timed out fd=%llu timeout_ms=%d", (unsigned long long)sockfd, timeout);
            }
            return RTSP_RESULT_ERROR;
        }
    }
    ssize_t sent_bytes = sendto(sockfd, message, length, 0, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
    if (sent_bytes < 0) {
        int error = socketLastError();
        if (!socketErrorIsTransient(error)) {
            LOG_DEBUG("Failed to send UDP datagram fd=%llu port=%d error=%d",
                      (unsigned long long)sockfd, port, error);
        }
    }
    return sent_bytes;
}
/**
 * @brief 从 UDP 套接字读取一次数据报，可选地输出来源地址和端口。
 * @param sockfd UDP 套接字。
 * @param buffer 接收缓冲。
 * @param buffer_len 接收缓冲的容量。
 * @param ip 可选的 IPv4 地址输出缓冲，提供时至少 16 字节。
 * @param port 可选的主机字节序来源端口输出。
 * @param timeout 可读等待毫秒数。0 表示直接尝试 recvfrom。
 * @return 实收数据字节数，等待超时或接收失败时返回负值。
 */
int recvUDP(socket_t sockfd, char *buffer, size_t buffer_len, char *ip, int *port, int timeout/*ms*/){
    if (buffer_len != 0 && buffer == NULL) {
        LOG_ERROR("Failed to receive UDP data: buffer is null fd=%llu", (unsigned long long)sockfd);
        return RTSP_RESULT_ERROR;
    }
    struct sockaddr_in src_addr;
#if defined(__linux__) || defined(__linux)
    socklen_t addr_len = sizeof(src_addr);
#elif defined(_WIN32) || defined(_WIN64)
    int addr_len = sizeof(src_addr);
#endif
    if(timeout != 0){
        fd_set read_fds;
        struct timeval tv;
        tv.tv_sec = timeout / 1000;
        tv.tv_usec = (timeout % 1000) * 1000;

        FD_ZERO(&read_fds);
        FD_SET(sockfd, &read_fds);

        int ret = select(sockfd + 1, &read_fds, NULL, NULL, &tv);
        if(ret <= 0){
            if (ret < 0) {
                LOG_DEBUG("Failed to wait for a readable UDP socket fd=%llu error=%d",
                          (unsigned long long)sockfd, socketLastError());
            } else {
                LOG_DEBUG("UDP receive timed out fd=%llu timeout_ms=%d", (unsigned long long)sockfd, timeout);
            }
            return RTSP_RESULT_ERROR;
        }
    }
    ssize_t recv_bytes = recvfrom(sockfd, buffer, buffer_len, 0, (struct sockaddr *)&src_addr, &addr_len);
    if(recv_bytes < 0){
        int error = socketLastError();
        if (!socketErrorIsTransient(error)) {
            LOG_DEBUG("Failed to receive UDP datagram fd=%llu error=%d", (unsigned long long)sockfd, error);
        }
        return recv_bytes;
    }
    if(ip){
        const char *ip_str = inet_ntoa(src_addr.sin_addr);
        if(ip_str){
            strncpy(ip, ip_str, INET_ADDRSTRLEN);
        }
    }
    if(port){
        *port = ntohs(src_addr.sin_port);
    }
    return recv_bytes;
}

    
