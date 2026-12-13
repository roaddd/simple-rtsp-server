/**
 * @file rtsp_client_handle.h
 * @brief 从接受控制连接到完成 PLAY 的握手接口。
 */
#ifndef RTSP_CLIENT_HANDLE_H
#define RTSP_CLIENT_HANDLE_H

#include "protocol/rtsp_message.h"

#define RTSP_SESSION_ID_SIZE 33

/** @brief 握手阶段持有的连接及待交给事件线程处理的字节。 */
typedef struct RtspPendingClient {
    RtspTransport transport;                    /* 握手阶段持有的控制连接及已协商端点。 */
    RtspInput input;                            /* 随连接移交的未消费字节。 */
    char stream_path[RTSP_STREAM_PATH_SIZE];     /* 首次 SETUP 成功的流路径，其前为空串。 */
    char session_id[RTSP_SESSION_ID_SIZE];       /* 当前观看连接对外回显的 Session。 */
    int play_cseq;                              /* 成功接管后用于回复首次 PLAY 的请求序号。 */
} RtspPendingClient;

/** @brief 服务运行期间只读的握手鉴权配置。 */
typedef struct {
    int enabled;
    char user[30];
    char password[30];
} RtspHandshakeAuth;

/** @brief 完成握手。成功时记录待确认的 PLAY，套接字由调用者负责移交或关闭。 */
int rtspNegotiateClient(RtspPendingClient *client, const RtspHandshakeAuth *auth);
int rtspServerStopping(void);

#endif
