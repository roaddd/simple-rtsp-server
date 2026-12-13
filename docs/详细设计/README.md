# rtspServer 详细设计

## 设计目标

![rtspServer 设计目标](drawio/01-design-goals.svg)

[Draw.io 源图](drawio/01-design-goals.drawio)

rtspServer 是由宿主链接的实时流服务组件。宿主提供已编码的媒体和微秒 PTS，组件负责接入观看端、协商轨道、打包和发送。设计目标由 [公开接口](../../include/rtsp_server_api.h)、[设计需求](../设计需求/README.md) 和 [回归用例](../../test/README.md) 对应验证。

> 每张图的 SVG 引用已预留。用 Draw.io 打开源图，导出为 SVG 并保存在源图同一目录，保持同名即可。例如将 `drawio/01-design-goals.drawio` 导出为 `drawio/01-design-goals.svg`，本文档中的图片会自动显示。

## 组件边界与模块

![宿主、RTSP 组件与客户端的职责及模块关系](drawio/02-component-architecture.svg)

[Draw.io 源图](drawio/02-component-architecture.drawio)

- **RKMediaGateway** 负责采集、编码、媒体分发、主辅流配置和共享服务的启停。各 RTSP 输出注册自己的 URL 路径。收到首次 PLAY 通知后，Gateway 记录 IDR 请求，由媒体管线交给编码器。
- **rtspServer** 负责监听、注册流、观看会话、RTSP/SDP、RTP/RTCP 和底层传输。URL 路径是注册表中的查找键。宿主持有 `RtspStream *`；RTSP `Session` 标识单个观看连接。同一路流可以服务多个 Session。 [接口与集成契约](../component_contract.md)

## 服务生命周期

![初始化、启动确认、停服回收与同端口重启](drawio/03-server-lifecycle.svg)

[Draw.io 源图](drawio/03-server-lifecycle.drawio)

启动成功以绑定、监听和必需线程均已就绪为准，启动失败会回收本次资源，允许重试。停服等待接入、握手及 IO 线程退出并清理观看连接，注册流保留用于重启。宿主串行控制生命周期，注销流或销毁模块前先停止相应送帧线程。 [服务生命周期](../../src/server/rtsp_server_handle.c) · [流与 IO 清理](../../src/server/rtsp_stream.c)

## 观看会话与首次 PLAY

![RTSP 协商、PLAY 确认、连接及输入缓冲移交](drawio/04-client-handshake.svg)

[Draw.io 源图](drawio/04-client-handshake.drawio)

- 图中展示典型播放流程。`DESCRIBE` 返回 SDP，已知轨道 URL 的客户端也可以直接发 `SETUP`。每次 `SETUP` 协商一条轨道，并回显该连接的 Session。同一连接的已配置轨道使用相同传输模式，TCP 交织通道互不重叠。
- `PLAY` 校验通过后，握手线程将 `RtspPendingClient` 中的 socket 和已读但未消费的字节移交给 `rtsp_client`。接管过程登记事件、将 `PLAY 200 OK` 入队并发布客户端。失败时回滚并回复错误。成功后才通知宿主。
- `rtspInputPeek` 按文本头和 `Content-Length`，或按 `$` 交织头中的包长拆包。握手时一并读到的后续请求，可在播放期首次 TCP 可写时从缓存继续消费。播放期收到 `TEARDOWN` 后停止新增媒体，TCP 队列排空后关闭。 [握手](../../src/client/rtsp_client_handle.c) · [连接接管](../../src/server/rtsp_stream.c) · [消息拆包](../../src/protocol/rtsp_message.c) · [播放控制](../../src/client/rtsp_client_io.c)

## 线程与对象所有权

![宿主送帧、接入、握手和 IO 线程的职责](drawio/05-threads-and-ownership.svg)

[Draw.io 源图](drawio/05-threads-and-ownership.drawio)

接管路径依次取得事件派发锁、流注册表锁和流锁。媒体提交在流锁内遍历已接管的观看端。TCP 队列使用自己的锁保护入队、刷写和可写订阅。首次 PLAY 回调由握手线程在内部锁外调用，可并发执行；注销流会等待已开始的回调结束。 [流和线程同步](../../src/server/rtsp_stream.c) · [队列同步](../../src/net/socket_outbox.c)

## TCP、UDP 与慢客户端隔离

![同一流的慢客户端 A 与快客户端 B 在 TCP 和 UDP 下的发送路径](drawio/06-tcp-udp-backpressure.svg)

[Draw.io 源图](drawio/06-tcp-udp-backpressure.drawio)

**两条发送路径的共同目标是让送帧线程继续处理快客户端 B。** TCP 依靠每个观看端的有界队列，把慢端的续写交给 IO 线程。UDP 依靠非阻塞发送，在一次提交失败时结束本次提交。

- **TCP**：A 读得慢时，发送队列保留尚未发出的字节和短写偏移。IO 线程等 A 的 socket 可写再续发，每次最多刷写 256 KiB。入队将超过 4 MiB 上限，或发生致命写错误时，仅关闭 A。每条 TCP 控制连接都使用这个队列，TCP 交织模式下媒体包也进入同一个队列。
- **UDP**：每个观看端的每条已协商轨道有独立的 RTP/RTCP UDP socket，它们使用内核 socket 的发送缓冲。RTP 和 RTCP 通过 `sendto()` 立即尝试发送。业务层遇到提交失败时直接返回，当前数据报不会进入应用重试队列。A 接收不及也可能在接收侧丢包，B 的发送仍继续尝试。
- **共享资源**：发送路径隔离的是慢端等待和积压。网口带宽、内核队列等资源仍可能共享。选择 UDP 传媒体的客户端，其 RTSP 控制应答仍走 TCP 及其应用发送队列。 [发送队列](../../src/net/socket_outbox.c) · [传输选择](../../src/net/rtsp_transport.c) · [UDP 发包](../../src/net/socket_io.c)

## 媒体分包与 RTCP 反馈

![编码帧到 RTP 的处理和 RTCP 反馈回路](drawio/07-media-and-feedback.svg)

[Draw.io 源图](drawio/07-media-and-feedback.drawio)

宿主提交返回后即可复用输入帧缓冲。视频轨道按 90 kHz 计算 RTP 时间戳，音频按采样率计算；每个观看端的各轨道独立维护序列号和 SSRC。RTP 提交成功时检查 RTCP SR 的发送间隔，收到 RR 后更新丢包、抖动及可计算的 RTT，可通过回调上报给宿主。Video pacer 接口目前记录目标码率和发送统计。 [媒体处理](../../src/client/rtsp_client_media.c) · [RTP 序列化](../../src/rtp/rtp_sender.c) · [RTCP 反馈](../../src/rtcp/rtcp_feedback.c) · [发送统计](../../src/rtp/rtp_pacer.c)

## 实现范围与验证入口

- **实现范围**：单进程单服务实例，IPv4 监听，支持 TCP 交织与 UDP 单播。可选 Digest 鉴权用于握手。PAUSE 当前会返回 200，媒体分发继续。 [服务配置](../../include/rtsp_server_api.h) · [协议范围与后续验收](../设计需求/README.md)
- **本机回归**：在仓库根目录执行 `sh build/build.sh test`。关键用例覆盖启动失败重试、停服重启、首次 PLAY 与输入移交、TCP 慢客户端隔离、TCP 短写和 UDP 端到端接收。 [测试入口](../../test/README.md)
- **板端验证**：RK3568 与 RKMediaGateway 联调按实机记录验收，关注正常播放、慢端并存、首帧时延、停服耗时与同端口重启。 [性能指标](../性能指标‘/README.md) · [性能优化报告](../性能优化报告/README.md)
