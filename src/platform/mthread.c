/**
 * @file mthread.c
 * @brief 使用 POSIX 线程或 Windows 原语实现线程、互斥锁和条件变量。
 */
#if defined(_WIN32) && !defined(_WIN32_WINNT)
/* Windows 条件变量 API 从 Vista 起声明。 */
#define _WIN32_WINNT 0x0600
#endif
#include "mthread.h"
#include "platform/rtsp_result.h"
#include "logger.h"
#if defined(__linux__) || defined(__linux)
#include <errno.h>

int mthread_mutex_init(mthread_mutex_t *mthread_mutex, void *attr){
    int ret = pthread_mutex_init(mthread_mutex, (const pthread_mutexattr_t *)attr);
    return ret;
}
int mthread_mutex_lock(mthread_mutex_t *mthread_mutex){
    int ret = pthread_mutex_lock(mthread_mutex);
    if (ret != RTSP_RESULT_OK) LOG_ERROR("Failed to lock thread mutex error=%d", ret);
    return ret;
}
int mthread_mutex_unlock(mthread_mutex_t *mthread_mutex){
    int ret = pthread_mutex_unlock(mthread_mutex);
    if (ret != RTSP_RESULT_OK) LOG_ERROR("Failed to unlock thread mutex error=%d", ret);
    return ret;
}
int mthread_mutex_destroy(mthread_mutex_t *mthread_mutex){
    int ret = pthread_mutex_destroy(mthread_mutex);
    if (ret != RTSP_RESULT_OK) LOG_ERROR("Failed to destroy thread mutex error=%d", ret);
    return ret;
}
int mthread_create(mthread_t *mthread, void *attr, mthread_func thd_func, void *arg){
    if (mthread == NULL || thd_func == NULL) {
        LOG_ERROR("Failed to create POSIX thread: thread output or entry point is null");
        return EINVAL;
    }
    int ret = pthread_create(mthread, (const pthread_attr_t *)attr, thd_func, arg);
    if (ret != RTSP_RESULT_OK) {
        LOG_ERROR("Failed to create POSIX thread error=%d", ret);
    }
    return ret;
}
int mthread_detach(mthread_t mthread){
    int ret = pthread_detach(mthread);
    if (ret != RTSP_RESULT_OK) LOG_ERROR("Failed to detach thread error=%d", ret);
    return ret;
}
int mthread_join(mthread_t mthread, void **retval){
    int ret = pthread_join(mthread, retval);
    if (ret != RTSP_RESULT_OK) LOG_ERROR("Failed to join thread error=%d", ret);
    return ret;
}
void mthread_exit(void *retval){
    pthread_exit(retval);
    return;
}
void m_sleep(int millisecond){
    usleep(1000 * millisecond);
}
#elif defined(_WIN32) || defined(_WIN64)

int mthread_mutex_init(mthread_mutex_t *mthread_mutex, void *attr){
    InitializeCriticalSection(mthread_mutex);
    return RTSP_RESULT_OK;
}

int mthread_mutex_lock(mthread_mutex_t *mthread_mutex){
    EnterCriticalSection(mthread_mutex);
    return RTSP_RESULT_OK;
}

int mthread_mutex_unlock(mthread_mutex_t *mthread_mutex){
    LeaveCriticalSection(mthread_mutex);
    return RTSP_RESULT_OK;
}

int mthread_mutex_destroy(mthread_mutex_t *mthread_mutex){
    DeleteCriticalSection(mthread_mutex);
    return RTSP_RESULT_OK;
}

int mthread_create(mthread_t *mthread, void *attr, mthread_func thd_func, void *arg){
    if (mthread == NULL || thd_func == NULL) {
        LOG_ERROR("Failed to create Windows thread: thread output or entry point is null");
        return RTSP_RESULT_ERROR;
    }
    *mthread = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)thd_func, arg, 0, NULL);
    if (*mthread == NULL) {
        LOG_ERROR("Failed to create Windows thread error=%lu", (unsigned long)GetLastError());
        return RTSP_RESULT_ERROR;
    }
    /* 线程创建成功后尝试调整 Windows 的线程优先级。 */
    const int priority = TASK_SCHEDULER_PRIORITY_REALTIME;
    switch(priority){
        case TASK_SCHEDULER_PRIORITY_LOW:
            SetThreadPriority(*mthread, THREAD_PRIORITY_BELOW_NORMAL);
            break;
        case TASK_SCHEDULER_PRIORITY_NORMAL:
            SetThreadPriority(*mthread, THREAD_PRIORITY_NORMAL);
            break;
        case TASK_SCHEDULER_PRIORITYO_HIGH:
            SetThreadPriority(*mthread, THREAD_PRIORITY_ABOVE_NORMAL);
            break;
        case TASK_SCHEDULER_PRIORITY_HIGHEST:
            SetThreadPriority(*mthread, THREAD_PRIORITY_HIGHEST);
            break;
        case TASK_SCHEDULER_PRIORITY_REALTIME:
            SetThreadPriority(*mthread, THREAD_PRIORITY_TIME_CRITICAL);
            break;
    }
    return RTSP_RESULT_OK;
}

int mthread_detach(mthread_t mthread){
    if (mthread && !CloseHandle(mthread)) {
        LOG_ERROR("Failed to detach Windows thread error=%lu", (unsigned long)GetLastError());
    }
    return RTSP_RESULT_OK;
}

int mthread_join(mthread_t mthread, void **retval){
    DWORD dwResult = WaitForSingleObject(mthread, INFINITE);
    if (dwResult == WAIT_OBJECT_0) {
        if (retval != NULL) {
            // 这里仅报告等待是否成功，Windows 分支将可选的指针返回值置空。
            // You would need to set up a way to handle return values if needed.
            *retval = NULL;
        }
        if (!CloseHandle(mthread)) {
            LOG_ERROR("Failed to close Windows thread handle error=%lu", (unsigned long)GetLastError());
        }
        return RTSP_RESULT_OK;
    }
    LOG_ERROR("Failed to wait for Windows thread exit wait_result=%lu error=%lu",
              (unsigned long)dwResult, dwResult == WAIT_FAILED ? (unsigned long)GetLastError() : 0UL);
    return RTSP_RESULT_ERROR;
}

void mthread_exit(void *retval) {
    ExitThread((DWORD)(uintptr_t)retval);
}
void m_sleep(int millisecond){
    Sleep(millisecond);
}
#endif

/** @brief 初始化条件变量，返回 0 表示成功。 */
int mthread_cond_init(mthread_cond_t *cond) {
#ifdef _WIN32
    InitializeConditionVariable(cond);
    return RTSP_RESULT_OK;
#else
    return pthread_cond_init(cond, NULL);
#endif
}

/** @brief 释放已持有的互斥锁并等待，返回前重新获取该锁。 */
void mthread_cond_wait(mthread_cond_t *cond, mthread_mutex_t *mutex) {
#ifdef _WIN32
    if (!SleepConditionVariableCS(cond, mutex, INFINITE)) {
        LOG_ERROR("Failed to wait on Windows condition variable error=%lu", (unsigned long)GetLastError());
    }
#else
    int result = pthread_cond_wait(cond, mutex);
    if (result != RTSP_RESULT_OK) LOG_ERROR("Failed to wait on thread condition variable error=%d", result);
#endif
}

/** @brief 唤醒一个等待者，等待者需要重新检查条件。 */
void mthread_cond_signal(mthread_cond_t *cond) {
#ifdef _WIN32
    WakeConditionVariable(cond);
#else
    int result = pthread_cond_signal(cond);
    if (result != RTSP_RESULT_OK) LOG_ERROR("Failed to signal thread condition variable error=%d", result);
#endif
}

/** @brief 销毁条件变量，调用方须确保没有等待者。 */
void mthread_cond_destroy(mthread_cond_t *cond) {
#ifdef _WIN32
    (void)cond;
#else
    int result = pthread_cond_destroy(cond);
    if (result != RTSP_RESULT_OK) LOG_ERROR("Failed to destroy thread condition variable error=%d", result);
#endif
}



