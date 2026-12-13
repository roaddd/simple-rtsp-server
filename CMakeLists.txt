# RTSP 服务器核心、媒体生产者示例及可选离线回归测试的构建入口。
cmake_minimum_required(VERSION 3.10)
project (RTSPSERVER)

option(BUILD_TESTING "Build RTSP public-interface regression tests" OFF)
option(RTSP_USE_LOGGER_SOURCE "Build common-logger with the current toolchain" OFF)
set(RTSP_LOGGER_LIBRARY "" CACHE FILEPATH "Logger library built for the selected toolchain")
set(RTSP_LOGGER_SOURCE_DIR "" CACHE PATH "Path to the common-logger repository")
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(DEVICE_LIVE "Enable device live support" OFF)

link_directories(${PROJECT_SOURCE_DIR}/thirdparty/logger/lib)

set(EXECUTABLE_OUTPUT_PATH ./)
add_compile_options(-g)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ./)
# 按职责列出核心库源文件，目录结构和构建输入保持一致。
add_library(rtsp_server SHARED
    src/server/rtsp_server_handle.c
    src/server/rtsp_stream.c

    src/client/rtsp_client_handle.c
    src/client/rtsp_client_io.c
    src/client/rtsp_client_media.c

    src/protocol/common.c
    src/protocol/rtsp_message.c
    src/protocol/rtsp_sdp.c

    src/net/rtsp_transport.c
    src/net/socket_io.c
    src/net/socket_outbox.c
    src/net/io_event/io_epoll.c
    src/net/io_event/io_select.c

    src/rtp/audio_rtp.c
    src/rtp/rtp_pacer.c
    src/rtp/rtp_sender.c
    src/rtp/video_rtp.c
    src/rtcp/rtcp_feedback.c

    src/platform/mthread.c
    3rdparty/md5.c
)
target_include_directories(rtsp_server
    PUBLIC ${PROJECT_SOURCE_DIR}/include
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/3rdparty
        ${PROJECT_SOURCE_DIR}/thirdparty/logger/inc
)
# 本机构建和测试可从公共 logger 仓库编译，也可使用调用方指定的库。
if((BUILD_TESTING OR RTSP_USE_LOGGER_SOURCE) AND NOT RTSP_LOGGER_LIBRARY)
    set(rtsp_logger_source_dir "${RTSP_LOGGER_SOURCE_DIR}")
    if(NOT rtsp_logger_source_dir)
        # 兼容直接检出的仓库，以及放在外层工作目录中的 fork。
        foreach(candidate IN ITEMS "${PROJECT_SOURCE_DIR}/../common-logger" "${PROJECT_SOURCE_DIR}/../../common-logger")
            if(EXISTS "${candidate}/src/logger.c")
                set(rtsp_logger_source_dir "${candidate}")
                break()
            endif()
        endforeach()
    endif()
    if(NOT EXISTS "${rtsp_logger_source_dir}/CMakeLists.txt" OR NOT EXISTS "${rtsp_logger_source_dir}/src/logger.c")
        message(FATAL_ERROR "Native logger required. Set RTSP_LOGGER_SOURCE_DIR to the common-logger checkout or RTSP_LOGGER_LIBRARY to a matching native library.")
    endif()
    add_subdirectory("${rtsp_logger_source_dir}" "${CMAKE_BINARY_DIR}/_deps/common-logger-build" EXCLUDE_FROM_ALL)
    set_target_properties(logger_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(rtsp_server logger_static)
else()
    if(NOT RTSP_LOGGER_LIBRARY)
        find_library(RTSP_DEFAULT_LOGGER_LIBRARY NAMES logger
            PATHS "${PROJECT_SOURCE_DIR}/thirdparty/logger/lib")
        if(NOT RTSP_DEFAULT_LOGGER_LIBRARY)
            message(FATAL_ERROR "logger library missing; set RTSP_LOGGER_LIBRARY")
        endif()
        set(RTSP_LOGGER_LIBRARY "${RTSP_DEFAULT_LOGGER_LIBRARY}")
    endif()
    target_link_libraries(rtsp_server ${RTSP_LOGGER_LIBRARY})
endif()
if(WIN32)
    # Set the function stack size to 6MB
    add_compile_options(-Wl,--stack,6000000)
    target_link_libraries(rtsp_server ws2_32 pthread)
elseif(UNIX)
    target_link_libraries(rtsp_server pthread)
endif()

add_executable(rtsp_server_live ./example/rtsp_server_live.c ./example/h264_file_source.c)
target_include_directories(rtsp_server_live PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(rtsp_server_live rtsp_server)

add_executable(rtsp_server_live_av ./example/rtsp_server_live_av.c ./example/h264_file_source.c)
target_include_directories(rtsp_server_live_av PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(rtsp_server_live_av rtsp_server)

if(DEVICE_LIVE)
    message(STATUS "DEVICE_LIVE OK")
    # for ffmpeg lib
    if(WIN32)
        include_directories("D:/msys64/mingw64/include")
        include_directories("D:/msys64/home/sunkx1/ff-build/include")
        link_directories("D:/msys64/mingw64/lib")
        link_directories("D:/msys64/home/sunkx1/ff-build/lib")
    elseif(UNIX)
        include_directories(/usr/local/include)
        link_directories(/usr/local/lib /usr/lib)
    endif()
    include_directories(./example/device)
    aux_source_directory(./example/device DEVICE)
    add_executable(rtsp_server_live_device ./example/rtsp_server_live_device.c ${DEVICE})
    target_include_directories(rtsp_server_live_device PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(rtsp_server_live_device rtsp_server avutil avformat avcodec swscale swresample avdevice)
endif()

# 直接集成本机 logger 的构建产物仅供回归测试使用。
if(NOT BUILD_TESTING OR RTSP_LOGGER_LIBRARY)
    install(TARGETS rtsp_server
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
        ARCHIVE DESTINATION lib
    )
    install(FILES ./include/rtsp_server_api.h DESTINATION include)
endif()

if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(test)
endif()
