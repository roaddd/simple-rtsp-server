/**
 * @file io_select.c
 * @brief Windows select 事件循环。
 *
 * 维护客户端可读可写事件；每轮独立判定关闭状态，并在事件批次结束后释放退役对象。
 */
#include "io_event.h"
#include <stdatomic.h>
#include "socket_outbox.h"
#if defined(_WIN32) || defined(_WIN64)
#define EVENT_DEBUG
#define SELECT_MAX   1024
static atomic_int run_flag;
static mthread_mutex_t mut_select;
static mthread_mutex_t dispatch_lock;
static event_data_ptr_t *pending_free_list;
/**
 * @brief 保护当前事件派发批次。
 * @note 外部删除流必须先取得该锁，避免释放仍被事件循环引用的客户端。
 */
void lockEventDispatch(void) { mthread_mutex_lock(&dispatch_lock); }
/**
 * @brief 结束当前事件派发保护区间。
 * @note 由取得派发锁的同一控制流程调用。
 */
void unlockEventDispatch(void) { mthread_mutex_unlock(&dispatch_lock); }
/**
 * @brief 释放本批次已退役的事件对象。
 * @note 必须在回调处理完毕后或事件线程停止后执行。
 */
static void freeRetiredEventData(void) {
    while (pending_free_list) {
        event_data_ptr_t *next = pending_free_list->next_pending_free;
        free(pending_free_list); pending_free_list = next;
    }
}
static event_data_ptr_t *event_listen[SELECT_MAX];
static int event_listen_cnt;
event_callbacks_t event_callbacks = {NULL, NULL, NULL};

void setEventCallback(event_callback_t event_in, event_callback_t event_out, event_callback_t event_close){
    event_callbacks.event_in = event_in;
    event_callbacks.event_out = event_out;
    event_callbacks.event_close = event_close;
    return;
}

/**
 * @brief 初始化可重复启动的 select 事件环境。
 * @note 每次创建都重置退出标志和监听集合，不复用上次停止后的运行状态。
 */
int createEvent(){
    atomic_store(&run_flag, 1);
    for(int i = 0; i < SELECT_MAX; i++){
        event_listen[i] = NULL;
    }
    event_listen_cnt = 0;
    mthread_mutex_init(&mut_select, NULL);
    mthread_mutex_init(&dispatch_lock, NULL);
    pending_free_list = NULL;
    return 0;
}

/**
 * @brief 释放已停止的 select 事件环境。
 * @note 调用者先等待事件线程退出，再释放退役对象和互斥锁。
 */
int closeEvent(){
    freeRetiredEventData();
    mthread_mutex_destroy(&mut_select);
    mthread_mutex_destroy(&dispatch_lock);
    return 0;
}

int addEvent(int events, event_data_ptr_t *event_data){
    if(event_data == NULL){
        printf("addEvent failed [event_listen_cnt=%d]\n", event_listen_cnt);
    }
    event_data->events = events;
    event_data->active = 1;
    event_data->pending_free = 0;
    event_data->next_pending_free = NULL;
    mthread_mutex_lock(&mut_select);
    for(int i = 0; i < SELECT_MAX; i++){
        if(event_listen[i] == NULL){
            event_listen[i] = event_data;
            event_listen_cnt++;
            mthread_mutex_unlock(&mut_select);
#ifdef EVENT_DEBUG
            printf("addEvent OK [fd=%d] [event_listen_cnt=%d] [addr:%p]\n", event_data->fd, event_listen_cnt, event_data);
#endif
            return 0;
        }
    }
    mthread_mutex_unlock(&mut_select);
    printf("addEvent failed [fd=%d] [event_listen_cnt=%d] [addr:%p]\n", event_data->fd, event_listen_cnt, event_data);
    return -1;
}

int delEvent(event_data_ptr_t *event_data){
    if(event_data == NULL){
        printf("eventDel failed [event_listen_cnt=%d]\n", event_listen_cnt);
    }
    mthread_mutex_lock(&mut_select);

    for(int i = 0; i < SELECT_MAX; i++){
        if(event_listen[i] == NULL){
            continue;
        }
        if(event_listen[i] == event_data || event_listen[i]->fd == event_data->fd){
            event_listen[i] = NULL;
            event_listen_cnt--;
            mthread_mutex_unlock(&mut_select);
#ifdef EVENT_DEBUG
            printf("delEvent OK [fd=%d] [event_listen_cnt=%d] [addr:%p]\n", event_data->fd, event_listen_cnt, event_data);
#endif
            return 0;
        }
    }
    mthread_mutex_unlock(&mut_select);
    printf("delEvent failed [fd=%d] [event_listen_cnt=%d] [addr:%p]\n", event_data->fd, event_listen_cnt, event_data);
    return -1;
}

/**
 * @brief 将事件对象标记为待释放。
 * @note 不立即释放，避免事件回调返回后当前循环仍访问该对象。
 */
void retireEventData(event_data_ptr_t *event_data){
    if(event_data == NULL){
        return;
    }
    event_data->active = 0;
    event_data->pending_free = 1;
    event_data->next_pending_free = pending_free_list;
    pending_free_list = event_data;
}

/**
 * @brief 循环处理连接读写和待关闭队列。
 * @note 每轮先清理积压失败连接，再等待就绪事件；关闭标记按客户端单独重置，防止一个连接影响另一个。
 */
void *startEventLoop(void *arg){
    fd_set read_fds;
    fd_set write_fds;
    fd_set except_fds;
    int max_fd;
    int read_cnt = 0;
    int write_cnt = 0;
    int except_cnt = 0;
    while(atomic_load(&run_flag)){
        lockEventDispatch();
        event_data_ptr_t *failed;
        while ((failed = socketOutboxNextFailed()) != NULL)
            if (event_callbacks.event_close) event_callbacks.event_close(failed);
        FD_ZERO(&read_fds);
        FD_ZERO(&write_fds);
        FD_ZERO(&except_fds);
        read_cnt = 0;
        write_cnt = 0;
        except_cnt = 0;
        max_fd = 0;

        /* 从事件列表中获取待处理的文件描述符 */
        mthread_mutex_lock(&mut_select);
        for(int i = 0; i < SELECT_MAX; i++){
            event_data_ptr_t *event_data = event_listen[i];
            if(event_data != NULL){
                if(event_data->events & EVENT_IN){
                    FD_SET(event_data->fd, &read_fds);
                    read_cnt++;
                }
                if(event_data->events & EVENT_OUT){
                    FD_SET(event_data->fd, &write_fds);
                    write_cnt++;
                }
                if((event_data->events & EVENT_ERR) || (event_data->events & EVENT_HUP) || (event_data->events & EVENT_RDHUP)){
                    FD_SET(event_data->fd, &except_fds);
                    except_cnt++;
                }
                if(event_data->fd > max_fd){
                    max_fd = event_data->fd;
                }
            }
        }
        mthread_mutex_unlock(&mut_select);
        if(read_cnt == 0 && write_cnt == 0 && except_cnt == 0){
            freeRetiredEventData();
            unlockEventDispatch();
            m_sleep(10);
            continue;
        }
        
        struct timeval timeout;
        timeout.tv_sec = 0;
        timeout.tv_usec = 20000; // 20ms
        int nfd = select(max_fd + 1, &read_fds, &write_fds, &except_fds, &timeout);
        if(nfd < 0){
            printf("select error, exit\n");
            unlockEventDispatch();
            break;
        }
        if(nfd != 0){
            for(int i = 0; i < SELECT_MAX; i++){
                int close_flag = 0;
                event_data_ptr_t *event_data = event_listen[i];
                if(event_data == NULL){
                    continue;
                }
                if(FD_ISSET(event_data->fd, &read_fds)){
                    if(event_callbacks.event_in){
                        if(event_callbacks.event_in(event_data) < 0){
                            close_flag = 1;
                        }
                    }
                }
                if(!close_flag && FD_ISSET(event_data->fd, &write_fds)){
                    if(event_callbacks.event_out){
                        if(event_callbacks.event_out(event_data) < 0){
                            close_flag = 1;
                        }
                    }
                }
                if(FD_ISSET(event_data->fd, &except_fds)){
                    close_flag = 1;
                }
                if(close_flag == 1){
                    if(event_callbacks.event_close){
                        event_callbacks.event_close(event_data);
                    }
                }
            }
        }
        freeRetiredEventData();
        unlockEventDispatch();
        m_sleep(10); // Sleep 10ms
    }
    return NULL;
}

/**
 * @brief 请求 select 事件线程退出。
 * @note 只设置原子退出标志，等待线程完成由上层负责。
 */
void stopEventLoop(){
    atomic_store(&run_flag, 0);
    return;
}
#endif
