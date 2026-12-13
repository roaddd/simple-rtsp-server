/**
 * @file io_event.h
 * @brief IO 事件轮询和线程唤醒接口。
 *
 * 本文件封装 RTSP server 内部的跨平台 socket 事件等待能力。
 * 上层通过 io_event 注册 socket，事件线程负责等待可读/可写事件并唤醒处理逻辑。
 */
#ifndef _IO_EVENT_H_
#define _IO_EVENT_H_
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <stdint.h>
#if defined(__linux__) || defined(__linux)
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/epoll.h>
#elif defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <windows.h>
#endif

#include "platform/mthread.h"
#include "net/socket_io.h"

/** @brief 事件后端登记的套接字类别，用于选择对应的读写处理。 */
typedef enum
{
    FD_TYPE_TCP,      // TCP 控制连接（RTSP 或 RTP-over-TCP）
    FD_TYPE_UDP_RTP,  // UDP RTP 媒体数据
    FD_TYPE_UDP_RTCP, // UDP RTCP 反馈数据
} fd_type_t;

/* 事件数据结构，包含用户数据、文件描述符类型、文件描述符和事件类型。 */
typedef struct event_data_ptr_st
{
    void *user_data;  /* 事件层借用的观看连接指针。 */
    fd_type_t fd_type; /* TCP 控制连接或 UDP 媒体套接字类别。 */
    socket_t fd;      /* 登记到事件后端的描述符。 */
    int events;      /* 当前关注掩码，TCP 可写关注由发送队列按需修改。 */
    /* event_data 会被 epoll/select 的本轮事件快照继续引用，不能在回调中立即释放。 */
    int active;
    /* 已从监听集合移除的对象挂入退役链表，等当前批次处理结束后统一释放。 */
    struct event_data_ptr_st *next_pending_free;
} event_data_ptr_t;

enum event_type
{
#if defined(__linux__) || defined(__linux)
    EVENT_NONE   = 0,
	EVENT_IN     = EPOLLIN,
	EVENT_PRI    = EPOLLPRI,		
	EVENT_OUT    = EPOLLOUT,
	EVENT_ERR    = EPOLLERR,
	EVENT_HUP    = EPOLLHUP,
	EVENT_RDHUP  = EPOLLRDHUP
#elif defined(_WIN32) || defined(_WIN64)
    EVENT_NONE   = 0,
    EVENT_IN     = 1,
    EVENT_PRI    = 2,
    EVENT_OUT    = 4,
    EVENT_ERR    = 8,
    EVENT_HUP    = 16,
    EVENT_RDHUP  = 8192

#endif
};
typedef int (*event_callback_t)(event_data_ptr_t *);

/* 事件到来后的回调函数 */
typedef struct {
    event_callback_t event_in;
    event_callback_t event_out;
    event_callback_t event_close;
} event_callbacks_t;

/** @brief 初始化当前平台事件后端，成功返回 0。 */
int createEvent(void);
void setEventCallback(event_callback_t event_in, event_callback_t event_out, event_callback_t event_close);
int closeEvent(void);
int addEvent(int events, event_data_ptr_t *event_data);
/** @brief 从后端撤销事件，调用方随后退役对象，避免当前快照引用失效。 */
int delEvent(event_data_ptr_t *event_data);
/** @brief 切换已登记连接的可写关注，成功返回 0，失败返回负值。 */
int setEventWritable(void *event_owner, int enabled);
/** @brief 延迟释放事件，避免当前批次访问失效指针。允许传入 NULL。 */
void retireEventData(event_data_ptr_t *event_data);
void *startEventLoop(void *arg);
void stopEventLoop(void);
/* 外部删除流时，先取得派发锁，确保事件批次不再持有待释放客户端。 */
void lockEventDispatch(void);
/* 结束外部删除操作；必须由取得派发锁的同一线程调用。 */
void unlockEventDispatch(void);

#endif
