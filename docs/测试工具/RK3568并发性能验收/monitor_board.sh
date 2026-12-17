#!/bin/sh
# 在 RK3568 上持续采集 all_services 的 CPU、内存、线程、文件描述符和 Gateway 日志。
# 通过 Linux /proc 读取计数，采样结果逐行写入 CSV，适用于 BusyBox 环境。

export LC_ALL=C

usage() {
    cat <<'EOF'
用法: sh monitor_board.sh [选项]
  --pid PID         默认查找唯一的 all_services 进程
  --interval 秒     两次采样之间的等待时间，默认 1
  --duration 秒     采样时长，默认持续采样，Ctrl+C 停止
  --log 文件        Gateway 日志，默认 /var/log/rkmedia_gateway.log
  --output-dir 目录  存档根目录，默认 ./rk3568-board-results
EOF
}

fail() {
    printf '%s\n' "$*" >&2
    exit 2
}

positive_integer() {
    case "$1" in
        ''|0*|*[!0-9]*) return 1 ;;
    esac
    [ "$1" -gt 0 ] 2>/dev/null
}

pid=
interval=1
duration=0
gateway_log=/var/log/rkmedia_gateway.log
output_root=./rk3568-board-results
proc_root=${PROC_ROOT:-/proc}
while [ "$#" -gt 0 ]; do
    case "$1" in
        -h|--help) usage; exit 0 ;;
        --pid|--interval|--duration|--log|--output-dir)
            [ "$#" -ge 2 ] && [ -n "$2" ] || fail "$1 缺少参数"
            case "$1" in
                --pid)
                    positive_integer "$2" || fail "--pid 需要正整数"
                    pid=$2
                    ;;
                --interval)
                    positive_integer "$2" || fail "--interval 需要正整数"
                    interval=$2
                    ;;
                --duration)
                    positive_integer "$2" || fail "--duration 需要正整数"
                    duration=$2
                    ;;
                --log) gateway_log=$2 ;;
                --output-dir) output_root=$2 ;;
            esac
            shift 2
            ;;
        *) fail "未知参数 $1" ;;
    esac
done

if [ -z "$pid" ]; then
    command -v pidof >/dev/null 2>&1 || fail "缺少 pidof，请用 --pid 指定进程"
    set -- $(pidof all_services 2>/dev/null)
    [ "$#" -eq 1 ] || fail "需要一个 all_services 进程，请用 --pid 指定要采集的进程"
    pid=$1
fi
proc_dir=$proc_root/$pid
[ -r "$proc_dir/stat" ] && [ -r "$proc_dir/status" ] || fail "无法读取 PID $pid 的进程信息"

# 按 /proc 文件边界提取计数。进程名可能包含空格或括号，要先去掉整个 comm 字段。
# 系统总时间只统计 user 到 steal，guest 已包含在 user/nice 内。
snapshot() {
    awk '
        FILENAME == ARGV[1] { uptime = $1; next }
        FILENAME == ARGV[2] && $1 == "cpu" {
            for (i = 2; i <= 9 && i <= NF; ++i) total += $i
            idle = $5 + $6
            next
        }
        FILENAME == ARGV[2] && $1 ~ /^cpu[0-9]+$/ { cores++; next }
        FILENAME == ARGV[3] {
            if (sub(/^.*\) /, "") && NF >= 20 && $1 != "Z") {
                process_ticks = $12 + $13
                process_start = $20
            }
            next
        }
        FILENAME == ARGV[4] && $1 == "VmRSS:" { rss = $2; next }
        FILENAME == ARGV[4] && $1 == "VmHWM:" { peak_rss = $2; next }
        FILENAME == ARGV[4] && $1 == "Threads:" { threads = $2; next }
        FILENAME == ARGV[5] && $1 == "MemAvailable:" { mem_available = $2 }
        END {
            if (uptime == "" || total <= 0 || cores <= 0 || process_start == "" || rss == "" || threads == "") exit 1
            printf "%s %.0f %.0f %d %.0f %s %s %s %s %s\n", \
                uptime, total, idle, cores, process_ticks, process_start, rss, \
                (peak_rss == "" ? "NA" : peak_rss), threads, (mem_available == "" ? "NA" : mem_available)
        }
    ' "$proc_root/uptime" "$proc_root/stat" "$proc_dir/stat" "$proc_dir/status" "$proc_root/meminfo"
}

count_fds() {
    if [ ! -r "$proc_dir/fd" ] || [ ! -x "$proc_dir/fd" ]; then
        printf 'NA'
        return
    fi
    count=0
    for fd in "$proc_dir"/fd/*; do
        if [ -L "$fd" ]; then
            count=$((count + 1))
        fi
    done
    printf '%s' "$count"
}

run_dir=$output_root/$(date '+%Y%m%d-%H%M%S')-$$
mkdir -p "$output_root" && mkdir "$run_dir" || exit 2
csv=$run_dir/resources.csv
printf 'time,elapsed_s,pid,online_cores,process_cpu_one_core_pct,process_cpu_total_pct,system_cpu_busy_pct,rss_kib,rss_peak_kib,threads,open_fds,mem_available_kib\n' >"$csv" || exit 2
printf 'start=%s\npid=%s\ninterval_sec=%s\ngateway_log=%s\n' \
    "$(date '+%Y-%m-%dT%H:%M:%S%z')" "$pid" "$interval" "$gateway_log" >"$run_dir/monitor.log" || exit 2
printf '结果目录 %s\n' "$run_dir"

log_job=
cleanup() {
    if [ -n "$log_job" ]; then
        kill -TERM "$log_job" 2>/dev/null || :
        wait "$log_job" 2>/dev/null || :
    fi
    printf 'end=%s\n' "$(date '+%Y-%m-%dT%H:%M:%S%z')" >>"$run_dir/monitor.log"
}
trap cleanup EXIT
trap 'exit 0' INT TERM HUP

# 支持 -F 时按文件名跟随，日志轮转后也能继续记录。
if [ -f "$gateway_log" ] && [ -r "$gateway_log" ]; then
    follow=-f
    if tail --help 2>&1 | grep -qE '(^|[[:space:]])-F([[:space:],]|$)'; then
        follow=-F
    fi
    tail -n 0 "$follow" "$gateway_log" >"$run_dir/gateway.log" 2>>"$run_dir/monitor.log" &
    log_job=$!
else
    printf 'Gateway 日志不可读，继续采集进程资源 %s\n' "$gateway_log" |
        tee -a "$run_dir/monitor.log" >&2
fi

start_uptime=
expected_start=
previous_total=0
previous_idle=0
previous_process=0
previous_cores=0
while :; do
    if ! current=$(snapshot); then
        printf '进程已退出或无法继续读取 PID %s，结束采样。\n' "$pid" |
            tee -a "$run_dir/monitor.log" >&2
        exit 1
    fi
    read -r uptime total idle cores process_ticks process_start rss peak_rss threads mem_available <<EOF
$current
EOF
    if [ -z "$expected_start" ]; then
        expected_start=$process_start
        start_uptime=$uptime
    elif [ "$expected_start" != "$process_start" ]; then
        printf 'PID %s 已被其他进程复用，结束采样。\n' "$pid" |
            tee -a "$run_dir/monitor.log" >&2
        exit 1
    fi

    # CPU 用相邻计数差计算。第一行还没有上一组计数，或在线核数变化时留空。
    # 消耗 1 个核相当于单核口径的 100%，也相当于整机口径的 100% / 在线核数。
    cpu=$(awk -v uptime="$uptime" -v start="$start_uptime" \
        -v total="$total" -v old_total="$previous_total" -v idle="$idle" -v old_idle="$previous_idle" \
        -v ticks="$process_ticks" -v old_ticks="$previous_process" -v cores="$cores" -v old_cores="$previous_cores" '
        BEGIN {
            elapsed = uptime - start
            delta_total = total - old_total
            delta_idle = idle - old_idle
            delta_ticks = ticks - old_ticks
            printf "%.2f,", elapsed
            if (old_total > 0 && cores == old_cores && delta_total > 0 && delta_ticks >= 0) {
                share = 100 * delta_ticks / delta_total
                printf "%.2f,%.2f,", share * cores, share
                if (delta_idle >= 0 && delta_idle <= delta_total)
                    printf "%.2f", 100 * (delta_total - delta_idle) / delta_total
            } else {
                printf ",,"
            }
        }
    ')
    elapsed=${cpu%%,*}
    percentages=${cpu#*,}
    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' \
        "$(date '+%Y-%m-%dT%H:%M:%S%z')" "$elapsed" "$pid" "$cores" "$percentages" \
        "$rss" "$peak_rss" "$threads" "$(count_fds)" "$mem_available" >>"$csv" || exit 2
    if [ "$duration" -gt 0 ] && [ "${elapsed%%.*}" -ge "$duration" ]; then
        exit 0
    fi

    previous_total=$total
    previous_idle=$idle
    previous_process=$process_ticks
    previous_cores=$cores
    sleep "$interval"
done
