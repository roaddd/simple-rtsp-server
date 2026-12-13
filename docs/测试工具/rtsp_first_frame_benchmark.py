#!/usr/bin/env python3
"""串行拉取 RTSP 视频流，采样 FFmpeg 单次起播到解出首帧并退出的时间。"""

import argparse
import math
import shutil
import statistics
import subprocess
import sys
import time


DEFAULT_URL = "rtsp://127.0.0.1:8554/live"
ROUND_INTERVAL_SEC = 0.2  # 两次独立拉流之间的间隔，不计入首帧时间。


def run_round(command, timeout_sec):
    """成功时返回本轮毫秒数，否则返回失败类别。"""
    started = time.monotonic()
    try:
        result = subprocess.run(
            command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout_sec
        )
    except subprocess.TimeoutExpired:
        return None, "timeout"
    elapsed_ms = (time.monotonic() - started) * 1000

    # 同时检查退出码和进度输出，避免 FFmpeg 零帧退出被计为成功。
    progress = result.stdout.splitlines()
    decoded = any(
        line.startswith(b"frame=") and line[6:].strip() == b"1" for line in progress
    )
    if result.returncode != 0:
        return None, "FFmpeg exit {}".format(result.returncode)
    if not decoded or b"progress=end" not in progress:
        return None, "no decoded frame"
    return elapsed_ms, None


def benchmark(ffmpeg, url, transport, rounds, timeout_sec):
    """对一种传输模式串行采样，汇总有效样本和失败轮数。"""
    command = [
        ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error",
        "-allowed_media_types", "video", "-rtsp_transport", transport,
        "-i", url, "-map", "0:v:0", "-an", "-frames:v", "1",
        "-progress", "pipe:1", "-f", "null", "-",
    ]
    samples_ms = []
    timeouts = 0
    errors = 0

    for index in range(1, rounds + 1):
        elapsed_ms, failure = run_round(command, timeout_sec)
        if failure is None:
            samples_ms.append(elapsed_ms)
            status = "{:.1f} ms".format(elapsed_ms)
        else:
            if failure == "timeout":
                timeouts += 1
            else:
                errors += 1
            status = failure
        print("{} {}/{} {}".format(transport, index, rounds, status), flush=True)
        if index < rounds:
            time.sleep(ROUND_INTERVAL_SEC)

    print("{} success={}/{} timeout={} error={}".format(
        transport, len(samples_ms), rounds, timeouts, errors
    ))
    if samples_ms:
        # P95 使用最近秩法，失败的轮次单独统计。
        p95_index = math.ceil(len(samples_ms) * 0.95) - 1
        p95 = sorted(samples_ms)[p95_index]
        print("  P50={:.1f} ms  P95={:.1f} ms".format(statistics.median(samples_ms), p95))
    return timeouts + errors


def main():
    """解析采样选项，所有请求的轮次通过时返回 0。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", default=DEFAULT_URL, help="RTSP 地址（默认 %(default)s）")
    parser.add_argument("--transport", choices=("both", "tcp", "udp"), default="both",
                        help="媒体传输方式（默认 %(default)s）")
    parser.add_argument("--rounds", type=int, default=30, help="每种模式的轮数（默认 %(default)s）")
    parser.add_argument("--timeout-sec", type=float, default=15.0,
                        help="单轮超时秒数（默认 %(default)s）")
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    if not math.isfinite(args.timeout_sec) or args.timeout_sec <= 0:
        parser.error("--timeout-sec must be positive and finite")

    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg is None:
        parser.error("ffmpeg was not found on PATH")
    transports = ("tcp", "udp") if args.transport == "both" else (args.transport,)
    try:
        failures = sum(
            benchmark(ffmpeg, args.url, mode, args.rounds, args.timeout_sec)
            for mode in transports
        )
    except OSError as error:
        print("Failed to run FFmpeg: {}".format(error), file=sys.stderr)
        return 1
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
