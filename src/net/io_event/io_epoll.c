/**
 * @file io_epoll.c
 * @brief Linux epoll 事件循环，按发送队列状态订阅 TCP 可写事件。
 *
 * 内核就绪批次保存事件指针。连接删除时先从 epoll 移除并标记退役，
 * 当前批次处理完成后才释放内存，避免仍在批次中的旧指针失效。
 */
#include "io_event.h"
#include "platform/rtsp_result.h"

#if defined(__linux__) || defined(__linux)
#include "logger.h"
#include "net/socket_outbox.h"

#include <stdatomic.h>

/* 等待上限用于定期清理失败队列和观察停服标志。 */
#define EPOLL_WAIT_MS 10
#define EPOLL_BATCH_SIZE 1024

static int epoll_fd;
static atomic_int running;
static mthread_mutex_t dispatch_lock;
static event_data_ptr_t *retired;
static event_callbacks_t callbacks;

/** @brief 取得事件派发锁，保护客户端及事件对象的回收。 */
void lockEventDispatch(void) { mthread_mutex_lock(&dispatch_lock); }

/** @brief 释放当前线程持有的事件派发锁。 */
void unlockEventDispatch(void) { mthread_mutex_unlock(&dispatch_lock); }

/** @brief 保存事件线程调用的读、写和关闭回调。 */
void setEventCallback(event_callback_t read, event_callback_t write, event_callback_t close) {
    callbacks = (event_callbacks_t){read, write, close};
}

/** @brief 创建一次服务生命周期使用的 epoll 实例。 */
int createEvent(void) {
    epoll_fd = epoll_create(EPOLL_BATCH_SIZE);
    if (epoll_fd < 0) {
        LOG_ERROR("Failed to create epoll instance errno=%d", errno);
        return RTSP_RESULT_ERROR;
    }
    int result = mthread_mutex_init(&dispatch_lock, NULL);
    if (result != 0) {
        LOG_ERROR("Failed to initialize epoll dispatch lock error=%d", result);
        close(epoll_fd);
        return RTSP_RESULT_ERROR;
    }
    retired = NULL;
    atomic_store(&running, 1);
    return RTSP_RESULT_OK;
}

/** @brief 释放已从 epoll 移除、且本次事件批次已用完的对象。 */
static void freeRetiredEvents(void) {
    while (retired != NULL) {
        event_data_ptr_t *next = retired->next_pending_free;
        free(retired);
        retired = next;
    }
}

/** @brief 在事件线程完全退出后关闭 epoll 实例。 */
int closeEvent(void) {
    freeRetiredEvents();
    if (close(epoll_fd) < 0) LOG_ERROR("Failed to close epoll instance errno=%d", errno);
    mthread_mutex_destroy(&dispatch_lock);
    return RTSP_RESULT_OK;
}

/** @brief 按给定关注掩码登记连接，由调用方串行化登记和移除。 */
int addEvent(int events, event_data_ptr_t *event) {
    if (event == NULL) {
        LOG_ERROR("Failed to register epoll event: event is null");
        return RTSP_RESULT_ERROR;
    }
    struct epoll_event item = {.events = (uint32_t)events, .data.ptr = event};
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, event->fd, &item) < 0) {
        LOG_ERROR("Failed to register epoll event fd=%d errno=%d", event->fd, errno);
        return RTSP_RESULT_ERROR;
    }
    event->events = events;
    event->active = 1;
    return RTSP_RESULT_OK;
}

/**
 * @brief 根据待发送数据切换 EPOLLOUT。
 * @param event_owner 已登记且在队列生命周期内有效的事件。
 * @param enabled 为真时关注可写事件，队列排空后传假。
 * @return 修改成功或掩码未变化返回 0，系统调用失败返回负值。
 * @note 由队列锁串行化掩码修改。epoll_ctl 会唤醒等待当前可写套接字的 epoll_wait。
 */
int setEventWritable(void *event_owner, int enabled) {
    if (event_owner == NULL) {
        LOG_ERROR("Failed to update epoll write interest: event is null");
        return RTSP_RESULT_ERROR;
    }
    event_data_ptr_t *event = event_owner;
    int events = enabled ? event->events | EVENT_OUT : event->events & ~EVENT_OUT;
    if (events == event->events) return RTSP_RESULT_OK;
    struct epoll_event item = {.events = (uint32_t)events, .data.ptr = event};
    if (epoll_ctl(epoll_fd, EPOLL_CTL_MOD, event->fd, &item) < 0) {
        LOG_ERROR("Failed to update epoll write interest fd=%d errno=%d", event->fd, errno);
        return RTSP_RESULT_ERROR;
    }
    event->events = events;
    return RTSP_RESULT_OK;
}

/** @brief 从内核监听集合移除事件，调用方随后退役事件对象。 */
int delEvent(event_data_ptr_t *event) {
    if (event == NULL) {
        LOG_ERROR("Failed to remove epoll event: event is null");
        return RTSP_RESULT_ERROR;
    }
    if (epoll_ctl(epoll_fd, EPOLL_CTL_DEL, event->fd, NULL) < 0) {
        LOG_ERROR("Failed to remove epoll event fd=%d errno=%d", event->fd, errno);
        return RTSP_RESULT_ERROR;
    }
    return RTSP_RESULT_OK;
}

/** @brief 标记事件退役，由事件线程在当前批次处理结束后释放。 */
void retireEventData(event_data_ptr_t *event) {
    if (event == NULL) return;
    event->active = 0;
    event->next_pending_free = retired;
    retired = event;
}

/** @brief 处理同一连接的可读、关闭和可写事件。 */
static void dispatchEvent(const struct epoll_event *item) {
    event_data_ptr_t *event = item->data.ptr;
    if (event == NULL || !event->active) return;

    /* 先交给读回调处理可读数据。出现关闭条件后跳过写回调，由连接层统一回收。 */
    uint32_t ready = item->events;
    int closing = (ready & EPOLLIN) && callbacks.event_in && callbacks.event_in(event) < 0;
    closing |= (ready & (EPOLLERR | EPOLLRDHUP | EPOLLHUP)) != 0;
    if (!closing && (ready & EPOLLOUT) && callbacks.event_out) {
        closing = callbacks.event_out(event) < 0;
    }
    if (closing && callbacks.event_close) callbacks.event_close(event);
}

/**
 * @brief 等待并派发连接事件，并清理失败的 TCP 发送队列。
 * @note 等待期间不持有派发锁。其他线程只退役对象，由本线程消费完事件快照后释放。
 */
void *startEventLoop(void *arg) {
    (void)arg;
    struct epoll_event events[EPOLL_BATCH_SIZE];
    while (atomic_load(&running)) {
        int count = epoll_wait(epoll_fd, events, EPOLL_BATCH_SIZE, EPOLL_WAIT_MS);
        if (count < 0) {
            if (errno == EINTR) continue; /* todo:这里是什么错误，需要打印加sleep再进入下一轮循环吗 */
            LOG_ERROR("Failed to wait for epoll events errno=%d", errno);
            break;
        }

        lockEventDispatch();
        /* 积压失败即使没有产生新的 epoll 事件，也由本轮主动检查并回收。 */
        event_data_ptr_t *failed;
        while ((failed = socketOutboxNextFailed()) != NULL) {
            if (callbacks.event_close) callbacks.event_close(failed);
        }
        for (int i = 0; i < count; ++i) dispatchEvent(&events[i]);
        freeRetiredEvents();
        unlockEventDispatch();
    }
    return NULL;
}

/** @brief 请求退出，epoll_wait 的有界等待结束后事件线程观察到退出标志。 */
void stopEventLoop(void) { atomic_store(&running, 0); }
#endif
