/**
 * @file socket_outbox.h
 * @brief RTSP TCP 客户端发送队列的内部接口。
 *
 * 本接口仅供套接字传输层和 IO 事件循环使用。每个已接管的 TCP 客户端拥有独立的有界队列，
 * 用于按顺序发送 RTSP 响应以及 TCP 交织传输的 RTP、RTCP 数据。
 */
#ifndef RTSP_SOCKET_OUTBOX_H
#define RTSP_SOCKET_OUTBOX_H

#include "socket_io.h"

#define SOCKET_OUTBOX_CLOSE_CLIENT (-1) /* 发送失败或要求排空的队列已送完，交给事件层关闭。 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化发送队列模块。
 * @return 成功返回 0；失败返回 -1。
 * @note 必须在注册客户端队列或启动相关工作线程前调用。
 */
int socketOutboxInit(void);

/**
 * @brief 销毁模块并释放所有客户端队列。
 * @note 调用前必须停止所有可能访问发送队列的工作线程。
 */
void socketOutboxDestroy(void);

/**
 * @brief 将客户端套接字注册到发送队列模块。
 * @param client_fd 已完成连接协商的 TCP 客户端套接字。
 * @return 成功返回 0；配置套接字或分配队列失败时返回 -1。
 * @note 注册后，套接字被设置为非阻塞，并由发送队列限制待发送数据量。
 */
int socketOutboxAttach(socket_t client_fd);

/**
 * @brief 将数据复制到指定客户端的发送队列。
 * @param client_fd 目标客户端套接字。
 * @param data 待发送数据；当 size 为 0 时允许为空。
 * @param size 数据字节数。
 * @param handled 输出参数：返回前设为 1 表示该套接字由队列接管，设为 0 表示未接管。
 * @return 已接管且入队成功时返回字节数；已接管但入队失败时返回 -1。
 *         套接字未接管时返回 -1，并令 handled 为 0，由调用方决定后续发送方式。
 * @note 入队成功表示数据已复制到服务端队列，不代表远端客户端已经收到。
 *       队列超限或发生不可恢复错误时，只关闭当前客户端连接。
 */
int socketOutboxSend(socket_t client_fd, const char *data, size_t size, int *handled);

/**
 * @brief 非阻塞发送指定客户端队列中的积压数据。
 * @param client_fd 目标客户端套接字。
 * @return 队列仍可使用时返回 0；连接发送失败或要求排空后关闭时返回 -1。
 * @note 通常由 IO 事件循环在套接字可写时调用；短写的剩余数据会保留到后续调用。
 */
int socketOutboxFlush(socket_t client_fd);

/**
 * @brief 移除客户端队列并丢弃其中尚未发送的数据。
 * @param client_fd 要移除的客户端套接字。
 * @note 应在关闭套接字前调用，避免套接字描述符被复用后命中旧队列。
 */
void socketOutboxRemove(socket_t client_fd);

/**
 * @brief 在首次入队前关联客户端的事件对象与可写关注回调。
 * @param client_fd 客户端套接字。
 * @param event_owner IO 事件对象指针。设置可写回调时必须提供。
 * @param set_writable 更新可写关注的回调。独立队列测试可传 NULL 并自行刷写。
 * @note 队列只保存借用指针，不负责释放；对象必须在队列移除前保持有效。
 *       回调与队列状态转换在同一把锁内执行，回调不得再次访问队列或获取派发锁。
 */
void socketOutboxSetOwner(socket_t client_fd, void *event_owner, int (*set_writable)(void *, int));

/**
 * @brief 取出一个尚未通知 IO 事件层的待关闭客户端对象。
 * @return 待清理的事件对象；当前没有待处理对象时返回 NULL。
 * @note 调用方应在本函数返回后再执行事件清理，不能在队列锁内调用清理回调。
 */
void *socketOutboxNextFailed(void);

/**
 * @brief 请求在客户端发送队列排空后关闭连接。
 * @param client_fd 客户端套接字。
 * @note 用于保证 TEARDOWN 响应有机会先发送完毕。
 */
void socketOutboxCloseAfterDrain(socket_t client_fd);

#ifdef __cplusplus
}
#endif

#endif /* RTSP_SOCKET_OUTBOX_H */
