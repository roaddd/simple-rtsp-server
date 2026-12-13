# GoogleTest 仅用于测试：从仓库内源码压缩包解压到构建目录。
# 普通 RTSP 库构建不解压、不编译、不链接此依赖。
set(RTSP_GTEST_ARCHIVE "${PROJECT_SOURCE_DIR}/thirdparty/googletest/googletest-1.11.0.tar.gz")
set(RTSP_GTEST_SHA256 "9f04e6f97a08d1b54a17f8042d0e2e42921cbdd4a98bf1388b8f56b3dd12ee9c")
if(NOT EXISTS "${RTSP_GTEST_ARCHIVE}")
    message(FATAL_ERROR "Bundled GoogleTest archive missing: ${RTSP_GTEST_ARCHIVE}")
endif()
file(SHA256 "${RTSP_GTEST_ARCHIVE}" RTSP_GTEST_ACTUAL_SHA256)
if(NOT RTSP_GTEST_ACTUAL_SHA256 STREQUAL RTSP_GTEST_SHA256)
    message(FATAL_ERROR "Bundled GoogleTest archive SHA256 mismatch")
endif()

# 使用包含内容哈希的构建目录，避免不同版本混用或覆盖开发者源码。
# 只有完整解压成功后才写入完成标记，失败时下一次配置可以重新解压。
set(RTSP_GTEST_UNPACK_DIR "${CMAKE_BINARY_DIR}/_deps/googletest-${RTSP_GTEST_SHA256}")
set(RTSP_GTEST_SOURCE_DIR "${RTSP_GTEST_UNPACK_DIR}/googletest-1.11.0")
if(NOT EXISTS "${RTSP_GTEST_UNPACK_DIR}/.complete")
    file(MAKE_DIRECTORY "${RTSP_GTEST_UNPACK_DIR}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xzf "${RTSP_GTEST_ARCHIVE}"
        WORKING_DIRECTORY "${RTSP_GTEST_UNPACK_DIR}"
        RESULT_VARIABLE RTSP_GTEST_UNPACK_RESULT)
    if(NOT RTSP_GTEST_UNPACK_RESULT EQUAL 0)
        message(FATAL_ERROR "Failed to unpack bundled GoogleTest")
    endif()
    file(WRITE "${RTSP_GTEST_UNPACK_DIR}/.complete" "${RTSP_GTEST_SHA256}\n")
endif()
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
add_subdirectory("${RTSP_GTEST_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/googletest-build" EXCLUDE_FROM_ALL)

add_executable(rtsp_server_test
    main.cpp
    lifecycle_test.cpp
    stream_registration_test.cpp
    rtsp_control_test.cpp
    null_arguments_test.cpp
    rtp_packetization_test.cpp
    tcp_transport_test.cpp
    udp_transport_test.cpp
    play_notification_test.cpp
    socket_outbox_test.cpp
)
set_target_properties(rtsp_server_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
# 发送队列和空指针用例直接测试内部接口。
target_include_directories(rtsp_server_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(rtsp_server_test PRIVATE cxx_std_14)
target_link_libraries(rtsp_server_test PRIVATE rtsp_server GTest::gtest)
if(WIN32)
    target_link_libraries(rtsp_server_test PRIVATE ws2_32)
endif()
add_test(NAME rtsp_server_regression COMMAND rtsp_server_test)
set_tests_properties(rtsp_server_regression PROPERTIES TIMEOUT 30 ENVIRONMENT "LOGGER_OUTPUT=stderr")
