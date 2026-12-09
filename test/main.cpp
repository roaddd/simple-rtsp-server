/**
 * @file main.cpp
 * @brief RTSP 回归测试的 GoogleTest 入口。
 */
#include <gtest/gtest.h>

/** @brief 解析 GoogleTest 参数并返回整组用例的运行结果。 */
int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
