/**
 * @file socket_io.h
 * @brief RTSP 内部 IPv4 套接字及有界收发接口。
 *
 * 端口参数使用主机字节序，IPv4 文本输出缓冲至少 16 字节。
 * acceptClient 返回的新套接字由调用方接管，并通过 closeSocket 统一关闭。
 */
#ifndef _SOCKET_IO_H_
#define _SOCKET_IO_H_
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__) || defined(__linux)
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <sys/select.h>
#elif defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

#if defined(__linux__) || defined(__linux)
typedef int socket_t;
#define INVALID_SOCKET -1
#elif defined(_WIN32) || defined(_WIN64)
/* Windows 的套接字类型是无符号值，通过 INVALID_SOCKET 判断是否有效。 */
typedef SOCKET socket_t;
#endif

int socketInit();
int socketDestroy();
/** @brief 读取当前线程最近一次套接字操作的系统错误码，须在清理或记录日志前调用。 */
int socketLastError(void);
/** @brief 判断错误码是否表示暂不可读写或系统调用被中断。 */
int socketErrorIsTransient(int error);
socket_t createTcpSocket();
socket_t createUdpSocket();
int closeSocket(socket_t sockfd);
/** @brief 将套接字设为非阻塞模式，返回 0 表示成功，负值表示系统调用失败。 */
int setNonBlock(socket_t fd);
void setBlock(socket_t fd);
int bindSocketAddr(socket_t sockfd, const char *ip, int port);
int serverListen(socket_t sockfd, int num);
int connectToServer(socket_t sockfd, const char *ip, int port, int timeout/*ms*/);
socket_t acceptClient(socket_t sockfd, char *ip, int *port, int timeout/*ms*/);
int recvWithTimeout(socket_t sockfd, char *buffer, size_t len, int timeout/*ms*/);
int sendWithTimeout(socket_t sockfd, const char *buffer, size_t len, int timeout/*ms*/);
int sendUDP(socket_t sockfd, const char *message, size_t length, const char *ip, int port, int timeout/*ms*/);
int recvUDP(socket_t sockfd, char *buffer, size_t buffer_len, char *ip, int *port, int timeout/*ms*/);

#endif // _SOCKET_IO_H_
