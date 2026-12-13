/**
 * @file common.c
 * @brief RTSP Digest 验证、会话标识和 RTP/RTCP 使用的公共时钟。
 */
#include <stdio.h>
#include "platform/rtsp_result.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdatomic.h>
#if defined(__linux__) || defined(__linux)
#include <sys/time.h>
#elif defined(_WIN32) || defined(_WIN64)
#include <Windows.h>
#endif


#include "common.h"
#include "md5.h"
#include "logger.h"

/** @brief 复制 Digest 的一个带引号字段；格式不完整时返回 NULL。 */
static char *extractValue(const char *source, const char *key){
    const char *start = strstr(source, key);
    if (start == NULL || strncmp(start + strlen(key), "=\"", 2) != 0) {
        return NULL;
    }
    start += strlen(key) + 2;

    const char *end = strchr(start, '"');
    if (!end) {
        return NULL;
    }

    size_t len = end - start;
    char *value = (char *)malloc(len + 1);
    if (!value) {
        LOG_ERROR("Failed to allocate RTSP Digest field buffer bytes=%zu", len + 1);
        return NULL;
    }

    memcpy(value, start, len);
    value[len] = '\0';
    return value;
}

/** @brief 从 Digest Authorization 头部提取验证所需字段，结果由调用方释放。 */
AuthorizationInfo* findAuthorizationByValue(const char *auth_value){
    if (auth_value == NULL || strncmp(auth_value, "Digest ", sizeof("Digest ") - 1) != 0) {
        return NULL;
    }
    AuthorizationInfo *auth_info = (AuthorizationInfo *)malloc(sizeof(AuthorizationInfo));
    if (!auth_info) {
        LOG_ERROR("Failed to allocate parsed RTSP Digest request");
        return NULL;
    }
    auth_info->username = extractValue(auth_value, "username");
    auth_info->realm = extractValue(auth_value, "realm");
    auth_info->nonce = extractValue(auth_value, "nonce");
    auth_info->uri = extractValue(auth_value, "uri");
    auth_info->response = extractValue(auth_value, "response");
    return auth_info;
}
/** @brief 释放解析结果及其字段，允许传入 NULL。 */
void freeAuthorizationInfo(AuthorizationInfo *auth_info){
    if (auth_info) {
        free(auth_info->username);
        free(auth_info->realm);
        free(auth_info->nonce);
        free(auth_info->uri);
        free(auth_info->response);
        free(auth_info);
    }
    return;
}
/** @brief 用当前伪随机序列填充指定数量的字符，结尾由调用方管理。 */
static void generateRandomString(char *buf, int length){
    static const char charset[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (size_t i = 0; i < length; i++) {
        buf[i] = charset[rand() % (sizeof(charset) - 1)];
    }
    return;
}
/** @brief 生成 Digest challenge 使用的 32 字节十六进制 nonce 和结尾 NUL。 */
void generateNonce(char *nonce, int length){
    if (nonce == NULL) {
        LOG_ERROR("Failed to generate RTSP Digest nonce: output buffer is null");
        return;
    }
    if (length < 33) {
        if (length > 0) nonce[0] = '\0';
        LOG_ERROR("Failed to generate RTSP Digest nonce: output buffer is too small bytes=%d", length);
        return;
    }
    memset(nonce, 0, length);
    srand((unsigned int)time(NULL));

    char random_string[128] = {0};
    generateRandomString(random_string, sizeof(random_string) - 1);

    char timestamp[32];
    snprintf(timestamp, sizeof(timestamp), "%ld", (long)time(NULL));

    char combined[256] = {0};
    snprintf(combined, sizeof(combined), "%s%s", random_string, timestamp);

    MD5_CTX md5;
    unsigned char decrypt[16];
    MD5Init(&md5);
    MD5Update(&md5, combined, strlen(combined));
    MD5Final(&md5, decrypt);
    for(int i = 0; i < 16; i++) {
        snprintf(&(nonce[i * 2]), 3, "%02x", decrypt[i]);
    }
    return;
}
/** @brief 将时钟和进程内原子计数组合为 RTSP 会话标识。 */
void generateSessionId(char *session_id, size_t size) {
    if (session_id == NULL) {
        LOG_ERROR("Failed to generate RTSP session ID: output buffer is null");
        return;
    }
    static atomic_uint sequence;
    unsigned int id = atomic_fetch_add_explicit(&sequence, 1, memory_order_relaxed) + 1;
    snprintf(session_id, size, "%016llx%08x", (unsigned long long)getTimeMs(), id);
}

/** @brief 按 Digest 规范用冒号连接字段，逐段更新摘要以免拼接长请求。 */
static void digestFields(const char *const fields[], size_t count, char hex[33]) {
    MD5_CTX state;
    unsigned char digest[16];
    static unsigned char separator = ':';
    MD5Init(&state);
    for (size_t i = 0; i < count; ++i) {
        if (i != 0) MD5Update(&state, &separator, 1);
        MD5Update(&state, (unsigned char *)fields[i], (unsigned int)strlen(fields[i]));
    }
    MD5Final(&state, digest);
    for (size_t i = 0; i < sizeof(digest); ++i) {
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
}

/**
 * @brief 验证 Digest 客户端响应和服务端计算的摘要。
 * @param challenge 保存服务端账号、摘要域、密码和本次随机质询。
 * @param method 当前 RTSP 请求的方法。
 * @param authorization 已解析的 Authorization，允许为空。
 * @return 用户、域、nonce 和摘要一致时返回 0，校验失败返回负值。
 */
int authorizationVerify(const RtspDigestChallenge *challenge, const char *method,
                        const AuthorizationInfo *authorization) {
    if (challenge == NULL || method == NULL || challenge->username == NULL ||
        challenge->realm == NULL || challenge->nonce == NULL || challenge->password == NULL) {
        LOG_ERROR("Failed to verify RTSP Digest authorization: challenge or request method is incomplete");
        return RTSP_RESULT_ERROR;
    }
    if (authorization == NULL || authorization->username == NULL || authorization->realm == NULL ||
        authorization->nonce == NULL || authorization->uri == NULL || authorization->response == NULL ||
        strcmp(authorization->username, challenge->username) != 0 ||
        strcmp(authorization->realm, challenge->realm) != 0 ||
        strcmp(authorization->nonce, challenge->nonce) != 0) {
        LOG_DEBUG("Failed to verify RTSP Digest authorization: required fields missing or challenge mismatch");
        return RTSP_RESULT_ERROR;
    }

    /* 当前使用 MD5 基本响应格式。HA1 来自身份字段，HA2 来自请求方法与 URI。
     * 预期摘要以十六进制 HA1、nonce、十六进制 HA2 作为三段输入，用冒号连接。 */
    const char *identity[] = {challenge->username, challenge->realm, challenge->password};
    const char *request[] = {method, authorization->uri};
    char ha1[33], ha2[33], expected[33];
    digestFields(identity, 3, ha1);
    digestFields(request, 2, ha2);
    const char *response[] = {ha1, challenge->nonce, ha2};
    digestFields(response, 3, expected);
    if (strcmp(expected, authorization->response) != 0) {
        LOG_DEBUG("Failed to verify RTSP Digest authorization: response digest mismatch");
        return RTSP_RESULT_ERROR;
    }
    return RTSP_RESULT_OK;
}

/** @brief 返回自 Unix 纪元起的时间，单位毫秒。 */
uint64_t getTimeMs(void){
#if defined(__linux__) || defined(__linux)
    struct timeval tv = {0};
    gettimeofday(&tv, NULL);
    return ((uint64_t)tv.tv_sec * 1000ULL) + (uint64_t)((tv.tv_usec + 500) / 1000);
#elif defined(_WIN32) || defined(_WIN64)
    FILETIME ft;
    ULARGE_INTEGER uli;
    GetSystemTimeAsFileTime(&ft);
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return (uli.QuadPart / 10000ULL) - 11644473600000ULL;
#endif
    return RTSP_TIME_UNAVAILABLE;
}
/** @brief 返回 RTCP Sender Report 使用的 NTP 64 位时间戳。 */
uint64_t getNtpTimestamp64(void){
#if defined(__linux__) || defined(__linux)
    struct timeval tv = {0};
    const uint64_t ntp_epoch_offset = 2208988800ULL;
    gettimeofday(&tv, NULL);
    return (((uint64_t)tv.tv_sec + ntp_epoch_offset) << 32) | ((((uint64_t)tv.tv_usec) << 32) / 1000000ULL);
#elif defined(_WIN32) || defined(_WIN64)
    FILETIME ft;
    ULARGE_INTEGER uli;
    const uint64_t ntp_epoch_offset = 9435484800ULL;
    uint64_t total_100ns;
    uint64_t seconds;
    uint64_t fraction;
    GetSystemTimeAsFileTime(&ft);
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    total_100ns = uli.QuadPart;
    /* FILETIME 自 1601 年起计，扣除 1601 到 1900 年间的秒数得到 NTP 秒数。 */
    seconds = (total_100ns / 10000000ULL) - ntp_epoch_offset;
    fraction = ((total_100ns % 10000000ULL) << 32) / 10000000ULL;
    return (seconds << 32) | (fraction & 0xffffffffULL);
#endif
    return RTSP_TIME_UNAVAILABLE;
}
