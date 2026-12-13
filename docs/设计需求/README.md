# RTSP 服务设计需求

`simple-rtsp-server` 是供宿主程序链接的 RTSP 实时流服务器。宿主提交已编码的媒体访问单元和微秒 PTS，RTSP 库负责注册流、协商客户端、封装 RTP、处理 RTCP 和管理发送连接。目前支持一个进程内的 IPv4 监听实例。示例程序可通过文件或设备生产码流。 [公开接口](../../include/rtsp_server_api.h) · [组件契约](../component_contract.md)

## RKMediaGateway 与 RTSP 库的职责

| 职责 | RKMediaGateway | RTSP 库 |
| --- | --- | --- |
| 媒体来源 | 采集、编码，维护主辅流配置和输出队列 | 接收编码帧，按轨道时钟换算 RTP 时间戳 |
| 服务与流 | 决定何时启停共享服务，每个输出注册自己的流 | 管理监听线程、流注册表、客户端会话和套接字 |
| 首帧 | 根据 PLAY 通知请求编码器产生 IDR，并控制参数集和关键帧策略 | 在首个 PLAY 接管成功后通知该流，按协商结果分发媒体 |
| 网络反馈 | 根据反馈决定上层统计或调整策略 | 解析 RTCP Receiver Report，按流路径和媒体类型上报 |

媒体流由 URL 路径标识。客户端 Session 由 SETUP 协商生成，标识单个观看连接。一路媒体流可同时服务多个 Session。`RtspStream *` 是宿主持有的流句柄，`RtspStreamConfig` 描述路径、轨道、播放回调及其上下文。 [流注册与连接接管](../../src/server/rtsp_stream.c) · [握手](../../src/client/rtsp_client_handle.c)

## 功能与验收

| 需求 | 可观察的验收条件 | 当前证据 |
| --- | --- | --- |
| 启动成功可确认 | `rtspStartServerAsync` 成功后可连接。端口占用时返回失败，释放端口后可以重试 | [生命周期测试](../../test/lifecycle_test.cpp) |
| 停止完成可确认 | `rtspStopServer` 返回后库内工作线程和回调已结束，观看连接回收，已注册的流可随服务在同一端口重启 | [生命周期测试](../../test/lifecycle_test.cpp) · [播放通知测试](../../test/play_notification_test.cpp) |
| 流配置一次发布 | 路径、轨道和回调一起可见。重复路径或无效配置注册失败，注销后路径可重用 | [流注册测试](../../test/stream_registration_test.cpp) |
| 首次 PLAY 通知 | 连接和事件注册完成后才能确认 PLAY。首次 PLAY 通知该流一次，重复 PLAY 维持会话，注销等待在途回调 | [播放通知测试](../../test/play_notification_test.cpp) · [控制请求测试](../../test/rtsp_control_test.cpp) |
| 轨道与传输 | 支持 H.264/H.265 视频和 AAC/PCMA 音频，支持 TCP 交织及 UDP 单播。音视频使用各自协商的端点 | [控制请求测试](../../test/rtsp_control_test.cpp) · [UDP 测试](../../test/udp_transport_test.cpp) · [RTP 分包测试](../../test/rtp_packetization_test.cpp) |
| 慢客户端隔离 | TCP 发送队列拥塞超限后，关闭对应连接。其他观看端仍持续接收，提交线程保持可用 | [TCP 传输测试](../../test/tcp_transport_test.cpp) · [发送队列测试](../../test/socket_outbox_test.cpp) |
| 有序关闭观看连接 | 正常 TEARDOWN 后停止新增媒体，排空当时已入队的数据和应答，客户端收到完整应答及 EOF | [TCP 传输测试](../../test/tcp_transport_test.cpp) |

## 调用与并发约定

1. 调用 `rtspModuleInit`，用 `RTSP_STREAM_CONFIG_INIT` 初始化配置，并调用 `rtspRegisterStream`。监听运行期间也可以注册新流。
2. 调用 `rtspStartServerAsync` 绑定监听。编码完成后按轨道调用 `rtspStreamSendVideoFrame` 或 `rtspStreamSendAudioFrame`。提交返回后可复用帧缓冲，返回值反映提交调用结果，客户端收包需在接收端验证。
3. 停止向流提交媒体后调用 `rtspUnregisterStream`。宿主串行控制启停和销毁。PLAY 回调可能并发执行，可查询该流状态，回调内禁止启停服务或注销流。

首次 PLAY 前由握手线程持有连接。成功接管时同时发布客户端、登记事件、排入 PLAY 应答并移交已读但未消费的 TCP 字节。播放后事件线程处理控制与反馈，送帧线程在流锁内分发。需要同时获取锁时，顺序为事件派发锁、注册表锁、流锁。 [服务启停](../../src/server/rtsp_server_handle.c) · [连接接管](../../src/server/rtsp_stream.c) · [播放阶段](../../src/client/rtsp_client_io.c)

## 尚待确认的协议行为

- 单连接各轨道协商同一种媒体传输。TCP 交织通道需要互不重叠，UDP 支持单播。混用 TCP/UDP、组播、多实例和 IPv6 可在有业务需求时另行设计。 [传输协商](../../src/net/rtsp_transport.c)
- 播放阶段目前对 PAUSE 回复 `200`，媒体分发仍继续。若需要正式支持暂停，验收应覆盖暂停后停止出包、恢复后首帧可解码，以及其他客户端持续播放。 [播放阶段](../../src/client/rtsp_client_io.c)
- 鉴权有握手中的 Digest 处理。建议把鉴权交互、RTCP 上报、更多编解码与传输的组合纳入后续覆盖。Linux epoll 和 RK3568 Gateway 联调按实机测试记录验收。 [握手](../../src/client/rtsp_client_handle.c) · [测试工具](../测试工具/README.md)
