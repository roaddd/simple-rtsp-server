#!/usr/bin/env sh

set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
RK3568_BUILD_DIR="${SCRIPT_DIR}/rk3568-build"
HOST_BUILD_DIR="${SCRIPT_DIR}/host-build"
TEST_BUILD_DIR="${SCRIPT_DIR}/test-build"
OUTPUT_DIR="${ROOT_DIR}/output"
TOOLCHAIN_FILE="${SCRIPT_DIR}/rk3568.cmake"

# 构建 RK3568 版本并安装到仓库内的 output 目录。
build_rk3568() {
    mkdir -p "${RK3568_BUILD_DIR}"
    cd "${RK3568_BUILD_DIR}"

    cmake "${ROOT_DIR}" \
        -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="${OUTPUT_DIR}" || return 1
    cmake --build "${RK3568_BUILD_DIR}" || return 1
    cmake --build "${RK3568_BUILD_DIR}" --target install || return 1
}

# 配置并编译本机版本的 RTSP 核心库或示例程序。
configure_host_build() {
    mkdir -p "${HOST_BUILD_DIR}"
    cd "${HOST_BUILD_DIR}"

    if [ -n "${RTSP_LOGGER_LIBRARY:-}" ]; then
        cmake "${ROOT_DIR}" -DCMAKE_BUILD_TYPE=Release \
            -DRTSP_LOGGER_LIBRARY="${RTSP_LOGGER_LIBRARY}"
    else
        cmake "${ROOT_DIR}" -DCMAKE_BUILD_TYPE=Release
    fi
}

# 编译本机 GoogleTest 程序；第三方源码包由 CMake 校验并解压到构建目录。
build_test_program() {
    mkdir -p "${TEST_BUILD_DIR}"
    cd "${TEST_BUILD_DIR}"

    # 未指定本机 logger 时显式清除旧缓存里的库路径，使用测试日志适配器。
    cmake "${ROOT_DIR}" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
        -DRTSP_LOGGER_LIBRARY:FILEPATH="${RTSP_LOGGER_LIBRARY:-}" || return 1
    cmake --build "${TEST_BUILD_DIR}" --target rtsp_server_test
}

# 运行已经编译好的 GTest 程序。
run_test_program() {
    test_program="${TEST_BUILD_DIR}/rtsp_server_test"
    if [ ! -x "${test_program}" ]; then
        test_program="${test_program}.exe"
    fi
    if [ ! -x "${test_program}" ]; then
        echo "尚未找到测试程序，请先选择编译 GTest 测试程序。"
        return 1
    fi
    cd "${TEST_BUILD_DIR}" || return 1

    # 按外层终端决定颜色，并允许调用者覆盖。
    test_color=${GTEST_COLOR:-}
    if [ -z "${test_color}" ]; then
        test_color=no
        if [ -t 1 ] && [ "${TERM:-}" != "dumb" ]; then
            test_color=yes
        fi
    fi

    # 直接运行 GTest，保留原始输出和退出状态，并限制运行时长。
    GTEST_COLOR="${test_color}" timeout -k 5s 30s "${test_program}"
}

# 清理本机、测试、RK3568 构建目录以及安装产物。
clean_builds() {
    cd "${ROOT_DIR}"
    rm -rf "${RK3568_BUILD_DIR}" "${HOST_BUILD_DIR}" \
        "${TEST_BUILD_DIR}" "${OUTPUT_DIR}"
    echo "构建目录和安装产物已清理。"
}

# 测试程序编译成功后，由用户决定是否马上运行。
ask_run_tests() {
    printf "测试程序已编译。现在运行测试吗？[y/N] "
    if ! IFS= read -r run_choice; then
        return 0
    fi

    case "${run_choice}" in
        y|Y|yes|YES)
            if ! run_test_program; then
                echo "测试未通过或无法运行。"
            fi
            ;;
        *)
            echo "已保留测试程序，可从菜单选择运行测试。"
            ;;
    esac
}

# 无参数启动时持续显示菜单，完成一项操作后回到菜单。
interactive_menu() {
    cd "${ROOT_DIR}"
    while :; do
        printf '\n'
        printf '%s\n' "===== simple-rtsp-server 构建菜单 ====="
        printf '%s\n' "1) 编译并安装 RK3568 版本"
        printf '%s\n' "2) 编译本机 RTSP 核心库"
        printf '%s\n' "3) 编译本机示例程序"
        printf '%s\n' "4) 编译 GTest 测试程序（完成后可选择是否运行）"
        printf '%s\n' "5) 运行已编译的 GTest 测试程序"
        printf '%s\n' "6) 清理所有构建产物"
        printf '%s\n' "0) 退出"
        printf '请选择序号: '

        if ! IFS= read -r menu_choice; then
            printf '\n'
            return 0
        fi

        case "${menu_choice}" in
            1)
                if build_rk3568; then echo "RK3568 构建和安装完成。"; else echo "RK3568 构建失败。"; fi
                ;;
            2)
                if configure_host_build && cmake --build "${HOST_BUILD_DIR}" --target rtsp_server; then
                    echo "本机 RTSP 核心库构建完成。"
                else
                    echo "本机 RTSP 核心库构建失败。"
                fi
                ;;
            3)
                if configure_host_build && cmake --build "${HOST_BUILD_DIR}" --target rtsp_server_live rtsp_server_live_av; then
                    echo "本机示例程序构建完成。"
                else
                    echo "本机示例程序构建失败。"
                fi
                ;;
            4)
                if build_test_program; then
                    ask_run_tests
                else
                    echo "GTest 测试程序构建失败。"
                fi
                ;;
            5)
                if ! run_test_program; then echo "GTest 测试未通过或尚未构建。"; fi
                ;;
            6)
                clean_builds
                ;;
            0)
                return 0
                ;;
            *)
                echo "无效选项，请输入菜单中的序号。"
                ;;
        esac
        cd "${ROOT_DIR}"
    done
}

case "${1:-}" in
    "")
        interactive_menu
        ;;
    test)
        if build_test_program; then
            run_test_program
        else
            exit 1
        fi
        ;;
    rk3568)
        build_rk3568
        ;;
    native)
        configure_host_build
        cmake --build "${HOST_BUILD_DIR}" --target rtsp_server rtsp_server_live rtsp_server_live_av
        ;;
    clean)
        clean_builds
        ;;
    *)
        echo "Usage: $0 [rk3568|native|test|clean]"
        echo "  无参数: 启动交互式构建菜单"
        echo "  rk3568: 编译并安装 RK3568 版本"
        echo "  native: 编译本机 RTSP 库和示例程序"
        echo "  test: 编译并运行 GTest 用例"
        echo "  clean: 清理所有构建产物"
        exit 2
        ;;
esac
