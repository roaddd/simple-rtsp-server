/**
 * @file test_logger.c
 * @brief 为主机回归测试提供 logger 接口，并将日志写入 CTest 可捕获的标准错误。
 */
#include "logger.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

/* 多个 RTSP 工作线程可同时记录日志，级别读写使用原子变量。 */
static atomic_int minimum_log_level = ATOMIC_VAR_INIT(LOG_LEVEL_INFO);

/** @brief 设置要输出的最低日志级别。 */
void log_set_level(LogLevel level) {
    atomic_store(&minimum_log_level, level);
}

/** @brief 返回当前最低日志级别。 */
LogLevel log_get_level(void) {
    return (LogLevel)atomic_load(&minimum_log_level);
}

/** @brief 从源码路径中取出文件名，兼容 Linux 和 Windows 分隔符。 */
static const char *log_file_name(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return "unknown";
    }

    const char *separator = strrchr(path, '/');
    const char *backslash = strrchr(path, '\\');
    if (backslash != NULL && (separator == NULL || backslash > separator)) {
        separator = backslash;
    }
    return separator != NULL ? separator + 1 : path;
}

/** @brief 将达到级别要求的日志格式化为一行，供测试失败时诊断。 */
void log_write(LogLevel level, const char *file, const char *func, int line, const char *fmt, ...) {
    if (level < log_get_level()) {
        return;
    }

    char message[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    /* 一次写出整行，避免不同线程的日志头和正文交错。 */
    fprintf(stderr, "[%s:%s:%d] %s\n", log_file_name(file), func, line, message);
}
