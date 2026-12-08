/**
 * @file rtsp_client_handle.h
 * @brief RTSP 握手工作线程参数。
 *
 * owner 和 finish 用于在连接关闭或移交前解除工作线程对套接字的所有权。
 */
#ifndef _RTSP_CLIENT_HANDLE_H_
#define _RTSP_CLIENT_HANDLE_H_
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__) || defined(__linux)
#include <signal.h>
#endif
#include "socket_io.h"
#include "session.h"
#include "rtsp_message.h"
struct thd_arg_st
{
    socket_t client_sock_fd;
    int client_port;
    int auth; // 0 1
    char client_ip[40];
    char user_name[30];
    char password[30];
    void *owner;
    void (*finish)(struct thd_arg_st *arg, int transferred);
};
// thread, Handling RTSP client connections
// arg:struct thd_arg_st
void *doClientThd(void *arg);
int rtspServerStopping(void);
#endif
