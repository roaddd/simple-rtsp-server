# RTSP 服务器核心、媒体生产者示例及可选离线回归测试的构建入口。
cmake_minimum_required(VERSION 3.10)
project (RTSPSERVER)

option(BUILD_TESTING "Build RTSP public-interface regression tests" OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(DEVICE_LIVE "Enable device live support" OFF)

include_directories(./include ./src ./src/rtp ./src/io_event ./3rdparty ./thirdparty/logger/inc)
link_directories(${PROJECT_SOURCE_DIR}/thirdparty/logger/lib)
aux_source_directory(./src SRC)
aux_source_directory(./src/rtp RTP)
aux_source_directory(./src/io_event IO_EVENT)
aux_source_directory(./3rdparty 3RD)

set(EXECUTABLE_OUTPUT_PATH ./)
add_compile_options(-g)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ./)
add_library(rtsp_server SHARED ${SRC} ${RTP} ${IO_EVENT} ${3RD})
target_include_directories(rtsp_server
    PUBLIC ${PROJECT_SOURCE_DIR}/include
    PRIVATE ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/src/rtp ${PROJECT_SOURCE_DIR}/src/io_event ${PROJECT_SOURCE_DIR}/3rdparty ${PROJECT_SOURCE_DIR}/thirdparty/logger/inc
)
# 显式指定 logger 库可保证主机测试与交叉编译使用匹配的目标架构。
find_library(RTSP_LOGGER_LIBRARY NAMES logger
    PATHS ${PROJECT_SOURCE_DIR}/thirdparty/logger/lib)
if(NOT RTSP_LOGGER_LIBRARY)
    message(FATAL_ERROR "logger library missing; set RTSP_LOGGER_LIBRARY")
endif()
target_link_libraries(rtsp_server ${RTSP_LOGGER_LIBRARY})
if(WIN32)
    # Set the function stack size to 6MB
    add_compile_options(-Wl,--stack,6000000)
    target_link_libraries(rtsp_server ws2_32 pthread)
elseif(UNIX)
    target_link_libraries(rtsp_server pthread)
endif()

add_executable(rtsp_server_live ./example/rtsp_server_live.c)
target_link_libraries(rtsp_server_live rtsp_server)

add_executable(rtsp_server_live_av ./example/rtsp_server_live_av.c)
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
    target_link_libraries(rtsp_server_live_device rtsp_server avutil avformat avcodec swscale swresample avdevice)
endif()

install(TARGETS rtsp_server
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
    ARCHIVE DESTINATION lib
)
install(FILES ./include/rtsp_server_api.h DESTINATION include)

if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(test)
endif()
