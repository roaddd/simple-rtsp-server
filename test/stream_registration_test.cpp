/**
 * @file stream_registration_test.cpp
 * @brief 验证媒体流路径规则和注册后的删除行为。
 */
#include "rtsp_test_fixture.h"

namespace rtsp_test {
namespace {

using RtspStreamRegistration = RtspTest;

/**
 * @brief 验证注册表校验路径并在注销后释放路径占用。
 * @details 空路径、带前导斜杠或含 CRLF 的路径应返回空句柄。合法路径 camera/main
 *          首次注册成功，重复注册失败。注销首次注册的流后，可再次注册该路径。
 */
TEST_F(RtspStreamRegistration, RejectsInvalidAndDuplicatePathsAndAllowsReuse) {
    EXPECT_EQ(nullptr, registerVideoStream(""));
    EXPECT_EQ(nullptr, registerVideoStream("/live"));
    EXPECT_EQ(nullptr, registerVideoStream("live\r\nInjected: header"));

    auto stream = registerVideoStream("camera/main");
    ASSERT_NE(nullptr, stream);
    EXPECT_EQ(nullptr, registerVideoStream("camera/main"));
    rtspUnregisterStream(stream);
    EXPECT_NE(nullptr, registerVideoStream("camera/main"));
}

/**
 * @brief 验证注册配置校验失败时不占用流路径。
 * @details 依次检查无轨道、PCMA 缺少采样率和声道、结构体大小为 0 三种失败。
 *          音频参数和结构体大小均正确后，同一个 audio 路径应可注册。
 */
TEST_F(RtspStreamRegistration, InvalidTrackConfigurationDoesNotReservePath) {
    RtspStreamConfig config = RTSP_STREAM_CONFIG_INIT;
    config.stream_path = "audio";
    EXPECT_EQ(nullptr, rtspRegisterStream(&config));

    config.audio.codec = AUDIO_PCMA;
    EXPECT_EQ(nullptr, rtspRegisterStream(&config));
    config.audio.sample_rate = 8000;
    config.audio.channels = 1;
    config.struct_size = 0;
    EXPECT_EQ(nullptr, rtspRegisterStream(&config));

    config.struct_size = sizeof(config);
    EXPECT_NE(nullptr, rtspRegisterStream(&config));
}

/**
 * @brief 验证路径长度边界及注册表保存独立副本。
 * @details 99 字节路径可以注册，100 字节路径被拒绝。修改调用方缓冲后，
 *          原先的路径应继续被占用，修改后的新路径可注册。注销后原路径可复用。
 */
TEST_F(RtspStreamRegistration, CopiesPathAndRejectsPathsThatExceedCapacity) {
    const std::string original(99, 'a');
    std::string path = original;
    auto stream = registerVideoStream(path.c_str());
    ASSERT_NE(nullptr, stream);

    path[0] = 'b';
    EXPECT_EQ(nullptr, registerVideoStream(original.c_str()));
    EXPECT_NE(nullptr, registerVideoStream(path.c_str()));
    EXPECT_EQ(nullptr, registerVideoStream(std::string(100, 'a').c_str()));

    rtspUnregisterStream(stream);
    EXPECT_NE(nullptr, registerVideoStream(original.c_str()));
}

}  // namespace
}  // namespace rtsp_test
