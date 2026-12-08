/**
 * @file common.c
 * @brief RTSP 协议公共计算与 SDP 生成。
 *
 * 仅根据已注册轨道描述生成 SDP，不探测本地媒体文件。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__linux__) || defined(__linux)
#include <sys/time.h>
#elif defined(_WIN32) || defined(_WIN64)
#include <Windows.h>
#endif


#include "common.h"
#include "md5.h"
void rtpHeaderInit(struct RtpPacket *rtpPacket, uint8_t csrcLen, uint8_t extension,
                   uint8_t padding, uint8_t version, uint8_t payloadType, uint8_t marker,
                   uint16_t seq, uint32_t timestamp, uint32_t ssrc){
    rtpPacket->rtpHeader.csrcLen = csrcLen;
    rtpPacket->rtpHeader.extension = extension;
    rtpPacket->rtpHeader.padding = padding;
    rtpPacket->rtpHeader.version = version;
    rtpPacket->rtpHeader.payloadType = payloadType;
    rtpPacket->rtpHeader.marker = marker;
    rtpPacket->rtpHeader.seq = seq;
    rtpPacket->rtpHeader.timestamp = timestamp;
    rtpPacket->rtpHeader.ssrc = ssrc;
    return;
}

char *getLineFromBuf(char *buf, int len, char *line){
    while(len > 0){
        *line = *buf;
        line++;
        buf++;
        len--;
        if(*buf == '\n'){
            *line = *buf;
            ++line;
            *line = '\0';
            buf++;
            break;
        }
    }
    return buf;
}
static char *extractValue(const char *source, const char *key){
    const char *start = strstr(source, key);
    if (!start) {
        return NULL;
    }
    start += strlen(key) + 2; // skip key="

    const char *end = strchr(start, '"');
    if (!end) {
        return NULL;
    }

    size_t len = end - start;
    char *value = (char *)malloc(len + 1);
    if (!value) {
        return NULL;
    }

    strncpy(value, start, len);
    value[len] = '\0';
    return value;
}

AuthorizationInfo *findAuthorization(const char *request){
    const char *auth_start = strstr(request, "Authorization: ");
    if (!auth_start) {
        return NULL;
    }

    auth_start += strlen("Authorization: ");
    const char *auth_end = strchr(auth_start, '\r');
    if (!auth_end) {
        auth_end = strchr(auth_start, '\n');
    }
    if (!auth_end) {
        return NULL;
    }

    char *auth_value = (char *)malloc(auth_end - auth_start + 1);
    if (!auth_value) {
        return NULL;
    }
    strncpy(auth_value, auth_start, auth_end - auth_start);
    auth_value[auth_end - auth_start] = '\0';

    AuthorizationInfo *auth_info = (AuthorizationInfo *)malloc(sizeof(AuthorizationInfo));
    if (!auth_info) {
        free(auth_value);
        return NULL;
    }

    auth_info->username = extractValue(auth_value, "username");
    auth_info->realm = extractValue(auth_value, "realm");
    auth_info->nonce = extractValue(auth_value, "nonce");
    auth_info->uri = extractValue(auth_value, "uri");
    auth_info->response = extractValue(auth_value, "response");

    free(auth_value);
    return auth_info;
}
AuthorizationInfo* findAuthorizationByValue(const char *auth_value){
    if(auth_value == NULL){
        return NULL;
    }
    AuthorizationInfo *auth_info = (AuthorizationInfo *)malloc(sizeof(AuthorizationInfo));
    if (!auth_info) {
        return NULL;
    }
    auth_info->username = extractValue(auth_value, "username");
    auth_info->realm = extractValue(auth_value, "realm");
    auth_info->nonce = extractValue(auth_value, "nonce");
    auth_info->uri = extractValue(auth_value, "uri");
    auth_info->response = extractValue(auth_value, "response");
    return auth_info;
}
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
static void generateRandomString(char *buf, int length){
    static const char charset[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (size_t i = 0; i < length; i++) {
        buf[i] = charset[rand() % (sizeof(charset) - 1)];
    }
    return;
}
void generateNonce(char *nonce, int length){
    if (length < 1) {
        nonce[0] = '\0';
        return;
    }
    memset(nonce, 0, length);
    srand((unsigned int)time(NULL));

    char random_string[128] = {0};
    generateRandomString(random_string, sizeof(random_string));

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
void generateSessionId(char *session_id, size_t size){
    if (size < 9) {
        return;
    }
    time_t timestamp = time(NULL);
    srand((unsigned int)timestamp);
    int random_part = rand() % 1000000;
    snprintf(session_id, size, "%02ld%06d", timestamp % 100, random_part);
    return;
}
int authorizationVerify(char *username, char *password, char *realm, char *nonce, char *uri, char * method, char *response){
    // md5(username:realm:password)
    unsigned char res1[16];
    char res1_hex[33] = {0};
    char buffer1[256] = {0};
    sprintf(buffer1,"%s:%s:%s", username, realm, password);
    MD5_CTX md5_1;
    MD5Init(&md5_1);
    MD5Update(&md5_1, buffer1, strlen(buffer1));
    MD5Final(&md5_1, res1);
    for(int i = 0; i < 16; i++) {
        snprintf(&(res1_hex[i * 2]), 3, "%02x", res1[i]);
    }
    // md5(public_method:url)
    unsigned char res2[16];
    char res2_hex[33] = {0};
    char buffer2[256] = {0};
    sprintf(buffer2,"%s:%s", method, uri);
    MD5_CTX md5_2;
    MD5Init(&md5_2);
    MD5Update(&md5_2, buffer2, strlen(buffer2));
    MD5Final(&md5_2, res2);
    for(int i = 0; i < 16; i++) {
        snprintf(&(res2_hex[i * 2]), 3, "%02x", res2[i]);
    }
    // md5( md5(username:realm:password):nonce:md5(public_method:url) )
    unsigned char res[16];
    char res_hex[33] = {0};
    char buffer[512] = {0};
    sprintf(buffer,"%s:%s:%s", res1_hex, nonce, res2_hex);
    MD5_CTX md5;
    MD5Init(&md5);
    MD5Update(&md5, buffer, strlen(buffer));
    MD5Final(&md5, res);
    for(int i = 0; i < 16; i++) {
        snprintf(&(res_hex[i * 2]), 3, "%02x", res[i]);
    }
    // printf("res:%s response:%s\n", res_hex, response);
    if(strcmp(res_hex, response) == 0){
        return 0;
    }
    return -1;
}
/*
#define FF_PROFILE_AAC_MAIN 0
#define FF_PROFILE_AAC_LOW  1
#define FF_PROFILE_AAC_SSR  2
#define FF_PROFILE_AAC_LTP  3
#define FF_PROFILE_AAC_HE   4
#define FF_PROFILE_AAC_HE_V2 28
#define FF_PROFILE_AAC_LD   22
#define FF_PROFILE_AAC_ELD  38
#define FF_PROFILE_MPEG2_AAC_LOW 128
#define FF_PROFILE_MPEG2_AAC_HE  131
*/
static int get_audio_obj_type(int aactype){
    // AAC HE V2 = AAC LC + SBR + PS
    // AAV HE = AAC LC + SBR
    // So whether it's AAC-HEv2 or AAC-HE, they are both AAC-LC
    switch(aactype){
        case 0:
        case 2:
        case 3:
            return aactype + 1;
        case 1:
        case 4:
        case 28:
            return 2;
        default:
            return 2;

    }
    return 2;
}

static int get_sample_rate_index(int freq, int aactype){

    int i = 0;
    int freq_arr[13] = {
        96000, 88200, 64000, 48000, 44100, 32000,
        24000, 22050, 16000, 12000, 11025, 8000, 7350
    };

    // If it is AAC HEv2 or AAC HE, the frequency is halved
    if(aactype == 28 || aactype == 4){
        freq /= 2;
    }

    for(i = 0; i < 13; i++){
        if(freq == freq_arr[i]){
            return i;
        }
    }
    return 4; // The default is 44100
}

static int get_channel_config(int channels, int aactype){
    // If the number of AAC HEv2 channels is halved
    if(aactype == 28){
        return (channels / 2);
    }
    return channels;
}
int generateSDPExt(char *localIp, char *buffer, int buffer_len, int video_type, int audio_type, int sample_rate, int profile, int channels)
{
    memset(buffer, 0, buffer_len);
    /* SDP 是逐行文本格式（RFC 4566 / RFC 8866）：
     *   v=0                         协议版本
     *   o=<user> <session-id> <ver> IN IP4 <address>  会话发起者
     *   c=IN IP4 <address>          连接地址
     *   t=0 0                       会话时间（永久）
     *   a=control:*                 整个 RTSP 会话的控制 URL
     *   m=<media> 0 RTP/AVP <PT>    媒体描述及 RTP payload type
     *   a=rtpmap:<PT> <codec>/<clock>[/channels]
     *   a=fmtp:<PT> <codec parameters>
     *   a=control:track0|track1    SETUP 所用的轨道 URL
     * a=rtpmap/交织端口之外的媒体属性由后续分支按音视频分别填写。
     */
    sprintf(buffer, "v=0\r\n"
                    "o=- 9%ld 1 IN IP4 %s\r\n"
                    "c=IN IP4 %s\r\n"
                    "t=0 0\r\n"
                    "a=control:*\r\n",
            (long int)time(NULL), localIp, localIp);
    if(video_type != VIDEO_NONE){
        sprintf(buffer + strlen(buffer), "m=video 0 RTP/AVP %d\r\n"
                                         "a=rtpmap:%d %s/90000\r\n"
                                         //"a=fmtp:%d profile-level-id=42A01E; packetization-mode=1; sprop-parameter-sets=Z0IACpZTBYmI,aMljiA==\r\n"
                                         "a=fmtp:%d packetization-mode=1\r\n"
                                         "a=control:track0\r\n",
                RTP_PAYLOAD_TYPE_H26X, RTP_PAYLOAD_TYPE_H26X, video_type == VIDEO_H264 ? "H264" : "H265", RTP_PAYLOAD_TYPE_H26X);
    }
    if(audio_type != AUDIO_NONE){
        if (audio_type == AUDIO_AAC){
            char config[10] = {0};
            int index = get_sample_rate_index(sample_rate, profile);
            /* SDP fmtp config 的 16 位 AudioSpecificConfig 布局见上方 generateSDP；
             * byte 0 = AOT(5) | frequencyIndex 高 3 位，
             * byte 1 = frequencyIndex 低 1 位 | channels(4) | 000。
             */
            sprintf(config, "%02x%02x", (uint8_t)((get_audio_obj_type(profile)) << 3)|(index >> 1), (uint8_t)((index << 7)|(channels << 3)));
            sprintf(buffer + strlen(buffer), "m=audio 0 RTP/AVP %d\r\n"
                                             "a=rtpmap:%d MPEG4-GENERIC/%u/%u\r\n"
                                             "a=fmtp:%d streamtype=5;profile-level-id=1;mode=AAC-hbr;config=%04u;sizelength=13;indexlength=3;indexdeltalength=3\r\n"
                                             "a=control:track1\r\n",
                    RTP_PAYLOAD_TYPE_AAC, RTP_PAYLOAD_TYPE_AAC, sample_rate, channels, RTP_PAYLOAD_TYPE_AAC, atoi(config));
        }
        else{
            sprintf(buffer + strlen(buffer), "m=audio 0 RTP/AVP %d\r\n"
                                             "a=rtpmap:%d PCMA/%u/%u\r\n"
                                             "a=control:track1\r\n",
                    RTP_PAYLOAD_TYPE_PCMA, RTP_PAYLOAD_TYPE_PCMA, sample_rate, channels);
        }
    }
    return 0;
}
// aactype = ffmpeg --> AVCodecParameters *codecpar->profile
void adtsHeader(char *adts_header_buffer, int data_len, int aactype, int frequency, int channels){

    int audio_object_type = get_audio_obj_type(aactype);
    int sampling_frequency_index = get_sample_rate_index(frequency, aactype);
    int channel_config = get_channel_config(channels, aactype);

    int adts_len = data_len + 7;

    /* AAC ADTS 固定 7 字节头（ISO/IEC 13818-7，无 CRC）：
     *  byte 0  | syncword[11:4] = 0xff                              |
     *  byte 1  | sync[3:0](4) | ID(1) | layer(2) | protection_absent(1) |
     *  byte 2  | profile(2) | sampling_frequency_index(4) | private(1) | channel[2] |
     *  byte 3  | channel[1:0](2) | original(1) | home(1) | copyright(2) | frame_length[12:11] |
     *  byte 4  | frame_length[10:3]                                |
     *  byte 5  | frame_length[2:0](3) | buffer_fullness[10:6](5)   |
     *  byte 6  | buffer_fullness[5:0](6) | raw_blocks(2)           |
     * frame_length 包含 7 字节 ADTS 头和 AAC 数据；此处 fullness=0x7ff、raw_blocks=0。
     */
    adts_header_buffer[0] = 0xff;         //syncword:0xfff                          high 8bits
    adts_header_buffer[1] = 0xf0;         //syncword:0xfff                          low 4bits
    adts_header_buffer[1] |= (0 << 3);    //MPEG Version:0 for MPEG-4,1 for MPEG-2  1bit
    adts_header_buffer[1] |= (0 << 1);    //Layer:0                                 2bits
    adts_header_buffer[1] |= 1;           //protection absent:1                     1bit

    adts_header_buffer[2] = (audio_object_type - 1)<<6;            //profile:audio_object_type - 1                      2bits
    adts_header_buffer[2] |= (sampling_frequency_index & 0x0f)<<2; //sampling frequency index:sampling_frequency_index  4bits
    adts_header_buffer[2] |= (0 << 1);                             //private bit:0                                      1bit
    adts_header_buffer[2] |= (channel_config & 0x04)>>2;           //channel configuration:channel_config               high 1bit

    adts_header_buffer[3] = (channel_config & 0x03)<<6;     //channel configuration:channel_config      low 2bits
    adts_header_buffer[3] |= (0 << 5);                      //original：0                               1bit
    adts_header_buffer[3] |= (0 << 4);                      //home：0                                   1bit
    adts_header_buffer[3] |= (0 << 3);                      //copyright id bit：0                       1bit
    adts_header_buffer[3] |= (0 << 2);                      //copyright id start：0                     1bit
    adts_header_buffer[3] |= ((adts_len & 0x1800) >> 11);           //frame length：value   high 2bits

    adts_header_buffer[4] = (uint8_t)((adts_len & 0x7f8) >> 3);     //frame length:value    middle 8bits
    adts_header_buffer[5] = (uint8_t)((adts_len & 0x7) << 5);       //frame length:value    low 3bits
    adts_header_buffer[5] |= 0x1f;                                 //buffer fullness:0x7ff high 5bits
    adts_header_buffer[6] = 0xfc;
    return;
}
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
    return 0;
}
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
    seconds = (total_100ns / 10000000ULL) + ntp_epoch_offset;
    fraction = ((total_100ns % 10000000ULL) << 32) / 10000000ULL;
    return (seconds << 32) | (fraction & 0xffffffffULL);
#endif
    return 0;
}
// t (rtsp/rtp timestamp, in seconds)=t (collection timestamp, in seconds) * audio and video clock frequency 
// or t (rtsp/rtp timestamp, in milliseconds)=(collection timestamp, in milliseconds) * (clock frequency/1000)
uint32_t getTimestamp(uint32_t sample_rate){
    uint32_t ts;
#if defined(__linux__) || defined(__linux)
    struct timeval tv = {0};
    gettimeofday(&tv, NULL);
    ts = ((tv.tv_sec * 1000) + ((tv.tv_usec + 500) / 1000)) * sample_rate / 1000; // clockRate/1000;
#elif defined(_WIN32) || defined(_WIN64)
    FILETIME ft;
    SYSTEMTIME st;
    uint64_t epoch_time = 0;
    GetSystemTime(&st);
    SystemTimeToFileTime(&st, &ft);
    epoch_time = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    uint64_t milliseconds = epoch_time / 10000;
    ts = (uint32_t)((milliseconds + 500) * sample_rate / 1000);
#endif
    return ts;
}
