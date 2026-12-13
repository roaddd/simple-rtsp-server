/**
 * @file play_notification_test.cpp
 * @brief 通过真实 RTSP 控制请求验证按流的播放通知及其生命周期。
 */
#include "rtsp_test_fixture.h"
#include <atomic>
#include <pthread.h>

namespace rtsp_test {
namespace {

/** @brief 保存跨握手线程读写的回调观测值。 */
struct PlayObservation {
    std::atomic<int> calls{0};
    std::atomic<int> client_count{0};
    std::atomic<RtspStream *> stream{nullptr};
};

/** @brief 在回调中查询流，验证客户端已正式加入，回调可以查询流状态。 */
void observePlay(RtspStream *stream, void *userdata) {
    auto &observation = *static_cast<PlayObservation *>(userdata);
    observation.stream.store(stream);
    observation.client_count.store(rtspStreamGetClientCount(stream));
    observation.calls.fetch_add(1);
}

const char tcp_transport[] = "RTP/AVP/TCP;unicast;interleaved=0-1";

/**
 * @brief 用独立回环连接同步测试线程和阻塞中的 PLAY 回调。
 * @details 回调写入 'p' 表示已经进入，测试线程写回 'r' 允许它完成。
 *          completed 只在回调收到 'r' 后置位。
 */
struct PlayGate {
    SocketFd fd = invalid_socket;
    std::atomic<int> completed{0};
};

/** @brief 通知测试线程已进入回调，然后等待它允许回调返回。 */
void observeBlockedPlay(RtspStream *, void *userdata) {
    auto &gate = *static_cast<PlayGate *>(userdata);
    char byte;
    if (send(gate.fd, "p", 1, 0) == 1 &&
        waitReadable(gate.fd, std::chrono::seconds(2)) > 0 &&
        recv(gate.fd, &byte, 1, 0) == 1 && byte == 'r') {
        gate.completed.store(1);
    }
}

/** @brief 删除媒体流，返回前应等待该流的回调退出。 */
void *deleteStream(void *opaque_stream) {
    rtspUnregisterStream(static_cast<RtspStream *>(opaque_stream));
    return nullptr;
}

/** @brief 停服先回收服务，再释放保存回调上下文的夹具字段。 */
class RtspPlayNotification : public RtspTest {
protected:
    /** @brief 先等待所有回调，再关闭测试套接字和网络环境。 */
    void TearDown() override {
        rtspStopServer();
        gate_writer.reset();
        RtspTest::TearDown();
    }

    PlayObservation main_stream;
    PlayObservation sub_stream;
    PlayGate play_gate;
    Socket gate_writer;
};

/**
 * @brief 验证首次成功 PLAY 只通知被播放的流一次。
 * @details 注册 main 和 sub，只在 sub 上播放。未经 SETUP 的 PLAY 应返回 455，
 *          单独 SETUP 的通知计数应为 0，同一连接的两次 PLAY 均返回 200，
 *          停服收齐在途回调后，main 的计数为 0、sub 的计数为 1。
 */
TEST_F(RtspPlayNotification, NotifiesOnlyThePlayingStreamOncePerViewer) {
    auto main = registerVideoStream("main", observePlay, &main_stream);
    auto sub = registerVideoStream("sub", observePlay, &sub_stream);
    ASSERT_NE(nullptr, main);
    ASSERT_NE(nullptr, sub);
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/sub";

    auto unconfigured = connectToLoopback(port);
    ASSERT_TRUE(unconfigured.valid());
    EXPECT_EQ(0U, sessionRequest(unconfigured.get(), url, "", "PLAY", 1).find("RTSP/1.0 455 "));
    auto client = connectToLoopback(port);
    ASSERT_TRUE(client.valid());
    auto session = setupVideo(client.get(), url, tcp_transport);
    ASSERT_FALSE(session.empty());
    EXPECT_EQ(0, sub_stream.calls.load());

    ASSERT_EQ(0U, sessionRequest(client.get(), url, session, "PLAY", 2).find("RTSP/1.0 200 OK\r\n"));
    ASSERT_EQ(0U, sessionRequest(client.get(), url, session, "PLAY", 3).find("RTSP/1.0 200 OK\r\n"));
    // 停服等待握手线程和回调退出，再检查通知对应的流句柄及回调读到的观看数。
    rtspStopServer();
    EXPECT_EQ(0, main_stream.calls.load());
    EXPECT_EQ(1, sub_stream.calls.load());
    EXPECT_EQ(1, sub_stream.client_count.load());
    EXPECT_EQ(sub, sub_stream.stream.load());
}

/**
 * @brief 验证按流绑定的回调在停服后保留，并随流注销清除。
 * @details 前两轮重启复用同一流及原上下文。第三轮注销旧流，以相同路径和新上下文注册。
 *          每轮 PLAY 后等待服务停止，再检查旧回调累计两次、新回调累计一次。
 */
TEST_F(RtspPlayNotification, RetainsTheCallbackOnRestartAndReleasesItOnDeletion) {
    auto stream = registerVideoStream("live", observePlay, &main_stream);
    ASSERT_NE(nullptr, stream);
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";

    for (int iteration = 0; iteration < 3; ++iteration) {
        SCOPED_TRACE(iteration);
        if (iteration == 2) {
            rtspUnregisterStream(stream);
            stream = registerVideoStream("live", observePlay, &sub_stream);
            ASSERT_NE(nullptr, stream);
        }
        ASSERT_EQ(0, startServer(port));
        auto client = connectToLoopback(port);
        ASSERT_TRUE(client.valid());
        auto session = setupVideo(client.get(), url, tcp_transport);
        ASSERT_FALSE(session.empty());
        ASSERT_EQ(0U, sessionRequest(client.get(), url, session, "PLAY", 2).find("RTSP/1.0 200 OK\r\n"));
        ASSERT_EQ(0U, sessionRequest(client.get(), url, session, "OPTIONS", 3).find("RTSP/1.0 200 OK\r\n"));
        rtspStopServer();
        EXPECT_EQ(iteration < 2 ? iteration + 1 : 2, main_stream.calls.load());
        EXPECT_EQ(iteration == 2 ? 1 : 0, sub_stream.calls.load());
    }
}

/**
 * @brief 验证注销流会等待已经进入的 PLAY 回调，再关闭观看连接。
 * @details 先用独立回环连接确认回调已经发出 'p'，让回调等待 'r'。
 *          此时启动注销线程，观察 RTSP 连接在 150 ms 窗口内保持打开。
 *          发送 'r' 后等待注销退出，并确认回调完成且 RTSP 连接读到 EOF。
 */
TEST_F(RtspPlayNotification, StreamDeletionWaitsForAnInFlightCallback) {
    int gate_port = 0;
    auto gate_listener = listenOnUnusedPort(gate_port);
    ASSERT_TRUE(gate_listener.valid());
    auto gate_reader = connectToLoopback(gate_port);
    ASSERT_TRUE(gate_reader.valid());
    gate_writer.reset(accept(gate_listener.get(), nullptr, nullptr));
    ASSERT_TRUE(gate_writer.valid());
    play_gate.fd = gate_writer.get();

    auto stream = registerVideoStream("live", observeBlockedPlay, &play_gate);
    ASSERT_NE(nullptr, stream);
    int port = findUnusedPort();
    ASSERT_GT(port, 0);
    ASSERT_EQ(0, startServer(port));
    auto client = connectToLoopback(port);
    ASSERT_TRUE(client.valid());
    auto url = "rtsp://127.0.0.1:" + std::to_string(port) + "/live";
    auto session = setupVideo(client.get(), url, tcp_transport);
    ASSERT_FALSE(session.empty());
    ASSERT_EQ(0U, sessionRequest(client.get(), url, session, "PLAY", 2).find("RTSP/1.0 200 OK\r\n"));
    ASSERT_GT(waitReadable(gate_reader.get(), std::chrono::seconds(2)), 0);
    char byte;
    ASSERT_EQ(1, recv(gate_reader.get(), &byte, 1, 0));
    ASSERT_EQ('p', byte);

    pthread_t deleter;
    ASSERT_EQ(0, pthread_create(&deleter, nullptr, deleteStream, stream));
    // 先记录控制连接是否提前关闭，再放行回调和等待注销线程，确保失败路径也能收尾。
    int early_close = waitReadable(client.get(), std::chrono::milliseconds(150));
    int released = send(gate_reader.get(), "r", 1, 0);
    int joined = pthread_join(deleter, nullptr);
    EXPECT_EQ(0, early_close);
    EXPECT_EQ(1, released);
    ASSERT_EQ(0, joined);
    EXPECT_EQ(1, play_gate.completed.load());
    ASSERT_GT(waitReadable(client.get(), std::chrono::seconds(2)), 0);
    EXPECT_EQ(0, recv(client.get(), &byte, 1, 0));
}

}  // namespace
}  // namespace rtsp_test
