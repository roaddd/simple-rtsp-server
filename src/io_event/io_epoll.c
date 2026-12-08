/**
 * @file io_epoll.c
 * @brief Linux epoll 事件循环。
 *
 * 串行派发客户端事件和积压失败清理；事件对象延迟释放，停止后由宿主控制流程等待线程退出。
 */
#include "io_event.h"

#include "logger.h"
#include <stdatomic.h>
#include "socket_outbox.h"
#if defined(__linux__) || defined(__linux)
#define EVENT_DEBUG
#define EPOLL_MAX   1024
static int epoll_fd;
static atomic_int run_flag;
static int event_listen_cnt = 0;
static mthread_mutex_t mut_epoll;
static mthread_mutex_t dispatch_lock;
/**
 * @brief 取得事件派发保护锁。
 * @note 防止外部删除流时与当前事件批次并发释放客户端。
 */
void lockEventDispatch(void) { mthread_mutex_lock(&dispatch_lock); }
/**
 * @brief 释放事件派发保护锁。
 * @note 必须与当前线程取得的派发锁配对。
 */
void unlockEventDispatch(void) { mthread_mutex_unlock(&dispatch_lock); }
/* 延迟释放队列：event_close 可能发生在 epoll_wait 当前批次处理中，先挂队列，批次结束后再 free。 */
static event_data_ptr_t *pending_free_list = NULL;
event_callbacks_t event_callbacks = {NULL, NULL, NULL};
void setEventCallback(event_callback_t event_in, event_callback_t event_out, event_callback_t event_close){
    event_callbacks.event_in = event_in;
    event_callbacks.event_out = event_out;
    event_callbacks.event_close = event_close;
    return;
}
static void freeRetiredEventData(void);
/**
 * @brief 初始化可重复启动的 epoll 事件环境。
 * @note 重置退出标志、监听计数和退役队列。
 */
int createEvent(){
    atomic_store(&run_flag, 1);
    event_listen_cnt = 0;
    pending_free_list = NULL;
    epoll_fd = epoll_create(EPOLL_MAX);
    if(epoll_fd < 0){
        printf("create efd in %s err %d\n", __func__, epoll_fd);
        return -1;
    }
    mthread_mutex_init(&mut_epoll, NULL);
    mthread_mutex_init(&dispatch_lock, NULL);
    return 0;
}
/**
 * @brief 关闭已停止的 epoll 事件环境。
 * @note 先释放剩余退役对象，再关闭描述符和销毁互斥锁。
 */
int closeEvent(){
    freeRetiredEventData();
    if(epoll_fd >= 0){
        close(epoll_fd);
    }
    mthread_mutex_destroy(&mut_epoll);
    mthread_mutex_destroy(&dispatch_lock);
    return 0;
}
int addEvent(int events, event_data_ptr_t *event_data){
    if(event_data == NULL){
        LOG_ERROR("[EVENT_ADD] event_data is null listen_cnt=%d", event_listen_cnt);
        return -1;
    }
    mthread_mutex_lock(&mut_epoll);
    struct epoll_event epv = {0, {0}};
    epv.data.ptr = event_data;
    event_data->events = events;
    event_data->active = 1;
    event_data->pending_free = 0;
    event_data->next_pending_free = NULL;
    epv.events = events;
    if(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, event_data->fd, &epv) < 0){
        LOG_ERROR("[EVENT_ADD] failed fd=%d fd_type=%d events=0x%x listen_cnt=%d event_data=%p user_data=%p",
                  event_data->fd, event_data->fd_type, events, event_listen_cnt, event_data, event_data->user_data);
        mthread_mutex_unlock(&mut_epoll);
        return -1;
    }
    else{
        event_listen_cnt++;
#ifdef EVENT_DEBUG
        LOG_INFO("[EVENT_ADD] ok fd=%d fd_type=%d events=0x%x listen_cnt=%d event_data=%p user_data=%p",
                 event_data->fd, event_data->fd_type, events, event_listen_cnt, event_data, event_data->user_data);
#endif
    }
    mthread_mutex_unlock(&mut_epoll);
    return 0;
}
void retireEventData(event_data_ptr_t *event_data){
    if(event_data == NULL){
        LOG_WARN("[EVENT_RETIRE] skip null event_data");
        return;
    }
    mthread_mutex_lock(&mut_epoll);
    if(event_data->pending_free == 0){
        /* 只做退役标记，不立即 free，防止 events[] 快照里后续项仍持有这个指针。 */
        event_data->active = 0;
        event_data->pending_free = 1;
        event_data->next_pending_free = pending_free_list;
        pending_free_list = event_data;
        LOG_WARN("[EVENT_RETIRE] pending free fd=%d fd_type=%d events=0x%x event_data=%p user_data=%p",
                 event_data->fd, event_data->fd_type, event_data->events, event_data, event_data->user_data);
    }
    mthread_mutex_unlock(&mut_epoll);
}
static void freeRetiredEventData(void){
    event_data_ptr_t *event_data = NULL;

    mthread_mutex_lock(&mut_epoll);
    event_data = pending_free_list;
    pending_free_list = NULL;
    mthread_mutex_unlock(&mut_epoll);

    /* 脱离锁后释放，避免释放期间阻塞 addEvent/delEvent。 */
    while(event_data != NULL){
        event_data_ptr_t *next = event_data->next_pending_free;
        LOG_WARN("[EVENT_RETIRE] free fd=%d fd_type=%d events=0x%x event_data=%p user_data=%p",
                 event_data->fd, event_data->fd_type, event_data->events, event_data, event_data->user_data);
        free(event_data);
        event_data = next;
    }
}
int delEvent(event_data_ptr_t *event_data){
    if(event_data == NULL){
        LOG_ERROR("[EVENT_DEL] event_data is null listen_cnt=%d", event_listen_cnt);
        return -1;
    }
    mthread_mutex_lock(&mut_epoll);
    struct epoll_event epv = {0, {0}};
    epv.data.ptr = NULL;
    if(epoll_ctl(epoll_fd, EPOLL_CTL_DEL, event_data->fd, &epv) < 0){
        LOG_ERROR("[EVENT_DEL] failed fd=%d fd_type=%d events=0x%x listen_cnt=%d event_data=%p user_data=%p",
                  event_data->fd, event_data->fd_type, event_data->events, event_listen_cnt, event_data, event_data->user_data);
        mthread_mutex_unlock(&mut_epoll);
        return -1;
    }
    else{
        event_listen_cnt--;
#ifdef EVENT_DEBUG
        LOG_WARN("[EVENT_DEL] ok fd=%d fd_type=%d events=0x%x listen_cnt=%d event_data=%p user_data=%p",
                 event_data->fd, event_data->fd_type, event_data->events, event_listen_cnt, event_data, event_data->user_data);
#endif
    }
    mthread_mutex_unlock(&mut_epoll);
    return 0;
}
/**
 * @brief 执行有界等待和非阻塞客户端事件派发。
 * @note 失败队列主动清理不依赖套接字再次可写；每个事件批次结束后统一释放退役对象。
 */
void *startEventLoop(void *arg){
    while (atomic_load(&run_flag)){
        lockEventDispatch();
        event_data_ptr_t *failed;
        while ((failed = socketOutboxNextFailed()) != NULL)
            if (event_callbacks.event_close) event_callbacks.event_close(failed);
        struct epoll_event events[EPOLL_MAX];
        mthread_mutex_lock(&mut_epoll);
        int timeout = 10; // ms
        int nfd = epoll_wait(epoll_fd, events, EPOLL_MAX, timeout);
        mthread_mutex_unlock(&mut_epoll);
        if(nfd < 0){
            LOG_ERROR("[EPOLL_WAIT] failed epoll_fd=%d", epoll_fd);
            unlockEventDispatch();
            break;
        }
        if(nfd > 0){
            LOG_INFO("[EPOLL_BATCH] nfd=%d listen_cnt=%d", nfd, event_listen_cnt);
        }
        for(int i = 0; i < nfd; i++){
            event_data_ptr_t *event_data = (event_data_ptr_t *)events[i].data.ptr;
            int close_flag = 0;
            LOG_INFO("[EPOLL_EVENT_PTR] idx=%d/%d raw_events=0x%x event_data=%p",
                     i + 1, nfd, events[i].events, event_data);
            if(event_data == NULL){
                LOG_WARN("[EPOLL_EVENT] skip null event_data idx=%d/%d raw_events=0x%x",
                         i + 1, nfd, events[i].events);
                continue;
            }
            if(event_data->active == 0 || event_data->pending_free != 0){
                /* 同一批 epoll_wait 里，前面的事件可能已经关闭 client 并退役了这些 event_data。 */
                LOG_WARN("[EPOLL_EVENT] skip retired event_data idx=%d/%d raw_events=0x%x event_data=%p fd=%d fd_type=%d active=%d pending_free=%d user_data=%p",
                         i + 1, nfd, events[i].events, event_data, event_data->fd,
                         event_data->fd_type, event_data->active, event_data->pending_free, event_data->user_data);
                continue;
            }
            LOG_INFO("[EPOLL_EVENT] begin idx=%d/%d fd=%d fd_type=%d registered_events=0x%x raw_events=0x%x user_data=%p",
                     i + 1, nfd, event_data->fd, event_data->fd_type, event_data->events,
                     events[i].events, event_data->user_data);
            if((events[i].events & EPOLLIN)){
                if(event_callbacks.event_in){
                    LOG_INFO("[EPOLL_CALLBACK] event_in fd=%d fd_type=%d event_data=%p user_data=%p",
                             event_data->fd, event_data->fd_type, event_data, event_data->user_data);
                    if(event_callbacks.event_in(event_data) < 0){
                        close_flag = 1;
                        LOG_WARN("[EPOLL_CALLBACK] event_in request close fd=%d fd_type=%d event_data=%p",
                                 event_data->fd, event_data->fd_type, event_data);
                    }
                }
            }
            if((events[i].events & EPOLLERR) || (events[i].events & EPOLLRDHUP) || (events[i].events & EPOLLHUP)){
                close_flag = 1;
                LOG_WARN("[EPOLL_EVENT] close event fd=%d fd_type=%d raw_events=0x%x event_data=%p user_data=%p",
                         event_data->fd, event_data->fd_type, events[i].events, event_data, event_data->user_data);
            }
            else if (!close_flag && (events[i].events & EPOLLOUT)){
                if(event_callbacks.event_out){
                    LOG_INFO("[EPOLL_CALLBACK] event_out fd=%d fd_type=%d event_data=%p user_data=%p",
                             event_data->fd, event_data->fd_type, event_data, event_data->user_data);
                    if(event_callbacks.event_out(event_data) < 0){
                        close_flag = 1;
                        LOG_WARN("[EPOLL_CALLBACK] event_out request close fd=%d fd_type=%d event_data=%p",
                                 event_data->fd, event_data->fd_type, event_data);
                    }
                }
            }
            if(close_flag == 1){
                if(event_callbacks.event_close){
                    LOG_WARN("[EPOLL_CALLBACK] event_close begin fd=%d fd_type=%d event_data=%p user_data=%p",
                             event_data->fd, event_data->fd_type, event_data, event_data->user_data);
                    event_callbacks.event_close(event_data);
                    LOG_WARN("[EPOLL_CALLBACK] event_close end event_data=%p, pointer may have been freed",
                             event_data);
                }
            }
            LOG_INFO("[EPOLL_EVENT] end idx=%d/%d event_data=%p close_flag=%d", i + 1, nfd, event_data, close_flag);
        }
        freeRetiredEventData();
        unlockEventDispatch();
        m_sleep(10); // 10ms
    }
    return NULL;
}
/**
 * @brief 请求 epoll 事件线程退出。
 * @note 通过原子标志通知退出，上层仍须等待线程真正结束。
 */
void stopEventLoop(){
    atomic_store(&run_flag, 0);
    return;
}
#endif
