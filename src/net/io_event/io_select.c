/**
 * @file io_select.c
 * @brief Windows select 事件循环，通过回环套接字通知关注集合变化。
 *
 * registry_lock 保护登记表和关注掩码。dispatch_lock 保护等待快照及事件回收。
 * 外部操作通过 dispatch_gate 唤醒当前等待并排队取得派发锁。队列写关注更新
 * 只短暂使用登记表锁，可从送帧线程通知 select 重建下一批快照。
 */

/* 每个集合可容纳 1024 个客户端事件及一个内部唤醒套接字。 */
#if defined(_WIN32) && !defined(FD_SETSIZE)
#define FD_SETSIZE 1025
#endif
#include "io_event.h"
#include "platform/rtsp_result.h"

#if defined(_WIN32) || defined(_WIN64)
#include "logger.h"
#include "net/socket_outbox.h"

#include <stdatomic.h>

#define SELECT_MAX (FD_SETSIZE - 1)

static socket_t wake_reader = INVALID_SOCKET;
static socket_t wake_writer = INVALID_SOCKET;
static atomic_int running;
static mthread_mutex_t registry_lock;
static mthread_mutex_t dispatch_lock;
static mthread_mutex_t dispatch_gate;
static event_data_ptr_t *retired;
static event_data_ptr_t *event_listen[SELECT_MAX];
static event_callbacks_t callbacks;

static void wakeEventLoop(void);

/**
 * @brief 串行进入派发锁，避免已被唤醒的事件线程抢先进入下一次 select。
 * @param wake 外部线程传 1，在持入口锁时唤醒当前等待。事件线程传 0。
 */
static void enterDispatch(int wake) {
    mthread_mutex_lock(&dispatch_gate);
    if (wake) wakeEventLoop();
    mthread_mutex_lock(&dispatch_lock);
    mthread_mutex_unlock(&dispatch_gate);
}

/** @brief 唤醒正在等待的 select，再取得外部操作使用的派发锁。 */
void lockEventDispatch(void) { enterDispatch(1); }

/** @brief 释放当前线程持有的派发锁。 */
void unlockEventDispatch(void) { mthread_mutex_unlock(&dispatch_lock); }

/** @brief 保存事件线程调用的读、写和关闭回调。 */
void setEventCallback(event_callback_t read, event_callback_t write, event_callback_t close) {
    callbacks = (event_callbacks_t){read, write, close};
}

/** @brief 释放由事件层独立持有的回环唤醒套接字。 */
static void closeWakeSockets(void) {
    if (wake_reader != INVALID_SOCKET) closesocket(wake_reader);
    if (wake_writer != INVALID_SOCKET) closesocket(wake_writer);
    wake_reader = INVALID_SOCKET;
    wake_writer = INVALID_SOCKET;
}

/**
 * @brief 创建供 select 安全唤醒的本机 UDP 套接字对。
 * @return 成功返回 0，失败时释放已经创建的套接字并返回负值。
 */
static int openWakeSockets(void) {
    struct sockaddr_in reader_address = {0};
    int address_size = sizeof(reader_address);
    reader_address.sin_family = AF_INET;
    reader_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct sockaddr_in writer_address = reader_address;
    wake_reader = socket(AF_INET, SOCK_DGRAM, 0);
    wake_writer = socket(AF_INET, SOCK_DGRAM, 0);
    if (wake_reader != INVALID_SOCKET && wake_writer != INVALID_SOCKET &&
        bind(wake_reader, (struct sockaddr *)&reader_address, address_size) == 0 &&
        bind(wake_writer, (struct sockaddr *)&writer_address, address_size) == 0 &&
        getsockname(wake_reader, (struct sockaddr *)&reader_address, &address_size) == 0 &&
        connect(wake_writer, (struct sockaddr *)&reader_address, address_size) == 0 &&
        getsockname(wake_writer, (struct sockaddr *)&writer_address, &address_size) == 0 &&
        connect(wake_reader, (struct sockaddr *)&writer_address, address_size) == 0 &&
        setNonBlock(wake_reader) == 0 && setNonBlock(wake_writer) == 0) {
        return RTSP_RESULT_OK;
    }
    LOG_ERROR("Failed to create select wakeup sockets error=%d", WSAGetLastError());
    closeWakeSockets();
    return RTSP_RESULT_ERROR;
}

/** @brief 唤醒 select 重建关注集合，写入失败时由有界轮询兜底。 */
static void wakeEventLoop(void) {
    const char signal = 1;
    if (send(wake_writer, &signal, sizeof(signal), 0) < 0) {
        int error = socketLastError();
        if (!socketErrorIsTransient(error)) {
            LOG_DEBUG("Failed to wake select event loop: bounded poll will retry error=%d", error);
        }
    }
}

/** @brief 创建事件表、同步资源和回环唤醒通道。 */
int createEvent(void) {
    if (openWakeSockets() < 0) return RTSP_RESULT_ERROR;
    int result = mthread_mutex_init(&registry_lock, NULL);
    if (result != 0) {
        LOG_ERROR("Failed to initialize select registry lock error=%d", result);
        closeWakeSockets();
        return RTSP_RESULT_ERROR;
    }
    result = mthread_mutex_init(&dispatch_lock, NULL);
    if (result != 0) {
        LOG_ERROR("Failed to initialize select dispatch lock error=%d", result);
        mthread_mutex_destroy(&registry_lock);
        closeWakeSockets();
        return RTSP_RESULT_ERROR;
    }
    result = mthread_mutex_init(&dispatch_gate, NULL);
    if (result != 0) {
        LOG_ERROR("Failed to initialize select dispatch gate error=%d", result);
        mthread_mutex_destroy(&dispatch_lock);
        mthread_mutex_destroy(&registry_lock);
        closeWakeSockets();
        return RTSP_RESULT_ERROR;
    }
    memset(event_listen, 0, sizeof(event_listen));
    retired = NULL;
    atomic_store(&running, 1);
    return RTSP_RESULT_OK;
}

/** @brief 在当前批次处理结束后释放已移除的事件。 */
static void freeRetiredEvents(void) {
    while (retired != NULL) {
        event_data_ptr_t *next = retired->next_pending_free;
        free(retired);
        retired = next;
    }
}

/** @brief 关闭已停止的 select 事件环境。 */
int closeEvent(void) {
    freeRetiredEvents();
    closeWakeSockets();
    mthread_mutex_destroy(&registry_lock);
    mthread_mutex_destroy(&dispatch_lock);
    mthread_mutex_destroy(&dispatch_gate);
    return RTSP_RESULT_OK;
}

/** @brief 向 select 监听集合登记事件，槽位耗尽时返回负值。 */
int addEvent(int events, event_data_ptr_t *event) {
    if (event == NULL) {
        LOG_ERROR("Failed to register select event: event is null");
        return RTSP_RESULT_ERROR;
    }
    mthread_mutex_lock(&registry_lock);
    for (size_t i = 0; i < SELECT_MAX; ++i) {
        if (event_listen[i] != NULL) continue;
        event->events = events;
        event->active = 1;
        event_listen[i] = event;
        mthread_mutex_unlock(&registry_lock);
        wakeEventLoop();
        return RTSP_RESULT_OK;
    }
    mthread_mutex_unlock(&registry_lock);
    LOG_ERROR("Select event table is full");
    return RTSP_RESULT_ERROR;
}

/**
 * @brief 更新事件在下次 select 中的可写关注。
 * @param event_owner 已登记且在队列生命周期内有效的事件。
 * @param enabled 为真时关注可写事件，队列排空后传假。
 * @return Windows 在用户态更新关注集合，返回 0。
 */
int setEventWritable(void *event_owner, int enabled) {
    if (event_owner == NULL) {
        LOG_ERROR("Failed to update select write interest: event is null");
        return RTSP_RESULT_ERROR;
    }
    event_data_ptr_t *event = event_owner;
    mthread_mutex_lock(&registry_lock);
    int old = event->events;
    event->events = enabled ? old | EVENT_OUT : old & ~EVENT_OUT;
    mthread_mutex_unlock(&registry_lock);

    /* 取消关注发生在事件线程内，下一轮会自然刷新，启用则可能来自送帧线程。 */
    if (enabled && !(old & EVENT_OUT)) wakeEventLoop();
    return RTSP_RESULT_OK;
}

/** @brief 从监听集合移除事件，调用方随后退役对象。 */
int delEvent(event_data_ptr_t *event) {
    if (event == NULL) {
        LOG_ERROR("Failed to remove select event: event is null");
        return RTSP_RESULT_ERROR;
    }
    mthread_mutex_lock(&registry_lock);
    for (size_t i = 0; i < SELECT_MAX; ++i) {
        if (event_listen[i] != event) continue;
        event_listen[i] = NULL;
        mthread_mutex_unlock(&registry_lock);
        wakeEventLoop();
        return RTSP_RESULT_OK;
    }
    mthread_mutex_unlock(&registry_lock);
    LOG_ERROR("Failed to remove select event: socket is not registered fd=%llu", (unsigned long long)event->fd);
    return RTSP_RESULT_ERROR;
}

/** @brief 退役对象，允许当前 select 快照继续持有它直到本轮结束。 */
void retireEventData(event_data_ptr_t *event) {
    if (event == NULL) return;
    event->active = 0;
    event->next_pending_free = retired;
    retired = event;
}

typedef struct {
    fd_set readable;                   /* 读关注集合，含内部唤醒套接字。 */
    fd_set writable;                   /* 只包含当前有待提交数据的连接。 */
    fd_set errors;                     /* 异常关注集合。 */
    event_data_ptr_t *events[SELECT_MAX]; /* 与三个集合一起取出的客户端事件指针。 */
    size_t count;                      /* 本批次需要检查的客户端事件数。 */
} SelectSnapshot;

/** @brief 在一个注册表快照中同时建立套接字集合和对象列表。 */
static void prepareSnapshot(SelectSnapshot *snapshot) {
    FD_ZERO(&snapshot->readable);
    FD_ZERO(&snapshot->writable);
    FD_ZERO(&snapshot->errors);
    FD_SET(wake_reader, &snapshot->readable);
    snapshot->count = 0;

    mthread_mutex_lock(&registry_lock);
    for (size_t i = 0; i < SELECT_MAX; ++i) {
        event_data_ptr_t *event = event_listen[i];
        if (event == NULL) continue;
        snapshot->events[snapshot->count++] = event;
        if (event->events & EVENT_IN) FD_SET(event->fd, &snapshot->readable);
        if (event->events & EVENT_OUT) FD_SET(event->fd, &snapshot->writable);
        if (event->events & EVENT_ERR) FD_SET(event->fd, &snapshot->errors);
    }
    mthread_mutex_unlock(&registry_lock);
}

/** @brief 派发当前快照的就绪事件，跳过已退役的旧对象。 */
static void dispatchSnapshot(const SelectSnapshot *snapshot) {
    for (size_t i = 0; i < snapshot->count; ++i) {
        event_data_ptr_t *event = snapshot->events[i];
        if (!event->active) continue;

        int closing = FD_ISSET(event->fd, &snapshot->readable) &&
                      callbacks.event_in && callbacks.event_in(event) < 0;
        closing |= FD_ISSET(event->fd, &snapshot->errors) != 0;
        if (!closing && FD_ISSET(event->fd, &snapshot->writable) && callbacks.event_out) {
            closing = callbacks.event_out(event) < 0;
        }
        if (closing && callbacks.event_close) callbacks.event_close(event);
    }
}

/** @brief 有界清除已经收到的唤醒数据，让客户端事件获得派发机会。 */
static void drainWakeSocket(void) {
    char signal;
    for (int i = 0; i < 64 && recv(wake_reader, &signal, sizeof(signal), 0) > 0; ++i) {}
}

/**
 * @brief 等待 select 就绪事件并清理失败连接。
 * @note 持派发锁等待，避免同时关闭快照中的 Winsock 套接字。
 *       外部线程先发送唤醒信号再请求派发锁，送帧线程更新可写关注只使用注册表锁。
 */
void *startEventLoop(void *arg) {
    (void)arg;
    SelectSnapshot snapshot;
    while (atomic_load(&running)) {
        enterDispatch(0);
        prepareSnapshot(&snapshot);
        struct timeval timeout = {0, 20000};
        int count = select(0, &snapshot.readable, &snapshot.writable, &snapshot.errors, &timeout);
        if (count < 0) {
            int error = WSAGetLastError();
            unlockEventDispatch();
            if (error == WSAEINTR) continue;
            LOG_ERROR("Failed to wait for select events error=%d", error);
            break;
        }
        /* 唤醒数据只用于更新下一轮集合，当前快照仍可处理同时到达的客户端事件。 */
        if (count > 0 && FD_ISSET(wake_reader, &snapshot.readable)) drainWakeSocket();

        event_data_ptr_t *failed;
        while ((failed = socketOutboxNextFailed()) != NULL) {
            if (callbacks.event_close) callbacks.event_close(failed);
        }
        if (count > 0) dispatchSnapshot(&snapshot);
        freeRetiredEvents();
        unlockEventDispatch();
    }
    return NULL;
}

/** @brief 请求退出并唤醒 select，调用方负责等待线程结束。 */
void stopEventLoop(void) {
    atomic_store(&running, 0);
    wakeEventLoop();
}
#endif
