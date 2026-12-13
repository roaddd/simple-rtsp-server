/**
 * @file mthread.h
 * @brief 跨平台线程、互斥锁和条件变量封装。
 *
 * 创建成功的线程由调用方选择 join 或 detach 收尾。条件变量必须配合受同一互斥锁
 * 保护的条件使用，唤醒后在锁内重新检查。
 */
#ifndef _MTHREAD_H_
#define _MTHREAD_H_
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#if defined(__linux__) || defined(__linux)
#include <unistd.h>
#include <pthread.h>
typedef pthread_t mthread_t;
typedef pthread_mutex_t mthread_mutex_t;
typedef pthread_cond_t mthread_cond_t;
#elif defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#define TASK_SCHEDULER_PRIORITY_LOW       0
#define TASK_SCHEDULER_PRIORITY_NORMAL    1
#define TASK_SCHEDULER_PRIORITYO_HIGH     2
#define TASK_SCHEDULER_PRIORITY_HIGHEST   3
#define TASK_SCHEDULER_PRIORITY_REALTIME  4
typedef HANDLE mthread_t;
typedef CRITICAL_SECTION mthread_mutex_t;
typedef CONDITION_VARIABLE mthread_cond_t;
#endif

/** @brief 线程入口，参数通常为调用方提供的工作上下文。 */
typedef void* (*mthread_func)(void *);

/** @brief 初始化互斥锁，成功返回 0。attr 用于传递 POSIX 属性，可为空。 */
int mthread_mutex_init(mthread_mutex_t *mthread_mutex, void *attr);
/** @brief 等待并取得互斥锁。 */
int mthread_mutex_lock(mthread_mutex_t *mthread_mutex);
/** @brief 释放当前线程持有的互斥锁。 */
int mthread_mutex_unlock(mthread_mutex_t *mthread_mutex);
/** @brief 销毁互斥锁，调用方应先结束所有可能访问该锁的线程。 */
int mthread_mutex_destroy(mthread_mutex_t *mthread_mutex);
/** @brief 初始化条件变量，成功返回 0。 */
int mthread_cond_init(mthread_cond_t *cond);
/** @brief 释放 mutex 并等待 cond，被唤醒后重新取得 mutex 再返回。 */
void mthread_cond_wait(mthread_cond_t *cond, mthread_mutex_t *mutex);
/** @brief 通知一个等待线程检查条件变化。 */
void mthread_cond_signal(mthread_cond_t *cond);
/** @brief 销毁条件变量，调用前确保没有等待线程。 */
void mthread_cond_destroy(mthread_cond_t *cond);
/**
 * @brief 创建执行 thd_func(arg) 的线程。
 * @param mthread 输出线程句柄，不能为空。
 * @param attr POSIX 线程属性，可为空，Windows 忽略。
 * @param thd_func 线程入口，不能为空。
 * @param arg 传给线程入口的上下文，是否允许为空由入口约定。
 * @return 成功返回 0，失败返回非零。
 */
int mthread_create(mthread_t *mthread, void *attr, mthread_func thd_func, void *arg);
/** @brief 放弃后续 join，并把线程退出后的资源回收交给平台。 */
int mthread_detach(mthread_t mthread);
/** @brief 等待线程结束并回收线程资源，retval 可为空。 */
int mthread_join(mthread_t mthread, void **retval);
/** @brief 结束调用此接口的线程。 */
void mthread_exit(void *retval);
/** @brief 让当前线程休眠指定的毫秒数。 */
void m_sleep(int millisecond);

#endif
