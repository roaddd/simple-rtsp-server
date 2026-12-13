# simple-rtsp-server

可嵌入应用的 RTSP 1.0 服务器，支持 H.264/H.265、AAC/PCMA、TCP/UDP、鉴权、
RTCP 反馈，以及 Windows/select 和 Linux/epoll。

核心只管理服务器、已注册媒体流和客户端会话。`live_main`、`camera/sub` 等 URL
路径是流标识，不是文件名；没有媒体目录、文件查找或循环回放。
采集、编码、读取文件均由上层媒体生产者负责。

```sh
cmake -S . -B build/native -DCMAKE_BUILD_TYPE=Release \
  -DRTSP_LOGGER_LIBRARY=/绝对路径/liblogger.a
cmake --build build/native -j
```

Windows 增加 `-G "MinGW Makefiles"`，并使用匹配编译器及头文件的 logger 库。
只有可选的 `DEVICE_LIVE=ON` 设备采集示例需要 FFmpeg，核心不依赖 FFmpeg。

默认示例由应用读取原始码流，再发布到 `/live`：

```sh
./rtsp_server_live 0 ./mp4path/test.h264
./rtsp_server_live_av 0 ./mp4path/test.h264 ./mp4path/test.aac
```

`rtspStartServerAsync()` 在监听成功后返回，线程由库管理；`rtspStopServer()` 等待
工作线程退出并清理客户端。每个 TCP 客户端有独立、有上限的非阻塞发送队列，
积压超限只断开该客户端。

后台启动使用配置结构体，初始化宏会设置结构体大小、默认值并清零预留字段：

```c
RtspServerConfig config = RTSP_SERVER_CONFIG_INIT;
config.server_ip = "0.0.0.0";
config.server_port = 8554;
config.auth_enable = 0;
int result = rtspStartServerAsync(&config);
```

启用鉴权时设置 `user`、`password`。`reserved[8]` 保持为零；配置和字符串在调用
返回后即可释放。此前使用后台接口的调用方需要更新调用方式并重新编译。

文件回放选项、`rtspConfigSession` 和文件服务器程序已删除。升级时需重新编译库。
当前为进程内单服务器。使用 `RTSP_STREAM_CONFIG_INIT` 初始化配置，填写流路径、音视频轨道
和可选的播放回调，再调用 `rtspRegisterStream` 一次性发布媒体流。
媒体提交和统计查询使用 `rtspStream*` 接口。停止送帧后调用 `rtspUnregisterStream` 注销流。
升级时请同步更新调用方和依赖库。

详细约定见 [组件契约](docs/component_contract.md)，测试见 [gtest 说明](test/README.md)。
