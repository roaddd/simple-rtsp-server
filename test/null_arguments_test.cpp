/**
 * @file null_arguments_test.cpp
 * @brief 验证握手、事件和协议处理入口对空指针的返回及清理行为。
 */
#include "test_socket.h"
#include <gtest/gtest.h>

extern "C" {
#include "client/rtsp_client_handle.h"
#include "platform/rtsp_result.h"
#include "rtcp/rtcp_feedback.h"
#include "server/rtsp_stream.h"
}

/**
 * @brief 拒绝空握手参数及缺少客户端对象的事件。
 * @details 使用独立对象触发错误分支，确认入口在访问事件后端和客户端状态前返回。
 */
TEST(RtspNullArguments, RejectsMissingHandshakeAndEventContext) {
    RtspHandshakeAuth auth{};
    RtspPendingClient pending{};
    EXPECT_EQ(RTSP_RESULT_ERROR, rtspNegotiateClient(nullptr, &auth));
    EXPECT_EQ(RTSP_RESULT_ERROR, rtspNegotiateClient(&pending, nullptr));
    EXPECT_EQ(RTSP_STATUS_INTERNAL_SERVER_ERROR, attachClient(nullptr));

    event_data_ptr_t event{};
    event.fd_type = FD_TYPE_TCP;
    EXPECT_EQ(RTSP_RESULT_ERROR, rtspClientRead(nullptr));
    EXPECT_EQ(RTSP_RESULT_ERROR, rtspClientRead(&event));
    EXPECT_EQ(RTSP_RESULT_ERROR, rtspClientWrite(nullptr));
    EXPECT_EQ(RTSP_RESULT_ERROR, rtspClientWrite(&event));

    EXPECT_EQ(RTSP_RESULT_ERROR, addEvent(EVENT_IN, nullptr));
    EXPECT_EQ(RTSP_RESULT_ERROR, setEventWritable(nullptr, 1));
    EXPECT_EQ(RTSP_RESULT_ERROR, delEvent(nullptr));
    retireEventData(nullptr);
}

/**
 * @brief 解析或构造响应缺少参数时，清除可供调用方使用的旧字段。
 * @details 用非零 CSeq 和响应长度模拟复用的缓冲区，失败后预期它们被置零。
 *          普通状态响应仍允许省略 Session。
 */
TEST(RtspNullArguments, ClearsStaleParseAndReplyState) {
    RtspInput input{};
    RtspWireFrame frame{};
    EXPECT_EQ(RTSP_INPUT_MALFORMED, rtspInputPeek(nullptr, &frame));
    EXPECT_EQ(RTSP_INPUT_MALFORMED, rtspInputPeek(&input, nullptr));

    RtspRequest request{};
    request.cseq = 7;
    request.header_count = 1;
    EXPECT_EQ(RTSP_RESULT_ERROR, rtspRequestParse(nullptr, &frame, &request));
    EXPECT_EQ(0, request.cseq);
    EXPECT_EQ(0U, request.header_count);
    EXPECT_EQ(nullptr, rtspRequestHeader(&request, nullptr));

    RtspResponse response{};
    rtspReplyStatus(&response, 1, RTSP_STATUS_OK, nullptr);
    ASSERT_GT(response.size, 0U);
    rtspReplyDescribe(&response, nullptr, "v=0\r\n");
    EXPECT_EQ(0U, response.size);
    rtspReplyOptions(nullptr, 1);
}

/**
 * @brief 传输接口拒绝空数据，失败的移交保留源对象的协商状态。
 * @details TCP 交织 SETUP 只写入通道信息，因此可在不创建套接字的情况下
 *          验证发送入口和所有权移交入口的异常路径。
 */
TEST(RtspNullArguments, PreservesTransportAfterInvalidMoveAndSend) {
    RtspTransport transport{};
    rtspTransportInit(&transport, INVALID_SOCKET, nullptr);
    ASSERT_EQ(RTSP_RESULT_OK,
              rtspTransportSetup(&transport, RTSP_TRACK_VIDEO, "RTP/AVP/TCP;unicast;interleaved=0-1"));
    EXPECT_EQ(RTSP_RESULT_ERROR, rtspTransportSendPacket(&transport, RTSP_TRACK_VIDEO, 0, nullptr, 12));
    rtspTransportMove(nullptr, &transport);
    EXPECT_EQ(RTP_OVER_TCP, transport.mode);
    EXPECT_TRUE(transport.tracks[RTSP_TRACK_VIDEO].configured);
    EXPECT_EQ(RTSP_RESULT_ERROR, rtpSendVideo(nullptr, VIDEO_H264, nullptr));
    rtcpHandleInterleaved(nullptr, 1, nullptr, 0);
    rtcpHandleUdp(nullptr, RTSP_TRACK_VIDEO, nullptr, 0);
    rtspTransportClose(&transport);
    rtspTransportClose(nullptr);
}
