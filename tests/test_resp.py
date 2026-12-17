#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Stage 5 黑盒端到端验收测试：RESP2 协议（--protocol resp）

用法：
  python3 tests/test_resp.py --server ./build-release/server
  python3 tests/test_resp.py --no-spawn --host 127.0.0.1 --port 6379
"""

import argparse
import os
import socket
import subprocess
import sys
import threading
import time
from typing import Any, List, Optional, Tuple


class RespError(Exception):
    """RESP2 错误响应（-ERR / -WRONGTYPE / -NOPROTO）。"""


class RespClient:
    """极简纯标准库 RESP2 客户端（支持逐字节读取与 Pipeline 批量收发）。"""

    def __init__(self, host: str, port: int, timeout: float = 5.0) -> None:
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.buf = bytearray()

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def __enter__(self) -> "RespClient":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def _read_exact_until(self, marker: bytes) -> bytes:
        while True:
            idx = self.buf.find(marker)
            if idx != -1:
                out = bytes(self.buf[:idx])
                del self.buf[: idx + len(marker)]
                return out
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("服务端提前关闭连接（EOF）")
            self.buf.extend(chunk)

    def _read_exact(self, n: int) -> bytes:
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("服务端提前关闭连接（EOF）")
            self.buf.extend(chunk)
        out = bytes(self.buf[:n])
        del self.buf[:n]
        return out

    def read_resp(self) -> Any:
        line = self._read_exact_until(b"\r\n")
        if not line:
            raise AssertionError("收到空 RESP2 响应行")
        prefix = chr(line[0])
        payload = line[1:]
        if prefix == "+":
            return ("simple", payload.decode("utf-8"))
        if prefix == "-":
            raise RespError(payload.decode("utf-8"))
        if prefix == ":":
            return int(payload)
        if prefix == "$":
            n = int(payload)
            if n == -1:
                return None
            data = self._read_exact(n)
            crlf = self._read_exact(2)
            assert crlf == b"\r\n", f"Bulk String 缺少 CRLF 结尾: {crlf!r}"
            return data
        if prefix == "*":
            n = int(payload)
            if n == -1:
                return None
            return [self.read_resp() for _ in range(n)]
        raise AssertionError(f"未知 RESP2 响应前缀: {line!r}")

    @staticmethod
    def encode_cmd(*args: Any) -> bytes:
        parts = [f"*{len(args)}\r\n".encode("ascii")]
        for a in args:
            b = a if isinstance(a, bytes) else str(a).encode("utf-8")
            parts.append(f"${len(b)}\r\n".encode("ascii"))
            parts.append(b)
            parts.append(b"\r\n")
        return b"".join(parts)

    def send_raw(self, raw: bytes) -> None:
        self.sock.sendall(raw)

    def cmd(self, *args: Any) -> Any:
        self.sock.sendall(self.encode_cmd(*args))
        return self.read_resp()


def pick_free_port(host: str) -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind((host, 0))
        return int(s.getsockname()[1])


def start_server(server_path: str, host: str, port: int) -> Tuple[subprocess.Popen, List[str], threading.Thread]:
    if not os.path.isfile(server_path) or not os.access(server_path, os.X_OK):
        raise RuntimeError(f"找不到可执行服务端: {server_path}")
    proc = subprocess.Popen(
        [server_path, "--host", host, "--port", str(port), "--protocol", "resp"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    lines: List[str] = []
    ready = threading.Event()

    def drain_out() -> None:
        assert proc.stdout is not None
        for line in proc.stdout:
            lines.append(line)
            if "listening on" in line:
                ready.set()

    def drain_err() -> None:
        assert proc.stderr is not None
        for line in proc.stderr:
            lines.append(line)

    t_out = threading.Thread(target=drain_out, daemon=True)
    t_err = threading.Thread(target=drain_err, daemon=True)
    t_out.start()
    t_err.start()

    if not ready.wait(timeout=5.0):
        proc.terminate()
        try:
            proc.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2.0)
        raise RuntimeError("等待服务端就绪超时:\n" + "".join(lines))
    return proc, lines, t_out


def stop_server(proc: subprocess.Popen) -> None:
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2.0)


def expect_resp_error(fn, prefix: str, desc: str) -> None:
    try:
        res = fn()
    except RespError as e:
        assert str(e).startswith(prefix), f"{desc}: 预期前缀 {prefix!r}, 实际 {str(e)!r}"
        return
    raise AssertionError(f"{desc}: 预期抛出 {prefix!r} 错误, 实际返回 {res!r}")


def run_suite(host: str, port: int) -> None:
    prefix = f"resp_test_{int(time.time() * 1000)}_"

    # 1. 握手与基础命令
    with RespClient(host, port) as cli:
        cli.send_raw(b"PING\r\n")
        assert cli.read_resp() == ("simple", "PONG"), "Inline PING 失败"
        assert cli.cmd("ECHO", "hello") == b"hello"
        assert cli.cmd("COMMAND", "DOCS") == []
        h2 = cli.cmd("HELLO", "2")
        assert isinstance(h2, list) and b"myredis" in h2 and 2 in h2, f"HELLO 2 异常: {h2!r}"
        expect_resp_error(lambda: cli.cmd("HELLO", "3"), "NOPROTO", "HELLO 3")
        assert cli.cmd("CLIENT", "SETINFO", "LIB-NAME", "test_resp") == ("simple", "OK")
        assert cli.cmd("SELECT", "0") == ("simple", "OK")
        expect_resp_error(lambda: cli.cmd("SELECT", "1"), "ERR", "SELECT 1")
        print("[PASS] RESP2.1 PING / ECHO / HELLO / COMMAND / CLIENT / SELECT")

    # 2. CRUD、二进制安全与 KEYS
    k1 = f"{prefix}k1"
    kb = f"{prefix}bin\x00key".encode("utf-8")
    vb = b"v\x00\r\nbin\x00end"
    with RespClient(host, port) as cli:
        assert cli.cmd("SeT", k1, "val1") == ("simple", "OK")
        assert cli.cmd("gEt", k1) == b"val1"
        assert cli.cmd("SET", kb, vb) == ("simple", "OK")
        assert cli.cmd("GET", kb) == vb
        assert cli.cmd("SET", f"{prefix}empty", "") == ("simple", "OK")
        assert cli.cmd("GET", f"{prefix}empty") == b""
        assert cli.cmd("GET", f"{prefix}missing") is None
        keys = cli.cmd("KEYS", "*")
        assert k1.encode("utf-8") in keys and kb in keys, f"KEYS * 缺少测试键: {keys!r}"
        expect_resp_error(lambda: cli.cmd("KEYS", "abc*"), "ERR", "KEYS abc*")
        assert cli.cmd("DEL", k1) == 1
        assert cli.cmd("DEL", k1) == 0
        assert cli.cmd("DEL", kb) == 1
        assert cli.cmd("DEL", f"{prefix}empty") == 1
        print("[PASS] RESP2.2 CRUD / 大小写不敏感 / 二进制安全 / KEYS *")

    # 3. ZSet / TTL / -WRONGTYPE
    kz = f"{prefix}z"
    kt = f"{prefix}ttl"
    with RespClient(host, port) as cli:
        assert cli.cmd("ZADD", kz, "1.5", "a") == 1
        assert cli.cmd("ZADD", kz, "0.5", "b") == 1
        assert cli.cmd("ZSCORE", kz, "a") == b"1.5"
        assert cli.cmd("ZQUERY", kz, "0", "", "0", "10") == [b"b", b"0.5", b"a", b"1.5"]
        expect_resp_error(lambda: cli.cmd("GET", kz), "WRONGTYPE", "GET on ZSet")
        expect_resp_error(lambda: cli.cmd("ZADD", kz, "bad", "c"), "ERR", "ZADD bad score")
        assert cli.cmd("ZREM", kz, "a") == 1
        assert cli.cmd("DEL", kz) == 1

        assert cli.cmd("SET", kt, "live") == ("simple", "OK")
        assert cli.cmd("PTTL", kt) == -1
        assert cli.cmd("PEXPIRE", kt, "150") == 1
        assert cli.cmd("PTTL", kt) >= 0
        time.sleep(0.25)
        assert cli.cmd("GET", kt) is None
        assert cli.cmd("PTTL", kt) == -2
        print("[PASS] RESP2.3 ZSet / TTL / WRONGTYPE 语义")

    # 4. 逐字节半包与 100 条 Pipeline
    with RespClient(host, port) as cli:
        kp = f"{prefix}pipe"
        raw = RespClient.encode_cmd("SET", kp, "slow_byte")
        for b in raw:
            cli.send_raw(bytes([b]))
            time.sleep(0.0005)
        assert cli.read_resp() == ("simple", "OK"), "逐字节半包 SET 失败"
        assert cli.cmd("GET", kp) == b"slow_byte"

        batch = bytearray()
        for i in range(100):
            batch.extend(RespClient.encode_cmd("SET", f"{kp}_{i}", f"v{i}"))
        cli.send_raw(bytes(batch))
        for _ in range(100):
            assert cli.read_resp() == ("simple", "OK"), "Pipeline SET 响应异常"
        batch_get = bytearray()
        for i in range(100):
            batch_get.extend(RespClient.encode_cmd("GET", f"{kp}_{i}"))
        cli.send_raw(bytes(batch_get))
        for i in range(100):
            assert cli.read_resp() == f"v{i}".encode("utf-8"), f"Pipeline GET {i} 响应异常"
        for i in range(100):
            cli.cmd("DEL", f"{kp}_{i}")
        cli.cmd("DEL", kp)

        # >64KB 分片写回回归（配合 EventLoop kMaxWritePerEvent=64KB）：
        # 1) 非 64KB 整数倍的单值 200KB 往返
        kbig = f"{prefix}big200k"
        big_payload = b"0123456789abcdef" * (200 * 1024 // 16)
        assert len(big_payload) == 200 * 1024
        assert cli.cmd("SET", kbig, big_payload) == ("simple", "OK")
        assert cli.cmd("GET", kbig) == big_payload, "200KB 单值分片写回内容不一致"

        # 2) 64 条 4KB Pipeline 往返（总响应 262,720 字节，触发多轮 64KB 写事件）
        k4k = f"{prefix}p4k"
        payload_4k = b"abcd1234" * (4096 // 8)
        assert len(payload_4k) == 4096
        assert cli.cmd("SET", k4k, payload_4k) == ("simple", "OK")
        cli.send_raw(RespClient.encode_cmd("GET", k4k) * 64)
        for i in range(64):
            got = cli.read_resp()
            assert got == payload_4k, f"64x4KB Pipeline 第 {i} 条响应长度/内容异常: {len(got) if isinstance(got, bytes) else got!r}"

        # 3) 写空后确认连接已正确切回读状态
        assert cli.cmd("PING") == ("simple", "PONG"), ">64KB 写空后回切读态失败"
        assert cli.cmd("DEL", kbig) == 1
        assert cli.cmd("DEL", k4k) == 1
        print("[PASS] RESP2.4 逐字节半包、Pipeline 与 >64KB 分片写回")

    # 5. 畸形报文断开连接但不影响健康连接 + QUIT
    with RespClient(host, port) as healthy, RespClient(host, port, timeout=3.0) as bad:
        bad.send_raw(b"*not_a_number\r\n")
        try:
            data = bad.sock.recv(1024)
            assert data == b"", f"畸形报文应直接断开连接，实际收到: {data!r}"
        except (ConnectionResetError, BrokenPipeError):
            pass
        assert healthy.cmd("PING") == ("simple", "PONG"), "畸形连接不应影响健康连接"
        assert healthy.cmd("QUIT") == ("simple", "OK"), "QUIT 应返回 +OK"
        print("[PASS] RESP2.5 畸形报文隔离与 QUIT")


def main() -> int:
    parser = argparse.ArgumentParser(description="myredis RESP2 黑盒验收测试")
    parser.add_argument("--server", default="./build-release/server", help="服务端可执行文件路径")
    parser.add_argument("--no-spawn", action="store_true", help="直接连接已有服务端")
    parser.add_argument("--host", default="127.0.0.1", help="服务端地址")
    parser.add_argument("--port", type=int, default=0, help="服务端端口（spawn 模式下 0 表示自动选空闲端口）")
    args = parser.parse_args()

    print("=== 开始运行 Stage 5 RESP2 黑盒验收测试 ===")
    proc: Optional[subprocess.Popen] = None
    port = args.port
    try:
        if args.no_spawn:
            if port <= 0:
                raise RuntimeError("--no-spawn 模式必须指定 --port")
            print(f"[INFO] --no-spawn 模式：连接 {args.host}:{port}")
        else:
            port = port if port > 0 else pick_free_port(args.host)
            proc, lines, _ = start_server(args.server, args.host, port)
            joined = "".join(lines)
            assert "protocol=resp2" in joined, f"启动日志缺少 protocol=resp2:\n{joined}"
            print(f"[INFO] 已启动 RESP2 服务端：{args.server} --protocol resp ({args.host}:{port})")
        run_suite(args.host, port)
        print("=== Stage 5 RESP2 全部 5 组黑盒测试通过！ ===")
        return 0
    finally:
        if proc is not None:
            stop_server(proc)


if __name__ == "__main__":
    sys.exit(main())
