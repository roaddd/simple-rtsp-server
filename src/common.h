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
#define RTP_VESION              2

#define RTP_PAYLOAD_TYPE_H26X   96
#define RTP_PAYLOAD_TYPE_AAC    97
#define RTP_PAYLOAD_TYPE_PCMA   8

#define RTP_HEADER_SIZE         12

#define PTK_RTP_TCP_MAX         1400 // rtp over tcp

/*
 *
 *    0                   1                   2                   3
 *    0 1 2 3 4 5 6 7|0 1 2 3 4 5 6 7|0 1 2 3 4 5 6 7|0 1 2 3 4 5 6 7
 *   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *   |V=2|P|X|  CC   |M|     PT      |       sequence number         |
 *   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *   |                           timestamp                           |
 *   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *   |           synchronization source (SSRC) identifier            |
 *   +=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+
 *   |            contributing source (CSRC) identifiers             |
 *   :                             ....                              :
 *   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *
 */
struct RtpHeader
{
    /* byte 0 */
    uint8_t csrcLen : 4;
    uint8_t extension : 1;
    uint8_t padding : 1;
    uint8_t version : 2;

    /* byte 1 */
    uint8_t payloadType : 7;
    uint8_t marker : 1;

    /* bytes 2,3 */
    uint16_t seq;

    /* bytes 4-7 */
    uint32_t timestamp;

    /* bytes 8-11 */
    uint32_t ssrc;
};

struct RtpPacket
{
    struct RtpHeader rtpHeader;
    uint8_t payload[0];
};

/* RTSP interleaved 二进制帧（RFC 2326 10.12）：
 *  bit  0               8              16                              32
 *      +---------------+---------------+-------------------------------+
 *      | '$' (0x24)    | channel (8)   | payload length (16, 网络序)   |
 *      +---------------+---------------+-------------------------------+
 *      | RTP 或 RTCP packet，长度由 payload length 指定               ...
 * SETUP 的 interleaved=RTP通道-RTCP通道 决定 channel 的媒体和包类型。
 */
struct rtp_tcp_header
{
    uint8_t magic;   // $
    uint8_t channel; // 0-1
    uint16_t rtp_len16;
};
typedef struct {
    char *username;
    char *realm;
    char *nonce;
    char *uri;
    char *response;
} AuthorizationInfo;
void rtpHeaderInit(struct RtpPacket *rtpPacket, uint8_t csrcLen, uint8_t extension,
                   uint8_t padding, uint8_t version, uint8_t payloadType, uint8_t marker,
                   uint16_t seq, uint32_t timestamp, uint32_t ssrc);
char *getLineFromBuf(char *buf, int len, char *line);

AuthorizationInfo* findAuthorization(const char *request);
AuthorizationInfo* findAuthorizationByValue(const char *auth_value);
void freeAuthorizationInfo(AuthorizationInfo *auth_info);
void generateNonce(char *nonce, int length);
void generateSessionId(char *session_id, size_t size);
int authorizationVerify(char *username, char *password, char *realm, char *nonce, char *uri, char * method, char *response);

int generateSDPExt(char *localIp, char *buffer, int buffer_len, int video_type, int audio_type, int sample_rate, int profile, int channels);
void adtsHeader(char *adts_header_buffer, int data_len, int aactype, int frequency, int channels);
uint64_t getTimeMs(void);
uint64_t getNtpTimestamp64(void);
uint32_t getTimestamp(uint32_t sample_rate);
#endif
