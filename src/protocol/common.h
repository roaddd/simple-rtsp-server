/**
 * @file common.h
 * @brief RTSP/RTP 公共类型及协议辅助接口。
 *
 * 核心类型不包含文件路径、解复用器或文件回放配置。
 */
#ifndef _COMMON_H_
#define _COMMON_H_

#include "rtsp_server_api.h"
#include <stdint.h>
#include <string.h>
#define RTP_VERSION             2 /* RTP 固定头版本。 */

#define RTP_PAYLOAD_TYPE_H26X   96
#define RTP_PAYLOAD_TYPE_AAC    97
#define RTP_PAYLOAD_TYPE_PCMA   8

#define RTP_HEADER_SIZE         12
#define RTSP_TIME_UNAVAILABLE   UINT64_C(0) /* 无平台时钟结果。 */

typedef struct {
    char *username;
    char *realm;
    char *nonce;
    char *uri;
    char *response;
} AuthorizationInfo;
AuthorizationInfo* findAuthorizationByValue(const char *auth_value);
void freeAuthorizationInfo(AuthorizationInfo *auth_info);
void generateNonce(char *nonce, int length);
void generateSessionId(char *session_id, size_t size);
/** @brief 服务器发出的 Digest 质询及其校验凭据。 */
typedef struct {
    const char *username;
    const char *password;
    const char *realm;
    const char *nonce;
} RtspDigestChallenge;

int authorizationVerify(const RtspDigestChallenge *challenge, const char *method,
                        const AuthorizationInfo *authorization);

/** @brief 根据注册时的轨道配置生成 SDP，空间不足时返回负值。 */
int rtspWriteSdp(char *buffer, size_t capacity, const char *local_ip, enum VIDEO_e video,
                 const RtspAudioTrackConfig *audio);
uint64_t getTimeMs(void);
uint64_t getNtpTimestamp64(void);
#endif
