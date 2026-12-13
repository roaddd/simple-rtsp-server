# RTSP 测试工具

本机使用 GTest 验证协议和资源行为。Gateway 用 FFmpeg 做实际解码验证和多轮拉流。长时间并发、服务端资源计量及板端停机测量需要另行采样。 [测试覆盖](../../test/README.md) · [性能指标](../性能指标/README.md)

## 本机 GTest

在 `simple-rtsp-server` 仓库根目录执行。

```sh
sh ./build/build.sh test
```

也可执行 `sh ./build/build.sh`，选 `4` 编译并根据提示运行，选 `5` 运行已编译的测试。脚本直接输出逐项结果和分级 RTSP 日志。测试用本机编译器构建 GoogleTest 和 `common-logger`，也可配置匹配本机的 logger 库。终端颜色可通过 `GTEST_COLOR` 和 `LOGGER_COLOR` 控制。 [构建脚本](../../build/build.sh) · [测试构建](../../test/README.md)

需要筛选测试和导出报告时，可从仓库根目录直接运行已编译的程序。Windows 使用 `rtsp_server_test.exe`。

```sh
./build/test-build/rtsp_server_test --gtest_list_tests
./build/test-build/rtsp_server_test \
  --gtest_filter='RtspLifecycle.*:RtspPlayNotification.*'
./build/test-build/rtsp_server_test \
  --gtest_filter='RtspTcpTransport.*:RtspUdpTransport.*:RtspControl.*:RtspPacketization.*'
./build/test-build/rtsp_server_test \
  --gtest_output=xml:build/test-build/rtsp-regression.xml
```

回归用例和数量见测试覆盖表。慢客户端用例通过建立两个真实 TCP 回环连接，其中一个完成 PLAY 后不再读取，验证健康端连续收帧及慢端清理。发送队列测试验证空队列的可写订阅、短写续发和排空后取消订阅。Windows 本机执行的是 select，Linux 构建执行 epoll。 [慢客户端回归](../../test/tcp_transport_test.cpp) · [队列回归](../../test/socket_outbox_test.cpp) · [测试覆盖表](../../test/README.md)

## FFmpeg 解码验证与 Gateway 首帧采样

### 同时查看解码画面

在有图形桌面的客户端运行 FFplay，将地址换成实际服务地址。FFplay 使用 FFmpeg 库解码并显示画面。

```sh
ffplay -rtsp_transport tcp rtsp://127.0.0.1:8554/live
```

如需用同一个 FFmpeg 进程解码和显示，可先用 `ffmpeg -devices` 确认支持 SDL2，再将输出接到 SDL2 窗口。

```sh
ffmpeg -nostdin -hide_banner -allowed_media_types video -rtsp_transport tcp \
  -i rtsp://127.0.0.1:8554/live -map 0:v:0 -an -t 15 -f sdl2 'RTSP live'
```

SDL2 命令只显示视频。如需同时听音频，使用 FFplay。性能采样仍使用 `-f null -`，
这样测量口径只包含拉流和解码。独立运行 FFplay 时会增加一个观看连接，计入并发数。

### 解码首帧采样

先启动 `rtsp_server_live_av`。在安装了 Python 3 和 FFmpeg 的客户端运行 [首帧采样脚本](rtsp_first_frame_benchmark.py)。
以下命令从仓库根目录执行，默认对 `/live` 串行采样，TCP 和 UDP 各跑 30 轮。

```sh
python3 "docs/测试工具/rtsp_first_frame_benchmark.py"
```

在另一台电脑上跑时，用 `--url` 指定服务实际地址。可用 `--transport tcp` 或 `--transport udp` 单独测一种传输，
用 `--rounds` 修改轮数。默认单轮超时 15 秒，可用 `--timeout-sec` 调整。

每轮只协商视频，解出一帧并退出后才计为成功。计时包含 FFmpeg 进程启动、RTSP 握手、等待首帧、视频解码和进程退出。
脚本输出每轮结果、成功率、超时数、其他失败数及有效样本的 P50/P95。有任一轮失败时，脚本返回非零状态。

### 单流四客户端并发拉流

保持 `rtsp_server_live_av` 运行。在 Ubuntu 上从仓库根目录执行 [并发拉流脚本](rtsp_concurrent_playback.sh)，需要 FFmpeg 和 `timeout`。

```sh
sh "docs/测试工具/rtsp_concurrent_playback.sh"
```

脚本默认对 `rtsp://127.0.0.1:8554/live` 同时启动 2 个 TCP 和 2 个 UDP 视频客户端，每路解码 60 秒。
可以在脚本路径后传入一个 RTSP 地址。每路进度和错误日志保存在启动脚本时所在目录的 `rtsp-concurrent-results/`，每次运行单独保存。

脚本检查每路 FFmpeg 的退出状态、解码帧数、结束标记、输出时长和错误日志。
输出达到 59 秒即满足时长要求，为末帧时间戳留出余量。25 fps 的示例码流预期每路约 1500 帧。四路全部通过时，脚本返回 0。

### TCP 慢客户端隔离

保持 `rtsp_server_live_av` 运行，并保留服务端日志。在 Ubuntu 上从仓库根目录执行 [慢客户端测试脚本](rtsp_slow_client_playback.sh)。

```sh
sh "docs/测试工具/rtsp_slow_client_playback.sh"
```

在有图形桌面的会话中，可以让同一个正常客户端输出 SDL2 窗口并记录解码进度。此模式需要 FFmpeg 支持 SDL2。

```sh
sh "docs/测试工具/rtsp_slow_client_playback.sh" --display
```

脚本默认连接 `rtsp://127.0.0.1:8554/live`。可在命令末尾传入另一个 RTSP 地址。
脚本确认第一个 TCP 客户端已经解码后暂停它，使它保持连接但停止读取。另一个 TCP 客户端持续解码视频 150 秒。
两路进度和错误日志按次保存在运行目录下的 `rtsp-slow-client-results/`。

脚本的 `正常端 PASS` 表示 FFmpeg 正常退出、解码输出至少 149 秒并且错误日志为空。
同时在服务端日志看到 `reason=send queue limit exceeded`，才确认已验证队列超限后的慢端隔离。
查看画面时也可以观察服务端打印这条日志前后，正常画面是否持续播放。脚本结束时会清理其启动的客户端。

### Gateway 首帧与服务端打点

需要同时采集 Gateway 服务端日志时，在 `RKMediaGateway` 仓库根目录运行已有脚本。
日志路径按现场实际输出替换，可省略 `--gateway-log`。

```sh
python3 test/rtsp/rtsp_e2e_benchmark.py \
  --url rtsp://127.0.0.1:8554/live_sub \
  --rounds 30 --transport tcp --timeout-sec 12 --interval-sec 1 \
  --gateway-log /tmp/gw.log --session live_sub
```

脚本现有输出包含逐轮时间、均值、P95 和失败轮数。用于正式性能对比前，需要核对以下采样条件。

- 当前脚本匹配任意包含 `showinfo` 的日志，可能匹配滤镜初始化。正式首帧采样应确认带 `n:` 的帧记录，或使用等价的解码帧事件。
- 当前脚本使用阻塞的 `stderr.readline()`，静默时可能超过单轮超时。批量采样可先由外层 `timeout` 限制总时长。若要保证单轮退出，应改为可超时的日志读取，并以单调时钟计时。
- 脚本最后返回 `0`，自动判定要读取 `failed_rounds` 和有效样本数。Gateway 日志按流路径筛选，当前缺少和并发客户端逐轮对应的连接标识，因此应在串行拉流场景采集这项指标。

工具源码为 `RKMediaGateway/test/rtsp/rtsp_e2e_benchmark.py`。客户端指标和 `detect_to_send_us` 的定义见[性能指标](../性能指标/README.md)。

## RK3568 联调采样

1. 在 Linux 上先执行完整 GTest。使用 RK3568 工具链执行 `sh ./build/build.sh rk3568`，将安装产物中的 `librtsp_server.so` 与已同步的新头文件一起用于构建 Gateway。
2. 板端分别验证主辅流单独播放、主辅流同时播放、TCP 交织、UDP 单播、客户端重连及服务同端口重启。记录板端版本、码流参数和连接结果。
3. 正常端与慢端并存时，健康端保持解码。测试端另建 TCP 连接，在 SETUP、PLAY 成功后保持打开并停止读取。记录健康端最长帧间隔、慢端退出原因和提交耗时。
4. 容量测试逐级增加观看端，保存实际完成 PLAY 和持续收流的连接数。可用 `pidstat -u -r -p <PID> 1` 采样 CPU/RSS，通过 `/proc/<PID>/status` 和 `/proc/<PID>/fd` 观察线程及 FD。队列峰值和提交耗时需在 RTSP 库或测试宿主增加测点后采集。

Linux epoll、RK3568 实机和测试工具后续增强的状态见[性能优化报告](../性能优化报告/README.md)。
