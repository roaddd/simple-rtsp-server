# RTSP 测试工具

本机使用 GTest 验证协议和资源行为。Gateway 用 FFmpeg 做实际解码验证和多轮拉流。长时间并发、服务端资源计量及板端停机测量需要另行采样。 [测试覆盖](../../test/README.md) · [性能指标](../性能指标‘/README.md)

## 本机 GTest

在 `simple-rtsp-server` 仓库根目录执行。

```sh
sh ./build/build.sh test
```

也可执行 `sh ./build/build.sh`，选 `4` 编译并根据提示运行，选 `5` 运行已编译的测试。脚本直接输出逐项结果，终端颜色由 `GTEST_COLOR` 控制。测试使用仓库中的 GoogleTest 压缩包和本机日志适配器，编译器无需与 RK3568 上的预编译 logger 匹配。 [构建脚本](../../build/build.sh) · [测试构建](../../test/CMakeLists.txt)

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

先启动提供有效编码帧的示例或 Gateway。使用客户端能访问的 IP、监听端口和流路径。以下以同机运行的 Gateway 子码流为例，可将 `tcp` 改为 `udp` 后再独立执行一轮。

```sh
timeout 15s ffmpeg -hide_banner -loglevel info -rtsp_transport tcp \
  -i rtsp://127.0.0.1:8554/live_sub -map 0:v:0 -an -frames:v 1 -f null -
```

成功标准为 FFmpeg 完成一帧视频输出并正常退出。需要多轮采样时，在 `RKMediaGateway` 仓库根目录运行已有脚本。日志路径按现场实际输出替换，可省略 `--gateway-log`。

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

工具源码为 `RKMediaGateway/test/rtsp/rtsp_e2e_benchmark.py`。客户端指标和 `detect_to_send_us` 的定义见[性能指标](../性能指标‘/README.md)。

## RK3568 联调采样

1. 在 Linux 上先执行完整 GTest。使用 RK3568 工具链执行 `sh ./build/build.sh rk3568`，将安装产物中的 `librtsp_server.so` 与已同步的新头文件一起用于构建 Gateway。
2. 板端分别验证主辅流单独播放、主辅流同时播放、TCP 交织、UDP 单播、客户端重连及服务同端口重启。记录板端版本、码流参数和连接结果。
3. 正常端与慢端并存时，健康端保持解码。测试端另建 TCP 连接，在 SETUP、PLAY 成功后保持打开并停止读取。记录健康端最长帧间隔、慢端退出原因和提交耗时。
4. 容量测试逐级增加观看端，保存实际完成 PLAY 和持续收流的连接数。可用 `pidstat -u -r -p <PID> 1` 采样 CPU/RSS，通过 `/proc/<PID>/status` 和 `/proc/<PID>/fd` 观察线程及 FD。队列峰值和提交耗时需在 RTSP 库或测试宿主增加测点后采集。

Linux epoll、RK3568 实机和测试工具后续增强的状态见[性能优化报告](../性能优化报告/README.md)。
