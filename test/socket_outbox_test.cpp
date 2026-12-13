/**
 * @file socket_outbox_test.cpp
 * @brief 通过真实本机 TCP 套接字验证发送队列的字节顺序和积压隔离。
 */
#include "test_socket.h"
#include "net/socket_outbox.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <string>
#include <utility>

namespace rtsp_test {
namespace {

/** @brief 保存测试连接及其可写关注状态转换记录。 */
struct TcpPair {
    Socket writer;
    Socket reader;
    std::string write_interest;
};

/** @brief 记录空队列和非空队列之间的事件关注变化。 */
int recordWriteInterest(void *owner, int enabled) {
    auto *pair = static_cast<TcpPair *>(owner);
    pair->write_interest += enabled ? '+' : '-';
    return 0;
}

/** @brief 隔离发送队列模块的生命周期，测试期间不启动 RTSP 或 IO 线程。 */
class SocketOutboxTest : public testing::Test {
protected:
    /** @brief 初始化测试所需的网络环境和发送队列。 */
    void SetUp() override {
#ifdef _WIN32
        WSADATA data;
        ASSERT_EQ(0, WSAStartup(MAKEWORD(2, 2), &data));
        winsock_ready_ = true;
#endif
        ASSERT_EQ(0, socketOutboxInit());
        outbox_ready_ = true;
    }

    /** @brief 先删除队列，再关闭套接字并释放平台网络环境。 */
    void TearDown() override {
        if (outbox_ready_) {
            socketOutboxDestroy();
        }
        first.writer.reset();
        first.reader.reset();
        second.writer.reset();
        second.reader.reset();
#ifdef _WIN32
        if (winsock_ready_) {
            WSACleanup();
        }
#endif
    }

    /** @brief 建立回环连接，将服务端套接字注册到发送队列并关联通知标识。 */
    void attachPair(TcpPair &pair) {
        int port = 0;
        auto listener = listenOnUnusedPort(port);
        ASSERT_TRUE(listener.valid());
        auto reader = connectToLoopback(port);
        ASSERT_TRUE(reader.valid());
        pair.writer.reset(accept(listener.get(), nullptr, nullptr));
        ASSERT_TRUE(pair.writer.valid());
        pair.reader = std::move(reader);
        ASSERT_EQ(0, socketOutboxAttach(pair.writer.get()));
        socketOutboxSetOwner(pair.writer.get(), &pair, recordWriteInterest);
    }

    TcpPair first;
    TcpPair second;

private:
    bool outbox_ready_ = false;
#ifdef _WIN32
    bool winsock_ready_ = false;
#endif
};

/**
 * @brief 验证短写续发、FIFO 顺序、入队复制及排空后关闭通知。
 * @details 用较小的系统发送缓冲写入 [512 KiB 字节模式][尾部字符串]。
 *          入队后覆写原输入，期望接收端仍逐字节收到原始顺序。逐轮驱动刷写，
 *          首轮仍有数据时保留可写关注，全部排空后只返回一次关闭通知。
 */
TEST_F(SocketOutboxTest, ResumesPartialWritesInOrderWithCopiedData) {
    ASSERT_NO_FATAL_FAILURE(attachPair(first));
    auto writer = first.writer.get();
    auto reader = first.reader.get();
    int buffer_size = 4096;
    ASSERT_EQ(0, setsockopt(writer, SOL_SOCKET, SO_SNDBUF,
                           reinterpret_cast<const char *>(&buffer_size), sizeof(buffer_size)));

    // 第一段超过单轮发送预算，使用变化的字节值区分不同发送偏移。
    std::string original(512 * 1024, '\0');
    for (size_t i = 0; i < original.size(); ++i) {
        original[i] = static_cast<char>((i * 31 + i / 251) & 0xff);
    }
    const std::string tail = "next queued chunk";
    std::string expected = original + tail;
    int handled = 0;
    ASSERT_EQ(static_cast<int>(original.size()), socketOutboxSend(writer, original.data(), original.size(), &handled));
    ASSERT_EQ(1, handled);
    ASSERT_EQ(static_cast<int>(tail.size()), socketOutboxSend(writer, tail.data(), tail.size(), &handled));
    std::fill(original.begin(), original.end(), 'x');

    // 首轮发送后仍有数据等待，只有整条队列排空时才应通知事件层关闭。
    socketOutboxCloseAfterDrain(writer);
    int flush_result = socketOutboxFlush(writer);
    ASSERT_EQ(0, flush_result);
    EXPECT_EQ("+", first.write_interest);
    EXPECT_EQ(nullptr, socketOutboxNextFailed());

    std::string received;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (received.size() < expected.size()) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "已收到字节 " << received.size();
        int ready = waitReadable(reader, std::chrono::milliseconds(20));
        ASSERT_GE(ready, 0);
        if (ready > 0) {
            char bytes[32768];
            int count = recv(reader, bytes, sizeof(bytes), 0);
            ASSERT_GT(count, 0);
            received.append(bytes, static_cast<size_t>(count));
        }
        if (flush_result == 0) {
            flush_result = socketOutboxFlush(writer);
        }
    }

    // 长度相等后再逐字节比较，定位短写续发时第一个遗漏、重复或错序的位置。
    ASSERT_EQ(expected.size(), received.size());
    auto mismatch = std::mismatch(expected.begin(), expected.end(), received.begin());
    EXPECT_EQ(expected.size(), static_cast<size_t>(mismatch.first - expected.begin()))
        << "首个不一致的字节偏移";
    EXPECT_EQ(-1, flush_result);
    EXPECT_EQ(&first, socketOutboxNextFailed());
    EXPECT_EQ(nullptr, socketOutboxNextFailed());
}

/**
 * @brief 验证积压上限与关闭通知的作用范围为单条连接。
 * @details 第一条连接在刷写前入队整整 4 MiB，追加 1 字节必须失败并中断该连接。
 *          第二条连接随后仍可刷写和读回已排入的 'h'。
 */
TEST_F(SocketOutboxTest, OverflowClosesOnlyTheConnectionThatReachedItsLimit) {
    ASSERT_NO_FATAL_FAILURE(attachPair(first));
    ASSERT_NO_FATAL_FAILURE(attachPair(second));

    // 不刷新第一条连接，精确验证公开组件契约约定的 4 MiB 上限。
    const std::string backlog(4 * 1024 * 1024, 'q');
    int handled = 0;
    ASSERT_EQ(static_cast<int>(backlog.size()),
              socketOutboxSend(first.writer.get(), backlog.data(), backlog.size(), &handled));
    ASSERT_EQ(1, handled);
    EXPECT_EQ(nullptr, socketOutboxNextFailed());

    // 第一条队列已满，第二条连接仍可独立入队。
    ASSERT_EQ(1, socketOutboxSend(second.writer.get(), "h", 1, &handled));
    ASSERT_EQ(1, handled);
    EXPECT_EQ(-1, socketOutboxSend(first.writer.get(), "!", 1, &handled));
    EXPECT_EQ(1, handled);
    EXPECT_EQ(&first, socketOutboxNextFailed());
    EXPECT_EQ(nullptr, socketOutboxNextFailed());
    ASSERT_GT(waitReadable(first.reader.get(), std::chrono::seconds(2)), 0);
    char byte = '\0';
    EXPECT_LE(recv(first.reader.get(), &byte, 1, 0), 0);

    // 积压连接失败后，第二条连接已排队的数据仍可发送。
    ASSERT_EQ(0, socketOutboxFlush(second.writer.get()));
    ASSERT_GT(waitReadable(second.reader.get(), std::chrono::seconds(2)), 0);
    ASSERT_EQ(1, recv(second.reader.get(), &byte, 1, 0));
    EXPECT_EQ('h', byte);
}

/**
 * @brief 验证可写关注只在队列跨越空和非空边界时变更。
 * @details '+' 表示启用关注，'-' 表示取消。空队列无记录，两次连续入队只产生一个 '+'。
 *          排空及再次刷写空队列只追加一个 '-'。再次入队并排空后，完整序列为 '+-+-'。
 */
TEST_F(SocketOutboxTest, SubscribesToWritableOnlyWhileDataIsPending) {
    ASSERT_NO_FATAL_FAILURE(attachPair(first));
    auto writer = first.writer.get();
    int handled = 0;
    EXPECT_TRUE(first.write_interest.empty());
    ASSERT_EQ(1, socketOutboxSend(writer, "a", 1, &handled));
    ASSERT_EQ(1, socketOutboxSend(writer, "b", 1, &handled));
    EXPECT_EQ("+", first.write_interest);
    ASSERT_EQ(0, socketOutboxFlush(writer));
    ASSERT_EQ(0, socketOutboxFlush(writer));
    EXPECT_EQ("+-", first.write_interest);
    ASSERT_EQ(1, socketOutboxSend(writer, "c", 1, &handled));
    ASSERT_EQ(0, socketOutboxFlush(writer));
    EXPECT_EQ("+-+-", first.write_interest);
}

}  // namespace
}  // namespace rtsp_test
