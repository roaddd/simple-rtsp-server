#!/bin/sh
# TCP 慢客户端隔离测试。暂停一个已开始解码的客户端，同时观察另一个客户端。
# 正常端可显示 SDL2 画面。两个客户端的进度和错误日志写入运行目录。

display=0
case "${1:-}" in
    --display) display=1; shift ;;
    -h|--help) printf '用法 %s [--display] [RTSP 地址]\n' "$0"; exit 0 ;;
esac
if [ "$#" -gt 1 ]; then
    printf '用法 %s [--display] [RTSP 地址]\n' "$0" >&2
    exit 2
fi

url=${1:-rtsp://127.0.0.1:8554/live}
duration_sec=150
timeout_sec=170
min_duration_sec=$((duration_sec - 1))

for dependency in ffmpeg timeout; do
    if ! command -v "$dependency" >/dev/null 2>&1; then
        printf '缺少命令 %s\n' "$dependency" >&2
        exit 2
    fi
done

log_root='./rtsp-slow-client-results'
log_dir="$log_root/$(date +%Y%m%d-%H%M%S)-$$"
mkdir -p "$log_root" && mkdir "$log_dir" || exit 2
printf '日志目录 %s\n' "$log_dir"

# 清理本次启动的客户端。慢端处于暂停状态，直接终止以免恢复读取影响观察结果。
cleanup() {
    if [ -n "$healthy_pid" ]; then
        kill -TERM "$healthy_pid" 2>/dev/null || :
    fi
    if [ -n "$slow_pid" ]; then
        kill -KILL "$slow_pid" 2>/dev/null || :
    fi
    wait
}

# 确认正常端有解码输出，并按输出时长识别提前结束。
check_healthy_progress() {
    awk -F= -v min_duration="$min_duration_sec" '
        $1 == "frame" { frames = $2 + 0 }
        $1 == "out_time" { output_time = $2 }
        $1 == "progress" { progress = $2 }
        END {
            split(output_time, elapsed, ":")
            seconds = elapsed[1] * 3600 + elapsed[2] * 60 + elapsed[3]
            printf "frame=%d out_time=%s progress=%s", frames,
                output_time ? output_time : "N/A", progress ? progress : "N/A"
            if (frames <= 0 || seconds < min_duration || progress != "end") exit 1
        }
    ' "$log_dir/healthy.progress"
}

slow_pid=''
healthy_pid=''
trap cleanup 0
trap 'exit 130' INT
trap 'exit 143' TERM

ffmpeg -nostdin -hide_banner -loglevel error \
    -allowed_media_types video -rtsp_transport tcp -i "$url" \
    -map 0:v:0 -an -progress pipe:1 -f null - \
    >"$log_dir/slow.progress" 2>"$log_dir/slow.err" &
slow_pid=$!

# 等待首帧，以便把背压测试限制在已进入播放阶段的 TCP 连接。
if ! timeout 15s sh -c '
    until grep -Eq "^frame=[[:space:]]*[1-9]" "$1"; do
        kill -0 "$2" 2>/dev/null || exit 1
        sleep 1
    done
' sh "$log_dir/slow.progress" "$slow_pid"; then
    printf '慢端未能开始解码。\n' >&2
    cat "$log_dir/slow.err" >&2
    exit 1
fi

if ! kill -STOP "$slow_pid"; then
    printf '暂停慢端失败。\n' >&2
    exit 1
fi
printf '慢端已暂停，正常端开始解码 %s 秒。\n' "$duration_sec"

if [ "$display" -eq 1 ]; then
    set -- -f sdl2 'RTSP healthy client'
else
    set -- -f null -
fi
timeout -k 5s "${timeout_sec}s" ffmpeg -nostdin -hide_banner -loglevel error \
    -allowed_media_types video -rtsp_transport tcp -i "$url" \
    -map 0:v:0 -an -t "$duration_sec" -vsync 0 -progress pipe:1 "$@" \
    >"$log_dir/healthy.progress" 2>"$log_dir/healthy.err" &
healthy_pid=$!
status=0
wait "$healthy_pid" || status=$?
healthy_pid=''

printf '正常端 exit=%s ' "$status"
if check_healthy_progress && [ "$status" -eq 0 ] && [ ! -s "$log_dir/healthy.err" ]; then
    printf ' PASS\n'
    printf '请在服务端日志确认 reason=send queue limit exceeded。\n'
    exit 0
fi
printf ' FAIL\n'
cat "$log_dir/healthy.err" >&2
exit 1
