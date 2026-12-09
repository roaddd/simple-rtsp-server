/**
 * @file rtsp_server_handle.c
 * @brief RTSP 服务生命周期与公开接口实现。
 *
 * 管理监听、接入线程和握手线程；启动成功代表已监听，停止返回代表工作线程已回收。
 */
#include "rtsp_server_handle.h"
#include <stdatomic.h>

/* 生命周期调用由宿主串行化；内部线程的创建、等待和回收统一由本文件负责。 */
typedef struct {
    mthread_t thread;
    int started;
    atomic_int done;
    struct thd_arg_st *arg;
    socket_t pending_fd;
} HandshakeWorker;
static HandshakeWorker workers[CLIENTMAX];
static mthread_mutex_t worker_lock;
static mthread_t accept_thread;
static int module_ready, accept_started;
static atomic_int running;
static socket_t listen_fd = INVALID_SOCKET;
static int server_auth;
static char server_user[30], server_password[30];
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
 * @brief 结束握手对套接字的所有权。
 * @note 在工作线程锁内先解除待回收描述符，再根据 transferred 决定关闭或移交，防止停止过程误操作复用的描述符。
 */
static void finishHandshake(struct thd_arg_st *arg, int transferred) {
    mthread_mutex_lock(&worker_lock);
    HandshakeWorker *worker = (HandshakeWorker *)arg->owner;
    worker->pending_fd = INVALID_SOCKET;
    if (!transferred) closeSocket(arg->client_sock_fd);
    mthread_mutex_unlock(&worker_lock);
}
/**
 * @brief 运行一次客户端握手并回收参数。
 * @note 握手结束后以原子标记通知接入线程；线程句柄保持可等待状态，不进行分离。
 */
static void *handshakeMain(void *arg) {
    HandshakeWorker *worker = (HandshakeWorker *)arg;
    doClientThd(worker->arg);
    free(worker->arg);
    worker->arg = NULL;
    atomic_store(&worker->done, 1);
    return NULL;
}
/**
 * @brief 接收新连接并管理有限数量的握手工作线程。
 * @note 循环回收已退出线程；没有空闲槽位时仅拒绝新连接。单次等待有上限，保证停止请求可被及时观察。
 */
static void *acceptMain(void *unused) {
    (void)unused;
    while (atomic_load(&running)) {
        int slot = -1;
        for (int i = 0; i < CLIENTMAX; ++i) {
            if (workers[i].started && atomic_load(&workers[i].done)) {
                mthread_join(workers[i].thread, NULL);
                workers[i].started = 0;
            }
            if (!workers[i].started && slot < 0) slot = i;
        }
        char ip[40];
        int port;
        socket_t fd = acceptClient(listen_fd, ip, &port, 50);
        if (fd == INVALID_SOCKET) continue;
        if (!atomic_load(&running) || slot < 0) { closeSocket(fd); continue; }
        setNonBlock(fd);
        struct thd_arg_st *arg = calloc(1, sizeof(*arg));
        if (!arg) { closeSocket(fd); continue; }
        snprintf(arg->client_ip, sizeof(arg->client_ip), "%s", ip);
        snprintf(arg->user_name, sizeof(arg->user_name), "%s", server_user);
        snprintf(arg->password, sizeof(arg->password), "%s", server_password);
        arg->auth = server_auth;
        arg->client_port = port;
        arg->client_sock_fd = fd;
        arg->owner = &workers[slot];
        arg->finish = finishHandshake;
        workers[slot].arg = arg;
        workers[slot].pending_fd = fd;
        atomic_store(&workers[slot].done, 0);
        if (mthread_create(&workers[slot].thread, NULL, handshakeMain, &workers[slot]) != 0) {
            closeSocket(fd); free(arg);
            workers[slot].arg = NULL;
            workers[slot].pending_fd = INVALID_SOCKET;
        } else workers[slot].started = 1;
    }
    return NULL;
}
/**
 * @brief 初始化 RTSP 模块资源。
 * @note 重复初始化返回失败；仅在底层初始化成功后建立工作线程管理状态，尚不开始监听。
 */
int rtspModuleInit(void) {
    if (module_ready) return -1;
    if (moduleInit() < 0) return -1;
    mthread_mutex_init(&worker_lock, NULL);
    memset(workers, 0, sizeof(workers));
    module_ready = 1;
    return 0;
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
    for (int i = 0; i < CLIENTMAX; ++i)
        if (workers[i].started && workers[i].pending_fd != INVALID_SOCKET)
            shutdownSocket(workers[i].pending_fd);
    mthread_mutex_unlock(&worker_lock);
    for (int i = 0; i < CLIENTMAX; ++i) {
        if (workers[i].started) { mthread_join(workers[i].thread, NULL); workers[i].started = 0; }
    }
    stopSessionIo();
}
/**
 * @brief 停止服务器并销毁模块拥有的资源。
 * @note 停止后才能释放流、互斥锁和回调上下文；允许未启动或已停止状态下调用。
 */
void rtspModuleDel(void) {
    if (!module_ready) return;
    rtspStopServer();
    moduleDel();
    rtspSetRtcpReportCallback(NULL, NULL);
    mthread_mutex_destroy(&worker_lock);
    module_ready = 0;
}
/**
 * @brief 启动库托管的后台 RTSP 服务。
 * @param config 使用默认宏初始化的启动配置，仅在本次调用内借用。
 * @return 全部监听及线程资源创建成功返回 0，配置或启动失败返回负值。
 * @note 成功返回前完成参数检查、绑定、监听和线程创建；失败关闭本次创建的资源，调用者可修正配置后重试。
 */
int rtspStartServerAsync(const RtspServerConfig *config) {
    /* 先校验指针和字节数，再读取配置字段；忽略未来版本追加的尾部字段。 */
    if (!module_ready || accept_started || !config || config->struct_size < sizeof(*config)) return -1;
    const char *ip = config->server_ip;
    int port = config->server_port;
    const char *user = config->user;
    const char *password = config->password;
    if (!ip || port <= 0 || port > 65535 ||
        !user || !password || strlen(user) >= sizeof(server_user) ||
        strlen(password) >= sizeof(server_password)) return -1;
    socket_t fd = createTcpSocket();
    if (fd == INVALID_SOCKET) return -1;
    /* 绑定和监听在调用线程完成，防止把“线程创建成功”误当作“服务可用”。 */
    if (bindSocketAddr(fd, ip, port) < 0 || serverListen(fd, 100) < 0) {
        closeSocket(fd); return -1;
    }
    if (startSessionIo() < 0) { closeSocket(fd); return -1; }
    /* 后台线程只使用库内副本，启动返回后不再引用调用方的配置和字符串。 */
    server_auth = config->auth_enable;
    strcpy(server_user, user); strcpy(server_password, password);
    listen_fd = fd;
    atomic_store(&running, 1);
    /* 工作线程启动失败时回滚监听和事件资源，保留修正配置后重试的能力。 */
    if (mthread_create(&accept_thread, NULL, acceptMain, NULL) != 0) {
        atomic_store(&running, 0);
        closeSocket(fd); listen_fd = INVALID_SOCKET;
        stopSessionIo(); return -1;
    }
    accept_started = 1;
    return 0;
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
    return 0;
}

/** @brief 注册一条供客户端访问的媒体流路径。 */
RtspStream *rtspAddStream(const char *stream_path) {
    return rtspAddStreamWithPlayCallback(stream_path, NULL, NULL);
}

/** @brief 将新流和播放回调一起发布到注册表，供握手线程查找。 */
RtspStream *rtspAddStreamWithPlayCallback(const char *stream_path, RtspStreamPlayCallback callback, void *userdata) {
    return registerStream(stream_path, callback, userdata);
}
/**
 * @brief 删除媒体流并清理其客户端。
 * @note 调用方须先停止向该流提交媒体，不得在库回调内删除流。
 */
void rtspDelStream(RtspStream *stream) { deleteStream(stream); }
/**
 * @brief 为注册流设置视频轨道类型。
 * @note 由内部流模型保存配置，应在向客户端公开该流之前完成设置。
 */
int rtspStreamAddVideo(RtspStream *stream, enum VIDEO_e type) { return addVideo(stream, type); }
/**
 * @brief 为注册流设置音频轨道描述。
 * @note profile、采样率和声道数用于 SDP 与 RTP 时间戳换算。
 */
int rtspStreamAddAudio(RtspStream *stream, enum AUDIO_e type, int profile, int rate, int channels) {
    return addAudio(stream, type, profile, rate, channels);
}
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
