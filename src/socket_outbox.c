/**
 * @file socket_outbox.c
 * @brief 管理 RTSP TCP 客户端的有界发送队列。
 *
 * RTSP 响应以及 TCP 交织传输的 RTP、RTCP 数据统一进入对应客户端的发送队列。
 * 队列负责保存待发送字节和短写进度，由 IO 事件线程执行非阻塞发送，并隔离慢客户端。
 */
#include "socket_outbox.h"
#include "mthread.h"
#include "logger.h"

/* 单客户端队列上限，避免慢客户端导致进程内存持续增长。 */
#define SOCKET_OUTBOX_MAX_BYTES (4U * 1024U * 1024U)
/* 单次可写事件的发送预算，避免单个大队列长期占用 IO 事件线程。 */
#define SOCKET_OUTBOX_FLUSH_BUDGET (256U * 1024U)
/* 限制内核发送缓冲，让服务端能够及时感知客户端读取速度。 */
#define SOCKET_OUTBOX_KERNEL_SEND_BUFFER (64U * 1024U)

/**
 * @brief 表示队列中的一段连续待发送数据。
 */
typedef struct SocketOutboxChunk {
    struct SocketOutboxChunk *next; /* 指向下一段数据。 */
    size_t data_size;               /* 当前数据段的总字节数。 */
    size_t sent_size;               /* 当前数据段已经发送的字节数。 */
    char data[];                    /* 紧随结构体分配的字节内容。 */
} SocketOutboxChunk;

/**
 * @brief 保存一个 TCP 客户端的发送状态和待发送数据。
 */
typedef struct SocketOutbox {
    struct SocketOutbox *next;       /* 注册表中的下一个客户端队列。 */
    socket_t client_fd;              /* 所属客户端的 TCP 套接字。 */
    int failed;                      /* 队列或套接字是否已发生不可恢复错误。 */
    int failure_reported;            /* 失败状态是否已通知 IO 事件线程。 */
    int close_when_drained;          /* 队列清空后是否请求关闭连接。 */
    void *event_owner;               /* IO 事件层对象的借用指针，不由本模块释放。 */
    size_t pending_bytes;            /* 队列中尚未发送的总字节数。 */
    SocketOutboxChunk *head;         /* 最早一段待发送数据。 */
    SocketOutboxChunk *tail;         /* 最新一段待发送数据。 */
} SocketOutbox;

/* 以下全局状态由 socket_outbox_lock 保护；销毁时要求所有工作线程已退出。 */
static SocketOutbox *socket_outbox_list;
static mthread_mutex_t socket_outbox_lock;
static int socket_outbox_initialized;

/**
 * @brief 初始化模块级客户端队列注册表。
 * @return 成功返回 0；互斥锁初始化失败时返回 -1。
 * @note 必须在启动工作线程前调用。
 */
int socketOutboxInit(void) {
    if (mthread_mutex_init(&socket_outbox_lock, NULL) != 0) {
        LOG_ERROR("初始化 TCP 发送队列互斥锁失败");
        return -1;
    }

    socket_outbox_list = NULL;
    socket_outbox_initialized = 1;
    return 0;
}

/**
 * @brief 释放一个客户端队列及其尚未发送的数据段。
 * @param outbox 待释放的客户端队列。
 * @note 调用者必须持有队列锁，或确保所有工作线程已经停止。
 */
static void socketOutboxFree(SocketOutbox *outbox) {
    SocketOutboxChunk *chunk = outbox->head;
    while (chunk != NULL) {
        SocketOutboxChunk *next_chunk = chunk->next;
        free(chunk);
        chunk = next_chunk;
    }
    free(outbox);
}

/**
 * @brief 销毁所有客户端发送队列和模块级互斥锁。
 * @note 只允许在所有访问队列的工作线程退出后调用。
 */
void socketOutboxDestroy(void) {
    SocketOutbox *outbox = socket_outbox_list;
    while (outbox != NULL) {
        SocketOutbox *next_outbox = outbox->next;
        socketOutboxFree(outbox);
        outbox = next_outbox;
    }

    socket_outbox_list = NULL;
    socket_outbox_initialized = 0;
    mthread_mutex_destroy(&socket_outbox_lock);
}

/**
 * @brief 在注册表中按套接字查找客户端队列。
 * @param client_fd 要查找的客户端套接字。
 * @return 找到时返回对应队列；未找到时返回 NULL。
 * @note 调用者必须持有 socket_outbox_lock，返回指针仅在锁保护期间有效。
 */
static SocketOutbox *socketOutboxFind(socket_t client_fd) {
    SocketOutbox *outbox = socket_outbox_list;
    while (outbox != NULL) {
        if (outbox->client_fd == client_fd) {
            return outbox;
        }
        outbox = outbox->next;
    }
    return NULL;
}

/**
 * @brief 注册客户端 TCP 套接字并启用非阻塞发送。
 * @param client_fd 已完成连接协商的客户端套接字。
 * @return 成功返回 0；参数配置或内存分配失败时返回 -1。
 * @note 同时限制内核发送缓冲，避免待发送数据大量堆积在内核中而无法及时发现慢客户端。
 */
int socketOutboxAttach(socket_t client_fd) {
    if (!socket_outbox_initialized) {
        LOG_ERROR("注册 TCP 发送队列失败：模块尚未初始化 fd=%llu",
                  (unsigned long long)client_fd);
        return -1;
    }

    SocketOutbox *outbox = calloc(1, sizeof(*outbox));
    if (outbox == NULL) {
        LOG_ERROR("分配 TCP 发送队列失败 fd=%llu",
                  (unsigned long long)client_fd);
        return -1;
    }
    outbox->client_fd = client_fd;

    /* 先限制内核缓冲区；配置失败时不把不完整的队列挂入全局注册表。 */
    int kernel_send_buffer = SOCKET_OUTBOX_KERNEL_SEND_BUFFER;
    if (setsockopt(client_fd, SOL_SOCKET, SO_SNDBUF,
                   (const char *)&kernel_send_buffer, sizeof(kernel_send_buffer)) != 0) {
#ifdef _WIN32
        LOG_ERROR("设置客户端内核发送缓冲失败 fd=%llu error=%d",
                  (unsigned long long)client_fd, WSAGetLastError());
#else
        LOG_ERROR("设置客户端内核发送缓冲失败 fd=%llu error=%d",
                  (unsigned long long)client_fd, errno);
#endif
        free(outbox);
        return -1;
    }

    /* 发送统一交由 IO 事件线程按可写事件推进。 */
    setNonBlock(client_fd);

    mthread_mutex_lock(&socket_outbox_lock);
    outbox->next = socket_outbox_list;
    socket_outbox_list = outbox;
    mthread_mutex_unlock(&socket_outbox_lock);
    return 0;
}

/**
 * @brief 标记客户端队列失败并中断对应套接字。
 * @param outbox 发生错误的客户端队列。
 * @param reason 失败原因，用于日志记录。
 * @note 调用者必须持有 socket_outbox_lock；IO 事件线程随后负责删除客户端并释放套接字。
 */
static void socketOutboxFail(SocketOutbox *outbox, const char *reason) {
    if (!outbox->failed) {
        LOG_WARN("关闭 RTSP 客户端发送连接：原因=%s fd=%llu 待发送字节=%zu",
                 reason, (unsigned long long)outbox->client_fd, outbox->pending_bytes);
    }
    outbox->failed = 1;

    /* shutdown 用于唤醒正在等待该连接状态的 IO 层；套接字由事件层统一清理。 */
#ifdef _WIN32
    shutdown(outbox->client_fd, SD_BOTH);
#else
    shutdown(outbox->client_fd, SHUT_RDWR);
#endif
}

/**
 * @brief 将数据复制到指定客户端的有界发送队列。
 * @param client_fd 目标客户端套接字。
 * @param data 待发送数据。
 * @param size 数据字节数。
 * @param handled 输出参数：1 表示该套接字由队列接管，0 表示未接管。
 * @return 已接管时成功返回入队字节数，失败返回 -1；未接管时返回 -1 并令 handled 为 0。
 * @note 队列达到上限时立即关闭当前客户端，不等待消费者释放空间。
 */
int socketOutboxSend(socket_t client_fd, const char *data, size_t size, int *handled) {
    if (handled == NULL) {
        LOG_ERROR("提交 TCP 发送数据失败：handled 参数为空 fd=%llu",
                  (unsigned long long)client_fd);
        return -1;
    }
    *handled = 0;

    /* 未接管的套接字属于握手阶段，由上层使用带超时的直接发送逻辑。 */
    if (!socket_outbox_initialized) {
        return -1;
    }

    mthread_mutex_lock(&socket_outbox_lock);
    SocketOutbox *outbox = socketOutboxFind(client_fd);
    if (outbox == NULL) {
        mthread_mutex_unlock(&socket_outbox_lock);
        return -1;
    }
    *handled = 1;

    /* 校验数据指针和容量，避免无效输入或整数溢出突破队列上限。 */
    if ((data == NULL && size != 0) || outbox->failed) {
        socketOutboxFail(outbox, outbox->failed ? "连接已处于失败状态" : "发送数据指针为空");
        mthread_mutex_unlock(&socket_outbox_lock);
        return -1;
    }
    /* 零长度提交没有需要发送的字节，直接视为成功，避免生成空数据段。 */
    if (size == 0) {
        mthread_mutex_unlock(&socket_outbox_lock);
        return 0;
    }
    if (size > SOCKET_OUTBOX_MAX_BYTES - outbox->pending_bytes) {
        socketOutboxFail(outbox, "待发送数据超过队列上限");
        mthread_mutex_unlock(&socket_outbox_lock);
        return -1;
    }

    /* 单独分配数据段并复制内容，使调用方可立即复用原始媒体缓冲区。 */
    SocketOutboxChunk *chunk = malloc(sizeof(*chunk) + size);
    if (chunk == NULL) {
        socketOutboxFail(outbox, "分配待发送数据失败");
        mthread_mutex_unlock(&socket_outbox_lock);
        return -1;
    }
    chunk->next = NULL;
    chunk->data_size = size;
    chunk->sent_size = 0;
    if (size > 0) {
        memcpy(chunk->data, data, size);
    }

    /* 追加到队尾，保证 RTSP 响应和交织 RTP/RTCP 数据按提交顺序发送。 */
    if (outbox->tail != NULL) {
        outbox->tail->next = chunk;
    } else {
        outbox->head = chunk;
    }
    outbox->tail = chunk;
    outbox->pending_bytes += size;
    mthread_mutex_unlock(&socket_outbox_lock);
    return (int)size;
}

/**
 * @brief 非阻塞发送指定客户端队列中的部分数据。
 * @param client_fd 目标客户端套接字。
 * @return 队列仍可使用时返回 0；连接失败或要求排空后关闭时返回 -1。
 * @note 暂不可写时立即返回；短写进度保留到下次可写事件继续发送。
 */
int socketOutboxFlush(socket_t client_fd) {
    size_t remaining_budget = SOCKET_OUTBOX_FLUSH_BUDGET;
    mthread_mutex_lock(&socket_outbox_lock);
    SocketOutbox *outbox = socketOutboxFind(client_fd);
    if (outbox == NULL) {
        mthread_mutex_unlock(&socket_outbox_lock);
        return 0;
    }

    /* 限制每轮发送量，避免一个大队列长期占用事件循环。 */
    while (!outbox->failed && outbox->head != NULL && remaining_budget > 0) {
        SocketOutboxChunk *chunk = outbox->head;
        size_t send_size = chunk->data_size - chunk->sent_size;
        if (send_size > remaining_budget) {
            send_size = remaining_budget;
        }

#ifdef MSG_NOSIGNAL
        int sent_size = send(client_fd, chunk->data + chunk->sent_size,
                             send_size, MSG_NOSIGNAL);
#else
        int sent_size = send(client_fd, chunk->data + chunk->sent_size,
                             (int)send_size, 0);
#endif
        if (sent_size < 0) {
#ifdef _WIN32
            int socket_error = WSAGetLastError();
            if (socket_error == WSAEWOULDBLOCK || socket_error == WSAEINTR) {
                break;
            }
#else
            int socket_error = errno;
            if (socket_error == EAGAIN || socket_error == EWOULDBLOCK || socket_error == EINTR) {
                break;
            }
#endif
            socketOutboxFail(outbox, "套接字发送失败");
            break;
        }
        if (sent_size == 0) {
            socketOutboxFail(outbox, "套接字发送返回零字节");
            break;
        }

        /* 只扣除本次实际发出的字节数，未发送部分留待下次可写事件处理。 */
        chunk->sent_size += (size_t)sent_size;
        outbox->pending_bytes -= (size_t)sent_size;
        remaining_budget -= (size_t)sent_size;

        /* 当前数据段完全发送后释放，并继续处理队列中的下一段。 */
        if (chunk->sent_size == chunk->data_size) {
            outbox->head = chunk->next;
            if (outbox->head == NULL) {
                outbox->tail = NULL;
            }
            free(chunk);
        }
    }

    int should_close = outbox->failed ||
                       (outbox->close_when_drained && outbox->head == NULL);
    mthread_mutex_unlock(&socket_outbox_lock);
    return should_close ? -1 : 0;
}

/**
 * @brief 从注册表移除客户端队列并丢弃剩余数据。
 * @param client_fd 要移除的客户端套接字。
 * @note 应在真正关闭套接字前调用，避免描述符复用后命中旧队列。
 */
void socketOutboxRemove(socket_t client_fd) {
    if (!socket_outbox_initialized) {
        return;
    }

    mthread_mutex_lock(&socket_outbox_lock);
    SocketOutbox **entry = &socket_outbox_list;
    while (*entry != NULL && (*entry)->client_fd != client_fd) {
        entry = &(*entry)->next;
    }
    if (*entry != NULL) {
        SocketOutbox *outbox = *entry;
        *entry = outbox->next;
        socketOutboxFree(outbox);
    }
    mthread_mutex_unlock(&socket_outbox_lock);
}

/**
 * @brief 关联 IO 事件层负责清理连接的对象。
 * @param client_fd 客户端套接字。
 * @param event_owner IO 事件对象的借用指针。
 * @note 对象生命周期由事件层管理，本模块不负责释放。
 */
void socketOutboxSetOwner(socket_t client_fd, void *event_owner) {
    if (!socket_outbox_initialized) {
        LOG_ERROR("关联 TCP 发送队列事件对象失败：模块尚未初始化 fd=%llu",
                  (unsigned long long)client_fd);
        return;
    }

    mthread_mutex_lock(&socket_outbox_lock);
    SocketOutbox *outbox = socketOutboxFind(client_fd);
    if (outbox != NULL) {
        outbox->event_owner = event_owner;
    }
    mthread_mutex_unlock(&socket_outbox_lock);
}

/**
 * @brief 取出一个尚未通知 IO 事件线程的待关闭连接对象。
 * @return 找到时返回事件对象；没有待处理对象时返回 NULL。
 * @note 先在锁内标记已通知，再解锁后由调用方执行事件回调，避免锁顺序反转。
 */
void *socketOutboxNextFailed(void) {
    void *event_owner = NULL;
    if (!socket_outbox_initialized) {
        return NULL;
    }

    mthread_mutex_lock(&socket_outbox_lock);
    for (SocketOutbox *outbox = socket_outbox_list;
         outbox != NULL; outbox = outbox->next) {
        int queue_drained_for_close = outbox->close_when_drained && outbox->head == NULL;
        if ((outbox->failed || queue_drained_for_close) &&
            !outbox->failure_reported && outbox->event_owner != NULL) {
            outbox->failure_reported = 1;
            event_owner = outbox->event_owner;
            break;
        }
    }
    mthread_mutex_unlock(&socket_outbox_lock);
    return event_owner;
}

/**
 * @brief 请求在待发送数据排空后关闭客户端连接。
 * @param client_fd 客户端套接字。
 * @note 用于 TEARDOWN，确保响应数据有机会先发送完毕。
 */
void socketOutboxCloseAfterDrain(socket_t client_fd) {
    if (!socket_outbox_initialized) {
        LOG_ERROR("设置排空后关闭失败：模块尚未初始化 fd=%llu",
                  (unsigned long long)client_fd);
        return;
    }

    mthread_mutex_lock(&socket_outbox_lock);
    SocketOutbox *outbox = socketOutboxFind(client_fd);
    if (outbox != NULL) {
        outbox->close_when_drained = 1;
    }
    mthread_mutex_unlock(&socket_outbox_lock);
}
