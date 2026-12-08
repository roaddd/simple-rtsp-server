# RTSP component contract

The server core publishes encoded media supplied by its host. It does not
open media files, enumerate directories, loop playback, capture or encode.

## Model

- Server: the process-local listener, accept workers and IO loop.
- Stream: an explicitly registered URL path and its media tracks.
- Client session: one viewer's RTSP state, transport and RTP/RTCP state.

`rtspAddSession` is retained as the legacy public name for stream registration.
Internally the model is `rtsp_stream` with `stream_path`. A path has no filesystem
meaning. There is no directory prefix or file fallback. Duplicate paths fail,
so a returned stream handle has one owner.

This milestone still supports one server per process. Explicit server handles,
per-stream callbacks and PLAY/keyframe events are subsequent interface work;
the global receiver-report callback and gateway-side IDR polling remain for now.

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
2. Register streams and configure their tracks before exposing them to clients.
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

## Sending and backpressure

Encoded video is submitted as a complete access unit with a microsecond PTS.
The library packetizes it. It does not retain the caller's buffer after the
submit call returns. Success means acceptance, not receipt by every viewer.
Individual network failures do not fail the whole stream.

Each active TCP connection has a bounded 4 MiB byte outbox, shared by its RTSP
responses and interleaved RTP/RTCP. Queued data is copied. The IO loop performs
nonblocking writes, retains short-write offsets, and flushes at most 256 KiB
per connection per iteration. Kernel send buffering is requested at 64 KiB.
No socket readiness wait or pacing sleep occurs in the live frame submission
path. UDP media sockets are also nonblocking.

On TCP outbox overflow or fatal write error, only that client is disconnected.
The event loop also polls failed outboxes, so cleanup does not depend on the
stalled socket becoming writable again. TEARDOWN replies are drained before
normal close. The old fixed-size per-client media frame rings are removed.

Pacing waits remain disabled in the existing packetizers. Restoring pacing
requires scheduling due packets in the IO loop, not adding sleeps to submit.

## Gateway integration

The gateway uses the managed asynchronous entry point. It still chooses when
to create/remove outputs and owns the main/sub server sharing policy; it no
longer owns a server thread or interprets a library filesystem prefix.

Gateway CMake uses `RTSP_SERVER_SOURCE_DIR` (default: sibling
`simple-rtsp-server`) to build the matching library. An empty value selects an
externally rebuilt library. The old bundled `.so` does not provide the new
entry point and must not be used with the updated header/adapter.

`rtspConfigSession`, the file-server build option, FFmpeg file reader and file
server executable are removed. Existing live examples are media producers;
their explicit file reading stays outside the core.
