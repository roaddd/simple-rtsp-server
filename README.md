[中文](./README_CN.md)

# simple-rtsp-server

An embeddable RTSP 1.0 server for host-supplied H.264/H.265 video and AAC/PCMA
audio, with RTP over TCP/UDP, authentication, RTCP feedback and Windows/select
or Linux/epoll IO.

The core manages registered streams and client sessions. RTSP URL paths are
stream identifiers, with no filesystem lookup or file-playback mode. Capture,
encoding and media-file reading belong to the producer application.

```sh
cmake -S . -B build/native -DCMAKE_BUILD_TYPE=Release \
  -DRTSP_LOGGER_LIBRARY=/absolute/path/to/liblogger.a
cmake --build build/native -j
```

On Windows use `-G "MinGW Makefiles"` and a matching Windows logger library.
The optional `DEVICE_LIVE=ON` producer example requires FFmpeg; the server core
and default live examples do not.

Live producer examples publish `/live`:

```sh
./rtsp_server_live 0 ./mp4path/test.h264
./rtsp_server_live_av 0 ./mp4path/test.h264 ./mp4path/test.aac
```

The library owns server threads. `rtspStartServerAsync()` confirms successful
listening before returning; `rtspStopServer()` joins workers and clears clients.
TCP clients have bounded nonblocking outboxes. A stalled client's overflow
disconnects only that client.

See the [component contract](docs/component_contract.md) for ownership,
threading, migration and current singleton limitations, and the
[GoogleTest instructions](test/README.md) for regression tests.

The former file-server configuration and `rtspConfigSession` API were removed.
Rebuild the library when updating an existing integration.
Use `RTSP_STREAM_CONFIG_INIT` to initialize the path, tracks and optional callback,
then register the complete configuration with `rtspRegisterStream`.
Submit frames and query statistics with the `rtspStream*` functions. Call
`rtspUnregisterStream` once the producer has stopped.
Update callers and the shared library together.

MD5 implementation: https://github.com/talent518/md5
