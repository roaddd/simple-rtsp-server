/**
 * @file rtsp_server_handle.c
 * @brief RTSP 服务生命周期与公开接口实现。
 *
 * 管理监听、接入线程和握手线程；启动成功代表已监听，停止返回代表工作线程已回收。
 */
#include "rtsp_server_api.h"
#include "platform/rtsp_result.h"
#include "rtsp_stream.h"
#include "client/rtsp_client_handle.h"
#include "logger.h"
#include "net/socket_io.h"
#include "platform/mthread.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

/* 生命周期调用由宿主串行化；内部线程的创建、等待和回收统一由本文件负责。 */
typedef struct {
    mthread_t thread;       /* 接入线程创建并回收，停服时由宿主线程接手。 */
    int started;            /* 线程资源已创建，仍需要 join。 */
    atomic_int done;        /* 工作线程结束时发布，接入线程据此回收槽位。 */
    socket_t pending_fd;    /* 仍由握手端持有且允许停服中断的描述符。 */
    char peer_ip[RTSP_IPV4_TEXT_SIZE];
} HandshakeWorker;

static HandshakeWorker workers[RTSP_CLIENTS_PER_STREAM];
static mthread_mutex_t worker_lock;
static mthread_t accept_thread;
static int module_ready, accept_started;
static atomic_int running;
static socket_t listen_fd = INVALID_SOCKET;
static RtspHandshakeAuth server_auth;
/**
 * @brief 查询接入工作线程是否应当退出。
 * @note 使用原子状态跨线程读取，避免握手停留在无限阻塞读取中。
 */
int rtspServerStopping(void) { return !atomic_load(&running); }

/**
 * @brief 中断指定连接的读写。
 * @note 只发起传输关闭，不释放描述符；最终释放仍由连接当前所有者完成。
 */
static void shutdownSocket(socket_t fd) {
#ifdef _WIN32
    shutdown(fd, SD_BOTH);
#else
    shutdown(fd, SHUT_RDWR);
#endif
}

/**
 * @brief 运行握手并接管客户端，线程结束前归还所有未移交的套接字。
 * @param arg 握手线程槽位，在线程被回收前保持有效。
 * @return 线程退出时返回 NULL，槽位为空时记录错误并直接退出。
 * @note 先清除待中断描述符，再交给 IO 模块，防止停服误操作已被回收的描述符。
 */
static void *handshakeMain(void *arg) {
    if (arg == NULL) {
        LOG_ERROR("Failed to start RTSP handshake: worker context is null");
        return NULL;
    }
    HandshakeWorker *worker = (HandshakeWorker *)arg;
    RtspPendingClient client = {0};
    rtspTransportInit(&client.transport, worker->pending_fd, worker->peer_ip);
    int negotiated = rtspNegotiateClient(&client, &server_auth);

    /* 解除停服线程对描述符的引用，之后只有握手清理或播放客户端回收它。 */
    mthread_mutex_lock(&worker_lock);
    worker->pending_fd = INVALID_SOCKET;
    int stopping = rtspServerStopping();
    mthread_mutex_unlock(&worker_lock);

    if (negotiated == RTSP_RESULT_OK && !stopping) {
        int status = attachClient(&client);
        if (status != RTSP_RESULT_OK) {
            RtspResponse reply;
            rtspReplyStatus(&reply, client.play_cseq, status, NULL);
            if (reply.size == 0 ||
                sendWithTimeout(client.transport.control, reply.bytes, reply.size, 0) < 0) {
                LOG_WARN("Failed to reply after RTSP client attach failure fd=%llu CSeq=%d status=%d",
                         (unsigned long long)client.transport.control, client.play_cseq, status);
            }
        }
    }
    rtspTransportClose(&client.transport);
    atomic_store(&worker->done, 1);
    return NULL;
}

/** @brief 回收已完成的工作线程，返回下一个可用槽位。 */
static HandshakeWorker *findHandshakeSlot(void) {
    HandshakeWorker *available = NULL;
    for (size_t i = 0; i < RTSP_CLIENTS_PER_STREAM; ++i) {
        HandshakeWorker *worker = &workers[i];
        if (worker->started && atomic_load(&worker->done)) {
            mthread_join(worker->thread, NULL);
            worker->started = 0;
        }
        if (!worker->started && available == NULL) available = worker;
    }
    return available;
}

/** @brief 将新控制连接交给握手线程，创建失败时关闭连接。 */
static void launchHandshake(HandshakeWorker *worker, socket_t fd, const char *peer_ip) {
    if (setNonBlock(fd) < 0) {
        LOG_ERROR("Failed to set RTSP handshake socket to nonblocking mode fd=%llu error=%d",
                  (unsigned long long)fd, socketLastError());
        closeSocket(fd);
        return;
    }
    snprintf(worker->peer_ip, sizeof(worker->peer_ip), "%s", peer_ip);
    worker->pending_fd = fd;
    atomic_store(&worker->done, 0);
    int result = mthread_create(&worker->thread, NULL, handshakeMain, worker);
    if (result != 0) {
        LOG_ERROR("Failed to create RTSP handshake thread error=%d", result);
        worker->pending_fd = INVALID_SOCKET;
        closeSocket(fd);
        return;
    }
    worker->started = 1;
}

/**
 * @brief 接收新连接并管理有限数量的握手工作线程。
 * @note 循环回收已退出线程；没有空闲槽位时仅拒绝新连接。单次等待有上限，保证停止请求可被及时观察。
 */
static void *acceptMain(void *unused) {
    (void)unused;
    while (atomic_load(&running)) {
        HandshakeWorker *slot = findHandshakeSlot();
        char ip[RTSP_IPV4_TEXT_SIZE];
        int port;
        socket_t fd = acceptClient(listen_fd, ip, &port, 50);
        if (fd == INVALID_SOCKET) continue;
        if (!atomic_load(&running) || slot == NULL) {
            if (slot == NULL && atomic_load(&running)) {
                LOG_DEBUG("Rejected new RTSP control connection: handshake worker slots are full");
            }
            closeSocket(fd);
            continue;
        }
        launchHandshake(slot, fd, ip);
    }
    return NULL;
}
/**
 * @brief 初始化 RTSP 模块资源。
 * @note 重复初始化返回失败；仅在底层初始化成功后建立工作线程管理状态，尚不开始监听。
 */
int rtspModuleInit(void) {
    if (module_ready) {
        LOG_ERROR("RTSP module is already initialized");
        return RTSP_RESULT_ERROR;
    }
    if (rtspStreamsInit() < 0) return RTSP_RESULT_ERROR;
    int result = mthread_mutex_init(&worker_lock, NULL);
    if (result != 0) {
        LOG_ERROR("Failed to initialize RTSP handshake worker lock error=%d", result);
        rtspStreamsDestroy();
        return RTSP_RESULT_ERROR;
    }
    memset(workers, 0, sizeof(workers));
    module_ready = 1;
    return RTSP_RESULT_OK;
}
/**
 * @brief 停止接入并等待全部库工作线程退出。
 * @note 先等待接入线程停止修改工作槽位，再中断并等待握手，最后停止事件循环并清理客户端；保留注册流以便重新启动。
 */
void rtspStopServer(void) {
    if (!module_ready) return;
    atomic_store(&running, 0);
    /* 先等待接入线程，之后工作槽位不再被新增连接修改。 */
    if (accept_started) { mthread_join(accept_thread, NULL); accept_started = 0; }
    if (listen_fd != INVALID_SOCKET) { closeSocket(listen_fd); listen_fd = INVALID_SOCKET; }
    /* 中断握手读取后释放锁，再等待工作线程，避免与结束握手回调互相等待。 */
    mthread_mutex_lock(&worker_lock);
    for (int i = 0; i < RTSP_CLIENTS_PER_STREAM; ++i)
        if (workers[i].started && workers[i].pending_fd != INVALID_SOCKET)
            shutdownSocket(workers[i].pending_fd);
    mthread_mutex_unlock(&worker_lock);
    for (int i = 0; i < RTSP_CLIENTS_PER_STREAM; ++i) {
        if (workers[i].started) { mthread_join(workers[i].thread, NULL); workers[i].started = 0; }
    }
    rtspStreamsStopIo();
}
/**
 * @brief 停止服务器并销毁模块拥有的资源。
 * @note 停止后才能释放流、互斥锁和回调上下文；允许未启动或已停止状态下调用。
 */
void rtspModuleDel(void) {
    if (!module_ready) return;
    rtspStopServer();
    rtspStreamsDestroy();
    rtspSetRtcpReportCallback(NULL, NULL);
    mthread_mutex_destroy(&worker_lock);
    module_ready = 0;
}

/**
 * @brief 创建、绑定并监听 IPv4 套接字。
 * @param ip 服务绑定的 IPv4 地址。
 * @param port 监听端口。
 * @return 成功返回监听套接字，失败时记录阶段和系统错误码并回收套接字。
 */
static socket_t openListener(const char *ip, int port) {
    socket_t fd = createTcpSocket();
    if (fd == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }
    const char *stage;
    if (bindSocketAddr(fd, ip, port) < 0) {
        stage = "bind";
    } else if (serverListen(fd, 100) < 0) {
        stage = "listen";
    } else {
        return fd;
    }

    /* 在关闭描述符前读取错误码，避免清理操作覆盖最初的失败原因。 */
    int error = socketLastError();
    LOG_ERROR("Failed to set up RTSP listener stage=%s port=%d error=%d", stage, port, error);
    closeSocket(fd);
    return INVALID_SOCKET;
}

/**
 * @brief 启动库托管的后台 RTSP 服务。
 * @param config 使用默认宏初始化的启动配置，仅在本次调用内借用。
 * @return 全部监听及线程资源创建成功返回 0，配置或启动失败返回负值。
 * @note 成功返回前完成参数检查、绑定、监听和线程创建；失败关闭本次创建的资源，调用者可修正配置后重试。
 */
int rtspStartServerAsync(const RtspServerConfig *config) {
    if (!module_ready || accept_started) {
        LOG_ERROR("Failed to start RTSP server: %s", !module_ready ? "module is not initialized" : "server is already running");
        return RTSP_RESULT_ERROR;
    }
    /* 先校验指针和字节数，再读取配置字段；忽略未来版本追加的尾部字段。 */
    if (!config || config->struct_size < sizeof(*config)) {
        LOG_ERROR("Failed to start RTSP server: config is null or struct size is too small");
        return RTSP_RESULT_ERROR;
    }
    const char *ip = config->server_ip;
    int port = config->server_port;
    const char *user = config->user;
    const char *password = config->password;
    if (!ip || port <= 0 || port > 65535) {
        LOG_ERROR("Failed to start RTSP server: listen address is null or port is out of range port=%d", port);
        return RTSP_RESULT_ERROR;
    }
    if (!user || !password || strlen(user) >= sizeof(server_auth.user) ||
        strlen(password) >= sizeof(server_auth.password)) {
        LOG_ERROR("Failed to start RTSP server: authentication username or password is null or too long");
        return RTSP_RESULT_ERROR;
    }
    /* 绑定和监听在调用线程完成，防止把“线程创建成功”误当作“服务可用”。 */
    socket_t fd = openListener(ip, port);
    if (fd == INVALID_SOCKET) return RTSP_RESULT_ERROR;
    if (rtspStreamsStartIo() < 0) {
        closeSocket(fd);
        return RTSP_RESULT_ERROR;
    }
    /* 后台线程只使用库内副本，启动返回后不再引用调用方的配置和字符串。 */
    server_auth.enabled = config->auth_enable;
    strcpy(server_auth.user, user);
    strcpy(server_auth.password, password);
    listen_fd = fd;
    atomic_store(&running, 1);
    /* 工作线程启动失败时回滚监听和事件资源，保留修正配置后重试的能力。 */
    int result = mthread_create(&accept_thread, NULL, acceptMain, NULL);
    if (result != 0) {
        LOG_ERROR("Failed to create RTSP accept thread error=%d", result);
        atomic_store(&running, 0);
        closeSocket(fd);
        listen_fd = INVALID_SOCKET;
        rtspStreamsStopIo();
        return RTSP_RESULT_ERROR;
    }
    accept_started = 1;
    return RTSP_RESULT_OK;
}

/**
 * @brief 提供旧版阻塞启动入口。
 * @note 实际启动交给托管接口；本函数仅等待停止标记。调用方仍须等待自己创建的包装线程退出后再销毁或重启模块。
 */
int rtspStartServer(int auth, const char *ip, int port, const char *user, const char *password) {
    /* 保持旧版阻塞接口的调用方式，统一转换为结构体配置进入实际启动流程。 */
    RtspServerConfig config = RTSP_SERVER_CONFIG_INIT;
    config.server_ip = ip;
    config.server_port = port;
    config.auth_enable = auth;
    config.user = user;
    config.password = password;
    int result = rtspStartServerAsync(&config);
    if (result < 0) return result;
    while (atomic_load(&running)) m_sleep(10);
    return RTSP_RESULT_OK;
}

/**
 * @brief 将配置完整的流发布到已初始化的模块。
 * @param config 待注册的媒体流配置。
 * @return 注册完成的流句柄。模块未初始化或注册失败时返回 NULL。
 */
RtspStream *rtspRegisterStream(const RtspStreamConfig *config) {
    if (!module_ready) {
        LOG_ERROR("Failed to register RTSP stream: module is not initialized");
        return NULL;
    }
    return registerStream(config);
}

/**
 * @brief 注销媒体流并等待在途 PLAY 回调退出。
 * @param stream 注册接口返回的流句柄。
 * @note 调用前应停止向该流提交媒体，且不得从库回调内调用。
 */
void rtspUnregisterStream(RtspStream *stream) { deleteStream(stream); }
/**
 * @brief 设置指定流的视频发送节奏参数。
 * @note 当前打包器保留统计但暂停等待逻辑，不能在媒体提交线程中恢复阻塞休眠。
 */
int rtspStreamSetVideoPacer(RtspStream *stream, RtspVideoPacerMode mode, int rate) {
    return setVideoPacer(stream, mode, rate);
}
/**
 * @brief 读取指定流的客户端发送节奏统计快照。
 * @note 快照复制由内部流锁保护，不向调用者暴露客户端内部指针。
 */
int rtspStreamGetVideoPacerStats(RtspStream *stream, RtspVideoPacerStats *stats) {
    return getVideoPacerStats(stream, stats);
}
/**
 * @brief 提交一帧完整编码视频。
 * @note 返回前完成打包及发送队列复制，不持有上层帧缓冲；返回成功不代表远端已收到。
 */
int rtspStreamSendVideoFrame(RtspStream *stream, const RtspMediaFrame *frame) { return sendVideoFrame(stream, frame); }
/**
 * @brief 提交一帧编码音频。
 * @note 音频与同连接控制消息共用有界字节队列，防止 TCP 交织内容被不同写入路径打乱。
 */
int rtspStreamSendAudioFrame(RtspStream *stream, const RtspMediaFrame *frame) { return sendAudioFrame(stream, frame); }
/**
 * @brief 查询注册流当前的客户端数量。
 * @note 统计读取由内部流锁保护；传入空句柄时返回错误。
 */
int rtspStreamGetClientCount(RtspStream *stream) { return getStreamClientCount(stream); }
