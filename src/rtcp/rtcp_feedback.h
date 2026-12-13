/**
 * @file rtcp_feedback.h
 * @brief 播放阶段处理 TCP 交织或 UDP 轨道收到的 RTCP 反馈。
 */
#ifndef _RTCP_FEEDBACK_H_
#define _RTCP_FEEDBACK_H_

#include "net/rtsp_transport.h"
#include <stdint.h>

struct rtsp_client;

/**
 * @brief 按协商的交织通道查找 RTCP 轨道并更新反馈统计。
 * @param clientinfo 已移交给事件线程的客户端。
 * @param channel TCP 交织帧的通道号。
 * @param payload 完整交织帧中的 RTCP 数据。
 * @param payload_len RTCP 数据字节数。
 */
void rtcpHandleInterleaved(struct rtsp_client *clientinfo, uint8_t channel, const uint8_t *payload, int payload_len);
/**
 * @brief 处理某个轨道的 UDP RTCP 数据报并更新反馈统计。
 * @param clientinfo 已移交给事件线程的客户端。
 * @param track 收到数据报的轨道。
 * @param payload RTCP 数据报内容。
 * @param payload_len RTCP 数据字节数。
 */
void rtcpHandleUdp(struct rtsp_client *clientinfo, RtspTrack track, const uint8_t *payload, int payload_len);

#endif
