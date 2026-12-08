# RTSP server regression tests

从 `simple-rtsp-server` 仓库根目录运行交互式菜单：

```sh
sh ./build/build.sh
```

选择 `4` 编译 GTest 测试程序，编译成功后可以选择立即执行；回到菜单后也可以选 `5`
再次运行。也可使用命令行直接编译并运行：

```sh
sh ./build/build.sh test
```

测试使用本机编译器，构建目录为 `build/test-build`。若只想手动单独编译，进入该目录后执行
`cmake --build . --target rtsp_server_test`，然后执行 `ctest --output-on-failure`。

The tests use GoogleTest and only the public library interface plus loopback
RTSP/TCP connections. They do not need a camera, MPP, ALSA, FFmpeg or a board.

```sh
cmake -S . -B build/tests -DBUILD_TESTING=ON \
  -DRTSP_LOGGER_LIBRARY=/absolute/path/to/liblogger.a
cmake --build build/tests --target rtsp_server_test -j
ctest --test-dir build/tests --output-on-failure
```

On Windows, select `-G "MinGW Makefiles"` and use a logger library built with
the same compiler and the bundled logger header's signature. The executable
and RTSP DLL are placed together. Keep the compiler's runtime DLLs on PATH.

The pinned `release-1.11.0` source archive is included in
`thirdparty/googletest`. When testing is enabled, CMake verifies its SHA256,
extracts it under the build directory and compiles it with the current toolchain.
This works offline and also supports the project's older MinGW compiler.
No installed GTest package is used. A library-only build does not extract it.

Coverage:

- occupied port reports failure immediately and permits a retry;
- null/truncated start configurations fail without preventing a subsequent start;
- extended configuration structures are accepted without reading their extra tail;
- a connected, idle handshake cannot keep stop waiting; repeated restarts work;
- a non-reading viewer cannot block frame submission or a healthy viewer;
- invalid and duplicate stream paths are rejected;
- TEARDOWN response is drained before the connection is closed.

The slow-viewer test sends 64 fragmented 128 KiB video frames. It verifies
frame completion on the healthy connection and removal of only the stalled
connection. CTest imposes a 30-second deadline to catch blocking regressions.

Host tests exercise Windows/select on the current development machine. Run
the same suite on Linux to validate epoll before deploying to RK3568; retain
the gateway's FFmpeg end-to-end benchmark for real media and board validation.
