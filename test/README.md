# RTSP server regression tests

从 `simple-rtsp-server` 仓库根目录运行交互式菜单：

```sh
sh ./build/build.sh
```

选择 `4` 编译 GTest 测试程序，编译成功后可以选择立即执行。回到菜单后可以选 `5`
运行已编译的测试。脚本直接显示 GoogleTest 的逐项结果和汇总，并通过 `timeout` 设置 30 秒时限。
在支持颜色的终端中，GoogleTest 通过项显示为绿色，失败项显示为红色。
RTSP 日志使用公共 logger，DEBUG、INFO、WARN、ERROR 分别显示为青色、绿色、黄色、红色。
脚本为标准输出和标准错误分别探测终端。重定向时默认使用纯文本。
可用 `GTEST_COLOR=yes` 或 `GTEST_COLOR=no` 同时开启或关闭颜色，
也可用 `LOGGER_COLOR=yes` 或 `LOGGER_COLOR=no` 单独控制 RTSP 日志颜色。
也可使用命令行直接编译并运行：

```sh
sh ./build/build.sh test
```

测试使用本机编译器，构建目录为 `build/test-build`。配置完成后，可以在该目录手动执行
`cmake --build . --target rtsp_server_test` 编译测试，再执行 `LOGGER_OUTPUT=stderr ./rtsp_server_test` 查看逐项结果
（Windows 下运行 `./rtsp_server_test.exe`）。需要 CTest 汇总和失败日志时，可用 `ctest --output-on-failure`。

测试使用 GoogleTest 和本机 TCP 回环连接，无需摄像头、MPP、ALSA、FFmpeg 或开发板。
RTSP 回归通过公开接口执行，发送队列用例直接调用队列接口。

`build.sh test` 和菜单选项 `4` 默认在项目的父目录和再上一层目录中查找 `common-logger`，
并构建本机 logger。如果仓库在其他位置，可用 `RTSP_LOGGER_SOURCE_DIR` 指定绝对路径。
构建脚本和 CTest 将日志输出到标准错误，
带时间和日志级别。源位置只显示文件名、函数名和行号。
仓库的 `thirdparty/logger/lib/liblogger.so` 是 RK3568 的 AArch64 库。
如果旧构建目录曾选中它，重新执行测试构建即可更新缓存。
也可通过环境变量 `RTSP_LOGGER_LIBRARY` 指定与当前编译器匹配的现成库。
使用绝对路径，并按该库的配置控制输出位置和颜色。

```sh
cmake -S . -B build/tests -DBUILD_TESTING=ON -DRTSP_LOGGER_SOURCE_DIR=/path/to/common-logger
cmake --build build/tests --target rtsp_server_test -j
ctest --test-dir build/tests --verbose
```

Windows 使用 MinGW 时，可设置 `CMAKE_GENERATOR="MinGW Makefiles"` 并将工具链的运行时 DLL 所在目录加入 `PATH`。

The pinned `release-1.11.0` source archive is included in
`thirdparty/googletest`. When testing is enabled, CMake verifies its SHA256,
extracts it under the build directory and compiles it with the current toolchain.
This works offline and also supports the project's older MinGW compiler.
No installed GTest package is used. A library-only build does not extract it.

## 测试覆盖

| 文件 | 用例数 | 验证内容 |
| --- | ---: | --- |
| `lifecycle_test.cpp` | 4 | 端口占用重试、非法配置、扩展配置、空闲握手期间停止及同端口重启 |
| `stream_registration_test.cpp` | 3 | 无效路径、重复注册、删除后重新注册、无效轨道配置回滚、路径长度边界及副本所有权 |
| `rtsp_control_test.cpp` | 2 | PLAY 前后接续控制请求、按正文长度拆包、TCP 交织通道冲突及重试 |
| `null_arguments_test.cpp` | 3 | 空握手上下文和事件、解析及响应输出清理、传输移交与 RTP/RTCP 空参数 |
| `rtp_packetization_test.cpp` | 1 | AAC SDP 十六进制配置、H.265 FU 分片、AAC AU 头及音视频通道分离 |
| `tcp_transport_test.cpp` | 2 | 慢客户端隔离，以及客户端收到 TEARDOWN 响应后读到 EOF |
| `udp_transport_test.cpp` | 1 | SETUP、PLAY、H.264 RTP 序号、时间戳、marker 及 TEARDOWN |
| `play_notification_test.cpp` | 3 | 首次 PLAY 通知、重复 PLAY、主辅流隔离、重启及删除时等待回调 |
| `socket_outbox_test.cpp` | 3 | 短写续发、入队复制、发送顺序、排空通知、4 MiB 队列上限及可写订阅切换 |

慢客户端用例提交 64 帧需要分片的 128 KiB 视频，确认正常客户端每帧都收到最后一个 RTP 包，
同时验证服务器只移除积压客户端。CTest 为整组测试设置 30 秒超时。
Windows 测试走 select，Linux 测试走 epoll。

## 待办

- [ ] 在 RK3568 上联调 RKMediaGateway。用实际码流验证正常播放、慢客户端并存时正常客户端
  持续收流，以及停服后使用同一端口重启。使用 Gateway 的 `test/rtsp/rtsp_e2e_benchmark.py`
  记录首帧延迟，并记录停服耗时。
