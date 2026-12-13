/**
 * @file rtsp_result.h
 * @brief RTSP 库内部操作的通用返回值。
 *
 * 仅用于成功或失败的操作结果。RTSP 响应状态码由协议模块定义。
 * 布尔判断、实收字节数及系统错误码按各自语义传递。
 */
#ifndef RTSP_RESULT_H
#define RTSP_RESULT_H

#define RTSP_RESULT_OK 0       /* 操作成功。 */
#define RTSP_RESULT_ERROR (-1) /* 操作失败，失败原因由对应操作负责报告。 */

#endif
