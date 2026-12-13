# RTSP component contract

The server core publishes encoded media supplied by its host. It does not
open media files, enumerate directories, loop playback, capture or encode.

## 项目分析

- [设计需求](设计需求/README.md)
- [详细设计](详细设计/README.md)
- [性能指标](性能指标‘/README.md)
- [测试工具](测试工具/README.md)
- [性能优化报告](性能优化报告/README.md)

## Model

- Server: the process-local listener, accept workers and IO loop.
- Stream: an explicitly registered URL path and its media tracks.
- Client session: one viewer's RTSP state, transport and RTP/RTCP state.

Initialize `RtspStreamConfig` with `RTSP_STREAM_CONFIG_INIT`, then set the URL
path, tracks and optional PLAY callback. `rtspRegisterStream` publishes the
complete stream configuration and returns its handle. Use `rtspStream*` for
frame submission and statistics, and `rtspUnregisterStream` for removal.
Update callers and the shared library together.
Internally the model is `rtsp_stream` with `stream_path`. A path has no filesystem
meaning. There is no directory prefix or file fallback. Duplicate paths fail,
so a returned stream handle has one owner. Stream registration and stream
operations use the opaque `RtspStream *` type. C++ callers that previously
stored a stream as `void *` should store it as `RtspStream *`.

This milestone still supports one server per process. Explicit server handles
and per-stream receiver reports are subsequent interface work.

## Lifecycle

`rtspStartServerAsync(const RtspServerConfig *config)` accepts one configuration
object. Initialize it with `RTSP_SERVER_CONFIG_INIT`, then override the listener
and authentication fields. `struct_size` must be at least this library version's
structure size; larger structures are accepted and their extra tail is ignored.
Keep `reserved[8]` zero. The current library does not read those slots.
The configuration and its strings only need to remain valid until start returns.
The legacy blocking entry point retains its positional arguments and constructs
the configuration internally.

1. `rtspModuleInit()` initializes module resources.
2. Register streams with their full track configuration. Registration can also
   occur while the listener is running.
3. `rtspStartServerAsync()` returns success only after bind/listen and worker
   creation have succeeded. Failure closes the listener and permits retry.
4. `rtspStopServer()` stops acceptance, interrupts and joins handshake workers,
   joins the IO loop and clears all clients. It retains registered streams for
   restart. No library worker or callback remains active on return.
5. `rtspModuleDel()` also stops the server and destroys the remaining streams.

The host serializes lifecycle operations. It stops frame producers before
removing their stream or deleting the module. Do not stop, delete a stream or
delete the module from a library callback. The compatibility blocking
`rtspStartServer()` waits until another thread calls stop; the host joins its
own compatibility wrapper thread before module deletion or restart.

The library never installs process signal handlers or terminates its host.
Stop discards pending media rather than waiting for remote delivery.

## 播放通知

`rtspRegisterStream()` 从流配置读取可选的 `on_play` 和 `userdata`。回调参数
`RtspStream *stream` 是注册返回的媒体流句柄，可用于读取该流状态。
首个 PLAY 只有在 SETUP 协商成功、客户端加入媒体流且事件注册成功后才触发通知。
同一连接发送重复 PLAY 时保持原会话状态，独立观看连接分别触发通知。

回调由握手线程调用，可以并发执行，且执行时不持有派发锁、注册表锁或流锁。
调用方应快速记录事件并返回，不在回调内执行启停或删除操作。
`rtspUnregisterStream()` 会等该流已开始的回调返回，之后调用方可以释放回调上下文。
`rtspStopServer()` 等待握手线程结束，已注册流及其回调在下一次启动时继续有效。

## 源码入口

| 源码目录 | 职责和阅读入口 |
| --- | --- |
| `src/server/` | 服务启停、握手线程管理、流注册、连接接管和媒体分发。 [服务启停](../src/server/rtsp_server_handle.c) · [流管理](../src/server/rtsp_stream.c) |
| `src/client/` | 服务端对单个观看连接的处理，包括握手、播放期控制和轨道状态。 [握手](../src/client/rtsp_client_handle.c) · [播放控制](../src/client/rtsp_client_io.c) · [媒体发送](../src/client/rtsp_client_media.c) |
| `src/protocol/` | RTSP 消息拆包、响应生成、SDP 及协议辅助函数。 [消息](../src/protocol/rtsp_message.c) · [SDP](../src/protocol/rtsp_sdp.c) |
| `src/net/` | 套接字操作、轨道传输和 TCP 发送队列。`io_event/` 存放 Linux epoll 和 Windows select 后端。 [轨道传输](../src/net/rtsp_transport.c) · [发送队列](../src/net/socket_outbox.c) · [事件接口](../src/net/io_event/io_event.h) |
| `src/rtp/` | RTP 头序列化、编解码分包和发送统计。 [RTP 发送](../src/rtp/rtp_sender.c) |
| `src/rtcp/` | RTCP 反馈解析和上报。 [反馈处理](../src/rtcp/rtcp_feedback.c) |
| `src/platform/` | 平台线程和同步原语适配。 [线程接口](../src/platform/mthread.h) |

首次 PLAY 协商完成后，握手线程移交套接字和未处理的 TCP 输入。流模块在同一个临界区内
注册事件、将 PLAY 成功响应入队并发布客户端。失败由流模块回滚，握手线程负责回复错误并关闭连接。

## Sending and backpressure

Encoded video is submitted as a complete access unit with a microsecond PTS.
The library packetizes it. It does not retain the caller's buffer after the
submit call returns. Success means acceptance, not receipt by every viewer.
Individual network failures do not fail the whole stream.

Each active TCP connection has a bounded 4 MiB byte outbox, shared by its RTSP
responses and interleaved RTP/RTCP. The queue copies each interleaved header
and its payload together. The IO loop performs
nonblocking writes, retains short-write offsets, and flushes at most 256 KiB
per connection per iteration. Kernel send buffering is requested at 64 KiB.
The outbox enables write notifications when the first chunk is queued and
disables them when the queue drains. Short writes keep the notification enabled.
The event loop can send newly queued data as soon as the socket is ready.
No socket readiness wait or pacing sleep occurs in the live frame submission
path. UDP media sockets are also nonblocking.

On TCP outbox overflow or fatal write error, only that client is disconnected.
The event loop also polls failed outboxes, so cleanup does not depend on the
stalled socket becoming writable again. TEARDOWN replies are drained before
normal close. The old fixed-size per-client media frame rings are removed.

The pacer interface records packet and rate statistics. Scheduling by target
rate would require a send-time queue in the IO loop.

## Gateway integration

The gateway uses the managed asynchronous entry point. It still chooses when
to create/remove outputs and owns the main/sub server sharing policy; it no
longer owns a server thread or interprets a library filesystem prefix.
The gateway registers a PLAY callback for each stream. The callback records
a pending IDR request, which the media pipeline consumes on the encoder side.

Gateway CMake defaults to the header and library under `thirdparty/rtspServer`.
Replace `lib/librtsp_server.so` there with a matching build that exports
`rtspRegisterStream` and `rtspUnregisterStream`. To build RTSP from source with Gateway, set
`RTSP_SERVER_SOURCE_DIR` to the RTSP repository path.

`rtspConfigSession`, the file-server build option, FFmpeg file reader and file
server executable are removed. Existing live examples are media producers;
their explicit file reading stays outside the core.
