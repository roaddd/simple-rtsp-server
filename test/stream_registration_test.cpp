/**
 * @file stream_registration_test.cpp
 * @brief 验证媒体流路径规则和注册后的删除行为。
 */
#include "rtsp_test_fixture.h"

namespace rtsp_test {
namespace {

using RtspStreamRegistration = RtspTest;

/** @brief 无效路径被拒绝，合法路径只能由一个媒体流注册，删除后可以再次注册。 */
TEST_F(RtspStreamRegistration, RejectsInvalidAndDuplicatePathsAndAllowsReuse) {
    EXPECT_EQ(nullptr, rtspAddSession(""));
    EXPECT_EQ(nullptr, rtspAddSession("/live"));
    EXPECT_EQ(nullptr, rtspAddSession("live\r\nInjected: header"));

    auto stream = rtspAddSession("camera/main");
    ASSERT_NE(nullptr, stream);
    EXPECT_EQ(nullptr, rtspAddSession("camera/main"));
    rtspDelSession(stream);
    EXPECT_NE(nullptr, rtspAddSession("camera/main"));
}

}  // namespace
}  // namespace rtsp_test
