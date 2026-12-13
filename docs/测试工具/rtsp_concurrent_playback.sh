#!/bin/sh
# 单流并发播放测试。启动两个 TCP 和两个 UDP 客户端，只解码视频。
# 在运行目录保存每次测试的客户端进度和错误日志。

if [ "$#" -gt 1 ]; then
    printf '用法 %s [RTSP 地址]\n' "$0" >&2
    exit 2
fi

url=${1:-rtsp://127.0.0.1:8554/live}
duration_sec=60
timeout_sec=80
min_duration_sec=$((duration_sec - 1))
clients='tcp1 tcp2 udp1 udp2'

for command in ffmpeg timeout; do
    if ! command -v "$command" >/dev/null 2>&1; then
        printf '缺少命令 %s\n' "$command" >&2
        exit 2
    fi
done

# 汇总最后一组进度。仅检查进程退出码会漏掉提前结束或零帧的情况。
summarize_progress() {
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
    ' "$1"
}

# 为每次运行单独保存日志，便于复测时比较各路结果。
log_root='./rtsp-concurrent-results'
log_dir="$log_root/$(date +%Y%m%d-%H%M%S)-$$"
mkdir -p "$log_root" && mkdir "$log_dir" || exit 2

printf '开始并发拉流，TCP 和 UDP 各 2 路，每路 %s 秒。\n' "$duration_sec"

# 先启动全部客户端，再按启动顺序等待，确保四路并发执行。
set --
for client in $clients; do
    transport=${client%?}
    timeout -k 5s "${timeout_sec}s" ffmpeg -nostdin -hide_banner -loglevel error \
        -allowed_media_types video -rtsp_transport "$transport" -i "$url" \
        -map 0:v:0 -an -t "$duration_sec" -vsync 0 \
        -progress pipe:1 -f null - \
        >"$log_dir/$client.progress" 2>"$log_dir/$client.err" &
    set -- "$@" "$!"
done

failed=0
for client in $clients; do
    status=0
    wait "$1" || status=$?
    shift

    # 同时检查进度与错误日志，捕获 FFmpeg 返回 0 但报告解码错误的情况。
    printf '%s exit=%s ' "$client" "$status"
    if summarize_progress "$log_dir/$client.progress" &&
        [ "$status" -eq 0 ] && [ ! -s "$log_dir/$client.err" ]; then
        printf ' PASS\n'
    else
        printf ' FAIL\n'
        cat "$log_dir/$client.err"
        failed=$((failed + 1))
    fi
done

printf '通过 %s/4，日志目录 %s\n' "$((4 - failed))" "$log_dir"
[ "$failed" -eq 0 ]
