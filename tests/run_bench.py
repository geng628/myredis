#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
myredis 一键隔离基准压测脚本（仅依赖 Python 3 标准库）

每个场景都会独立拉起并销毁一个服务端进程，避免历史内存与缓存相互干扰，
同时采集服务端 RSS（常驻物理内存）与压测端输出的 QPS / P50 / P99 延迟。
"""

import argparse
import json
import os
import resource
import socket
import subprocess
import sys
import threading
import time
from typing import Dict, List, Optional


# 6 个标准基准场景（与 Stage 0-5 优化项一一对应）
SCENARIOS: List[Dict[str, object]] = [
    {
        "name": "GET 单连接 (c=1, P=1)",
        "args": ["--test", "get", "-c", "1", "-P", "1", "-n", "50000", "--keysize", "32", "-d", "64", "-r", "10000"],
        "idle": 0,
    },
    {
        "name": "SET 并发 (c=16, P=1)",
        "args": ["--test", "set", "-c", "16", "-P", "1", "-n", "200000", "--keysize", "32", "-d", "128", "-r", "50000"],
        "idle": 0,
    },
    {
        "name": "GET 并发 (c=16, P=1)",
        "args": ["--test", "get", "-c", "16", "-P", "1", "-n", "200000", "--keysize", "32", "-d", "128", "-r", "50000"],
        "idle": 0,
    },
    {
        "name": "GET Pipeline (c=16, P=64)",
        "args": ["--test", "get", "-c", "16", "-P", "64", "-n", "500000", "--keysize", "32", "-d", "128", "-r", "50000"],
        "idle": 0,
    },
    {
        "name": "GET 高空闲连接 (c=16, P=1, idle=500)",
        "args": ["--test", "get", "-c", "16", "-P", "1", "--idle-conns", "500", "-n", "100000", "--keysize", "32", "-d", "64", "-r", "10000"],
        "idle": 500,
    },
    {
        "name": "ZQUERY (c=16, P=16)",
        "args": ["--test", "zquery", "-c", "16", "-P", "16", "-n", "200000", "--keysize", "16", "-r", "10000"],
        "idle": 0,
    },
]


def pick_free_port() -> int:
    """申请一个本机当前空闲的 TCP 端口。"""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def raise_nofile_limit() -> int:
    """尽量提高进程可打开文件描述符软限制，避免 macOS 默认 256 限制高空闲连接压测。"""
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    target = 4096 if hard == resource.RLIM_INFINITY else min(4096, hard)
    if soft < target:
        try:
            resource.setrlimit(resource.RLIMIT_NOFILE, (target, hard))
            soft = target
        except (ValueError, OSError):
            pass
    return soft


def read_rss_mb(pid: int) -> Optional[float]:
    """通过 ps 读取指定进程的常驻物理内存（MB）。"""
    try:
        out = subprocess.check_output(["ps", "-o", "rss=", "-p", str(pid)], text=True).strip()
        if not out:
            return None
        return round(int(out) / 1024.0, 1)
    except Exception:
        return None


def wait_server_ready(proc: subprocess.Popen, timeout_s: float = 5.0) -> str:
    """等待服务端在 stdout 输出 listening on 就绪标记。"""
    deadline = time.monotonic() + timeout_s
    captured: List[str] = []
    assert proc.stdout is not None
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"服务端提前退出 (exit={proc.returncode})")
        line = proc.stdout.readline()
        if line:
            captured.append(line)
            if "listening on" in line:
                return "".join(captured)
        else:
            time.sleep(0.01)
    raise RuntimeError("等待服务端启动就绪超时")


def run_one_scenario(
    server_bin: str,
    bench_bin: str,
    scenario: Dict[str, object],
    soft_nofile: int,
    io_threads: int,
) -> Dict[str, object]:
    """在独立服务端实例上运行单个压测场景并返回 JSON 指标与 RSS。"""
    port = pick_free_port()
    stderr_lines: List[str] = []

    proc = subprocess.Popen(
        [
            server_bin,
            "--host", "127.0.0.1",
            "--port", str(port),
            "--idle-timeout-ms", "120000",
            "--io-threads", str(io_threads),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )

    def drain_stderr() -> None:
        assert proc.stderr is not None
        for line in proc.stderr:
            stderr_lines.append(line)

    stderr_thread = threading.Thread(target=drain_stderr, daemon=True)
    stderr_thread.start()

    rss_mb: Optional[float] = None
    try:
        wait_server_ready(proc)
        cmd = [bench_bin, "--host", "127.0.0.1", "--port", str(port), "--json"] + list(scenario["args"])  # type: ignore[arg-type]
        if int(scenario["idle"]) > 0 and soft_nofile < 1500:  # type: ignore[arg-type]
            print(f"[警告] 当前 RLIMIT_NOFILE={soft_nofile} 偏低，高空闲连接场景可能失败", file=sys.stderr)

        res = subprocess.run(cmd, capture_output=True, text=True)
        rss_mb = read_rss_mb(proc.pid)
        if res.returncode != 0:
            srv_err = "".join(stderr_lines).strip()
            raise RuntimeError(
                f"场景「{scenario['name']}」失败 (exit={res.returncode})\n"
                f"  bench stderr: {res.stderr.strip()}\n"
                f"  server stderr: {srv_err}"
            )
        data = json.loads(res.stdout.strip().splitlines()[-1])
        data["name"] = scenario["name"]
        data["rss_mb"] = rss_mb
        return data
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2.0)
        stderr_thread.join(timeout=1.0)


def main() -> int:
    parser = argparse.ArgumentParser(description="myredis 一键基准压测脚本")
    parser.add_argument("--server", default="./build-release/server", help="服务端可执行文件路径")
    parser.add_argument("--bench", default="./build-release/bench_redis", help="压测工具可执行文件路径")
    parser.add_argument("--io-threads", type=int, default=1, help="服务端总 I/O 线程数（默认：1）")
    parser.add_argument("--label", default="Stage 0 (基线)", help="本轮压测标签")
    args = parser.parse_args()

    if not os.path.isfile(args.server):
        print(f"错误：找不到服务端程序 {args.server}", file=sys.stderr)
        return 1
    if not os.path.isfile(args.bench):
        print(f"错误：找不到压测程序 {args.bench}", file=sys.stderr)
        return 1

    soft_nofile = raise_nofile_limit()
    print(f"=== {args.label} (io_threads={args.io_threads}, RLIMIT_NOFILE={soft_nofile}) ===\n", flush=True)

    results: List[Dict[str, object]] = []
    for scenario in SCENARIOS:
        data = run_one_scenario(args.server, args.bench, scenario, soft_nofile, args.io_threads)
        results.append(data)

    print("| 场景 | QPS | 平均延迟 (μs) | P50 (μs) | P99 (μs) | 延迟粒度 | 服务端 RSS (MB) | 错误数 |")
    print("| :--- | ---: | ---: | ---: | ---: | :---: | ---: | ---: |")
    for r in results:
        rss_str = f"{r['rss_mb']:.1f}" if r["rss_mb"] is not None else "N/A"
        print(
            f"| {r['name']} | {r['qps']:,.0f} | {r['avg_us']:.1f} | "
            f"{r['p50_us']:.1f} | {r['p99_us']:.1f} | {r['latency_scope']} | "
            f"{rss_str} | {r['errors']} |"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
