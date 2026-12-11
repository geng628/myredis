#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
myredis 分章黑盒验收测试与单元测试调度脚本（仅依赖 Python 3 标准库）

用法示例：
  python3 tests/test_redis.py --chapter 6
  python3 tests/test_redis.py --chapter 6 --server ./build-asan/server
  python3 tests/test_redis.py --chapter 11 --no-spawn --host 127.0.0.1 --port 1234
  python3 tests/test_redis.py --unit all
  python3 tests/test_redis.py --unit avl --server ./build-asan/server
"""

import argparse
import math
import os
import random
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from typing import Any, Dict, List, Optional, Sequence, Tuple, Union

# ============================================================================
# 协议常量（与 src/common/common.hpp 及 src/protocol/binary_protocol.hpp 严格一致）
# ============================================================================
K_MAX_MSG = 32 << 20

# Ch.7-8 V1 响应状态码
RES_OK = 0
RES_ERR = 1
RES_NX = 2

# Ch.9-14 TLV 响应 Tag
TAG_NIL = 0
TAG_ERR = 1
TAG_STR = 2
TAG_INT = 3
TAG_DBL = 4
TAG_ARR = 5

# 错误码
ERR_UNKNOWN = 1
ERR_TOO_BIG = 2
ERR_BAD_TYP = 3
ERR_BAD_ARG = 4

# 各章节对应排查提示
CHAPTER_HINTS: Dict[int, str] = {
    6: "请检查事件循环与流式拆包：src/net/event_loop.cpp、src/protocol/binary_protocol.cpp [Ch.6]",
    7: (
        "请确认已将 src/protocol/binary_protocol.cpp 中的 try_one_request 切换到 Ch.7-8 分支，"
        "并完成 parse_req / make_response 与 src/storage/kv_store.cpp 中的 do_request_v1 [Ch.7]"
    ),
    8: (
        "请检查 src/ds/hashtable.cpp [Ch.8] 的渐进式扩容与迁移，"
        "以及 src/storage/kv_store.cpp 是否已将 legacy_map_ 替换为 HMap db_"
    ),
    9: (
        "请确认已将 src/protocol/binary_protocol.cpp 切换到 Ch.9-14 TLV 分支，"
        "并完成 out_* / response_begin / response_end 与 src/storage/kv_store.cpp 中的 do_request 与 keys [Ch.9]"
    ),
    11: (
        "请检查 src/ds/avl.cpp [Ch.10]、src/ds/zset.cpp [Ch.11] 与 "
        "src/storage/kv_store.cpp 中的 zadd/zrem/zscore/zquery 及类型检查逻辑"
    ),
    12: (
        "请检查 src/ds/dlist.hpp 与 src/net/event_loop.cpp 中的 idle_list_ / "
        "next_timer_ms / process_timers 空闲连接超时清理逻辑 [Ch.12]"
    ),
    13: (
        "请检查 src/ds/heap.cpp、src/storage/kv_store.cpp 中的 pexpire/pttl/"
        "next_ttl_ms/process_expired_keys 及 src/net/event_loop.cpp 中的定时驱动 [Ch.13]"
    ),
    14: (
        "请检查 src/runtime/thread_pool.cpp 与 src/storage/kv_store.cpp 中"
        "超过 k_large_container_size(1000) 阈值时的大容器异步销毁逻辑 [Ch.14]"
    ),
}

UNIT_TARGETS = ["hashtable", "avl", "zset", "heap", "thread_pool"]

# ============================================================================
# 终端彩色输出工具
# ============================================================================
USE_COLOR = sys.stdout.isatty() and ("NO_COLOR" not in os.environ)


def _c(code: str, text: str) -> str:
    if not USE_COLOR:
        return text
    return f"\033[{code}m{text}\033[0m"


def green(text: str) -> str:
    return _c("32;1", text)


def red(text: str) -> str:
    return _c("31;1", text)


def yellow(text: str) -> str:
    return _c("33;1", text)


def cyan(text: str) -> str:
    return _c("36;1", text)


class CheckError(Exception):
    """封装带有清晰中文诊断信息的断言失败异常。"""

    def __init__(
        self,
        case_name: str,
        expected: str,
        actual: str,
        extra_hint: Optional[str] = None,
    ) -> None:
        super().__init__(f"{case_name}: 预期 {expected}，实际 {actual}")
        self.case_name = case_name
        self.expected = expected
        self.actual = actual
        self.extra_hint = extra_hint


def ensure(
    cond: bool,
    case_name: str,
    expected: str,
    actual: str,
    extra_hint: Optional[str] = None,
) -> None:
    if not cond:
        raise CheckError(case_name, expected, actual, extra_hint)


# ============================================================================
# 服务端进程托管（自动挑选空闲端口、等待监听就绪、捕获 stderr、优雅退出）
# ============================================================================
def pick_free_port(host: str) -> int:
    """向操作系统临时申请一个本机空闲 TCP 端口（bind 端口 0），避免与已有服务冲突。"""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind((host, 0))
        return int(s.getsockname()[1])


class ServerRunner:
    """服务端进程托管器：自动拉起 server、异步消费 stdout/stderr、等待监听就绪并优雅回收。"""

    def __init__(
        self,
        server_path: str,
        host: str,
        port: int,
        idle_timeout_ms: Optional[int] = None,
        no_spawn: bool = False,
    ) -> None:
        self.server_path = server_path
        self.host = host
        self.port = port
        self.idle_timeout_ms = idle_timeout_ms
        self.no_spawn = no_spawn
        self.proc: Optional[subprocess.Popen] = None
        self._stdout_lines: List[str] = []
        self._stderr_lines: List[str] = []
        self._lock = threading.Lock()
        self._ready_event = threading.Event()
        self._threads: List[threading.Thread] = []

    def _pump_stream(self, stream: Any, bucket: List[str], check_ready: bool) -> None:
        """后台线程持续排空子进程管道，防止管道缓冲区写满阻塞 server，同时监听就绪日志。"""
        try:
            for line in iter(stream.readline, ""):
                with self._lock:
                    bucket.append(line.rstrip("\r\n"))
                if check_ready and "[myredis] listening on" in line:
                    self._ready_event.set()
        finally:
            try:
                stream.close()
            except Exception:
                pass

    def start(self) -> None:
        """启动服务端并阻塞等待 '[myredis] listening on ...'（超时 5 秒）；--no-spawn 时直接跳过。"""
        if self.no_spawn:
            print(cyan(f"[INFO] --no-spawn 模式：直接连接已有服务端 {self.host}:{self.port}"))
            return

        if not os.path.isfile(self.server_path) or not os.access(self.server_path, os.X_OK):
            raise RuntimeError(
                f"找不到可执行服务端：{self.server_path}\n"
                "请先执行编译：cmake -B build && cmake --build build"
            )

        cmd = [self.server_path, "--host", self.host, "--port", str(self.port)]
        if self.idle_timeout_ms is not None:
            cmd.extend(["--idle-timeout-ms", str(self.idle_timeout_ms)])

        print(cyan(f"[INFO] 启动服务端：{' '.join(cmd)}"))
        self.proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )

        t_out = threading.Thread(
            target=self._pump_stream,
            args=(self.proc.stdout, self._stdout_lines, True),
            daemon=True,
        )
        t_err = threading.Thread(
            target=self._pump_stream,
            args=(self.proc.stderr, self._stderr_lines, False),
            daemon=True,
        )
        t_out.start()
        t_err.start()
        self._threads = [t_out, t_err]

        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            if self._ready_event.is_set():
                return
            if self.proc.poll() is not None:
                break
            time.sleep(0.02)

        rc = self.proc.poll()
        stderr_txt = self.get_stderr()
        stdout_txt = self.get_stdout()
        self.stop()
        raise RuntimeError(
            f"服务端启动失败（退出码={rc}），未能在 5 秒内观察到 '[myredis] listening on ...'。\n"
            f"  stdout: {stdout_txt or '(空)'}\n"
            f"  stderr: {stderr_txt or '(空)'}"
        )

    def check_alive(self, case_name: str) -> None:
        """检查被托管的服务端是否依然存活，若中途异常退出（如段错误/ASan 终止）则立即报错。"""
        if self.proc is not None and self.proc.poll() is not None:
            rc = self.proc.returncode
            raise CheckError(
                case_name,
                "服务端保持正常运行",
                f"服务端异常退出（退出码={rc}，可能发生崩溃或 ASan 报错）",
            )

    def get_stderr(self) -> str:
        """返回服务端已输出的标准错误日志（用于测试失败时辅助定位崩溃或 ASan 报告）。"""
        with self._lock:
            return "\n".join(self._stderr_lines).strip()

    def get_stdout(self) -> str:
        """返回服务端已输出的标准输出日志。"""
        with self._lock:
            return "\n".join(self._stdout_lines).strip()

    def stop(self) -> None:
        """向托管服务端发送 SIGTERM 优雅退出（触发 EventLoop::stop 释放资源），超时则强杀。"""
        if self.proc is None:
            return
        if self.proc.poll() is None:
            try:
                self.proc.send_signal(signal.SIGTERM)
                self.proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=2.0)
            except Exception:
                try:
                    self.proc.kill()
                except Exception:
                    pass
        for t in self._threads:
            t.join(timeout=0.5)


# ============================================================================
# 协议编解码与客户端封装（全部整数与浮点数均按小端序 Little-Endian 编解码）
# ============================================================================
def _to_bytes(val: Union[str, bytes]) -> bytes:
    """将字符串按 UTF-8 转为字节串，原始 bytes 原样保留（支持二进制安全测试）。"""
    if isinstance(val, bytes):
        return val
    return val.encode("utf-8")


def encode_echo_frame(payload: bytes) -> bytes:
    """
    编码 Ch.6 Echo 原始帧（小端序）：
      [payload_len: u32][payload: payload_len bytes]
    """
    return struct.pack("<I", len(payload)) + payload


def encode_cmd_frame(args: Sequence[Union[str, bytes]]) -> bytes:
    """
    编码 Ch.7–14 通用请求命令帧（小端序）：
      [outer_len: u32][nstr: u32][len_1: u32][arg_1]...[len_n: u32][arg_n]
    其中 outer_len 为紧随其后的消息体总字节数（不含 outer_len 自身 4 字节）。
    """
    bargs = [_to_bytes(a) for a in args]
    parts = [struct.pack("<I", len(bargs))]
    for item in bargs:
        parts.append(struct.pack("<I", len(item)))
        parts.append(item)
    body = b"".join(parts)
    return struct.pack("<I", len(body)) + body


def decode_tlv_value(buf: bytes, pos: int, case_name: str) -> Tuple[Tuple[str, Any], int]:
    """
    从 buf[pos:] 递归解码一个 Ch.9–14 TLV 响应值，返回 ((类型名, 解码值), 下一偏移量)：
      - TAG_NIL (0): [u8]
      - TAG_ERR (1): [u8][code: u32][msg_len: u32][msg bytes]
      - TAG_STR (2): [u8][str_len: u32][str bytes]
      - TAG_INT (3): [u8][val: i64]
      - TAG_DBL (4): [u8][val: f64]
      - TAG_ARR (5): [u8][n: u32][elem_0]...[elem_{n-1}]（递归嵌套）
    """
    ensure(
        pos < len(buf),
        case_name,
        "完整的 TLV 响应载荷",
        f"TLV 载荷被意外截断（pos={pos}, len={len(buf)}, hex={buf[:32].hex()}）",
        "请检查 response_end 是否正确回填外层 4 字节总长度，以及是否已切换到 Ch.9-14 TLV 分支。",
    )
    tag = buf[pos]
    pos += 1

    if tag == TAG_NIL:
        return ("nil", None), pos

    if tag == TAG_ERR:
        ensure(
            pos + 8 <= len(buf),
            case_name,
            "TAG_ERR 包含 4 字节 code 和 4 字节 msg 长度",
            f"剩余字节不足（剩余 {len(buf) - pos} 字节）",
        )
        code, msg_len = struct.unpack_from("<II", buf, pos)
        pos += 8
        ensure(
            pos + msg_len <= len(buf),
            case_name,
            f"TAG_ERR 消息体长度 {msg_len}",
            f"载荷剩余仅 {len(buf) - pos} 字节",
        )
        msg = buf[pos : pos + msg_len]
        pos += msg_len
        return ("err", (code, msg)), pos

    if tag == TAG_STR:
        ensure(
            pos + 4 <= len(buf),
            case_name,
            "TAG_STR 包含 4 字节长度",
            f"剩余字节不足（剩余 {len(buf) - pos} 字节）",
        )
        (s_len,) = struct.unpack_from("<I", buf, pos)
        pos += 4
        ensure(
            pos + s_len <= len(buf),
            case_name,
            f"TAG_STR 字符串长度 {s_len}",
            f"载荷剩余仅 {len(buf) - pos} 字节",
        )
        s = buf[pos : pos + s_len]
        pos += s_len
        return ("str", s), pos

    if tag == TAG_INT:
        ensure(
            pos + 8 <= len(buf),
            case_name,
            "TAG_INT 包含 8 字节 int64",
            f"剩余字节不足（剩余 {len(buf) - pos} 字节）",
        )
        (val,) = struct.unpack_from("<q", buf, pos)
        pos += 8
        return ("int", val), pos

    if tag == TAG_DBL:
        ensure(
            pos + 8 <= len(buf),
            case_name,
            "TAG_DBL 包含 8 字节 IEEE754 double",
            f"剩余字节不足（剩余 {len(buf) - pos} 字节）",
        )
        (val,) = struct.unpack_from("<d", buf, pos)
        pos += 8
        return ("dbl", val), pos

    if tag == TAG_ARR:
        ensure(
            pos + 4 <= len(buf),
            case_name,
            "TAG_ARR 包含 4 字节元素计数",
            f"剩余字节不足（剩余 {len(buf) - pos} 字节）",
        )
        (n,) = struct.unpack_from("<I", buf, pos)
        pos += 4
        elems: List[Tuple[str, Any]] = []
        for _ in range(n):
            elem, pos = decode_tlv_value(buf, pos, case_name)
            elems.append(elem)
        return ("arr", elems), pos

    raise CheckError(
        case_name,
        "合法 TLV Tag（0=NIL, 1=ERR, 2=STR, 3=INT, 4=DBL, 5=ARR）",
        f"收到非法 Tag 字节 {tag}（原始载荷前 24 字节 hex={buf[:24].hex()}）",
        "若当前服务端仍运行在 Ch.6 Echo 或 Ch.7-8 V1 分支，请在 src/protocol/binary_protocol.cpp 切换至 Ch.9-14 TLV 分支。",
    )


class RedisClient:
    """黑盒测试 TCP 客户端，封装 Echo / V1 / TLV 收发与并发安全 Pipelining。"""

    def __init__(self, host: str, port: int, timeout: float = 5.0) -> None:
        self.host = host
        self.port = port
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        try:
            # 禁用 Nagle 算法，使逐字节半包拆分与延迟测量不被内核合并小包干扰
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def __enter__(self) -> "RedisClient":
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def recv_exact(self, n: int, case_name: str) -> bytes:
        """
        从 TCP 字节流循环读取直到精确凑齐 n 字节。
        TCP 是流式协议，单次 sock.recv() 可能只返回部分数据，必须循环累加；
        若对端关闭（返回 b''）或超时则抛出带中文排查信息的 CheckError。
        """
        chunks = bytearray()
        while len(chunks) < n:
            try:
                part = self.sock.recv(n - len(chunks))
            except socket.timeout as exc:
                raise CheckError(
                    case_name,
                    f"及时收到 {n} 字节响应数据",
                    f"读取超时（已收到 {len(chunks)}/{n} 字节）",
                    "请检查服务端是否将响应写入 outgoing 并正确注册了 POLLOUT。",
                ) from exc
            except OSError as exc:
                raise CheckError(
                    case_name,
                    f"正常接收 {n} 字节响应数据",
                    f"连接异常中断：{exc}",
                ) from exc
            if not part:
                raise CheckError(
                    case_name,
                    f"接收 {n} 字节响应数据",
                    f"服务端提前关闭连接（EOF，已收到 {len(chunks)}/{n} 字节）",
                    "请检查协议解析是否误返回 kError 导致服务端主动断连。",
                )
            chunks.extend(part)
        return bytes(chunks)

    def recv_raw_frame(self, case_name: str) -> bytes:
        """读取一条完整的长度前缀响应帧：先读 4 字节小端总长度，再读取对应字节载荷。"""
        hdr = self.recv_exact(4, case_name)
        (length,) = struct.unpack("<I", hdr)
        ensure(
            length <= K_MAX_MSG,
            case_name,
            f"响应帧长度 <= {K_MAX_MSG}",
            f"收到异常帧长度 {length}",
        )
        return self.recv_exact(length, case_name)

    # --- Ch.6 Echo ---
    def echo(self, payload: bytes, case_name: str) -> bytes:
        """发送 Ch.6 Echo 帧 [len][payload]，并读取服务端回显的载荷。"""
        self.sock.sendall(encode_echo_frame(payload))
        return self.recv_raw_frame(case_name)

    # --- Ch.7-8 V1 ---
    def send_cmd(self, args: Sequence[Union[str, bytes]]) -> bytes:
        """编码并发送一条 Ch.7–14 命令请求帧，返回原始发送字节以便后续比对是否误回显。"""
        frame = encode_cmd_frame(args)
        self.sock.sendall(frame)
        return frame

    def recv_v1(self, case_name: str, sent_frame: Optional[bytes] = None) -> Tuple[int, bytes]:
        """
        读取并解析一条 Ch.7–8 V1 响应帧：
          [outer_len: u32][status: u32][data: outer_len - 4 bytes]
        若发现响应体与刚才发送的请求体逐字节相同，说明服务端仍在 Ch.6 Echo 分支，直接给出明确提示。
        """
        payload = self.recv_raw_frame(case_name)
        if sent_frame is not None and payload == sent_frame[4:]:
            raise CheckError(
                case_name,
                "Ch.7-8 V1 响应格式 [status: u32][data]",
                f"服务端原样回显了请求帧（共 {len(payload)} 字节）",
                "检测到服务端仍处于 Ch.6 Echo 模式！请打开 src/protocol/binary_protocol.cpp 切换至 Ch.7-8 分支。",
            )
        ensure(
            len(payload) >= 4,
            case_name,
            "V1 响应载荷至少包含 4 字节 status",
            f"收到载荷仅 {len(payload)} 字节（hex={payload.hex()}）",
        )
        (status,) = struct.unpack_from("<I", payload, 0)
        data = payload[4:]
        ensure(
            status in (RES_OK, RES_ERR, RES_NX),
            case_name,
            "合法 V1 状态码（0=RES_OK, 1=RES_ERR, 2=RES_NX）",
            f"收到未知状态码 {status}（data_len={len(data)}）",
        )
        return status, data

    def cmd_v1(self, args: Sequence[Union[str, bytes]], case_name: str) -> Tuple[int, bytes]:
        """以 V1 协议发送一条命令并同步接收解析 (status, data)。"""
        sent = self.send_cmd(args)
        return self.recv_v1(case_name, sent_frame=sent)

    # --- Ch.9-14 TLV ---
    def recv_tlv(self, case_name: str, sent_frame: Optional[bytes] = None) -> Tuple[str, Any]:
        """
        读取并解析一条 Ch.9–14 TLV 响应帧：
          [outer_len: u32][TLV payload]
        同时校验解析必须恰好耗尽整帧载荷（无截断、无尾部残留垃圾字节）。
        """
        payload = self.recv_raw_frame(case_name)
        if sent_frame is not None and payload == sent_frame[4:]:
            raise CheckError(
                case_name,
                "Ch.9-14 TLV 响应格式",
                f"服务端原样回显了请求帧（共 {len(payload)} 字节）",
                "检测到服务端仍处于 Ch.6 Echo 模式！请切换 src/protocol/binary_protocol.cpp 到 Ch.9-14 TLV 分支。",
            )
        ensure(
            len(payload) >= 1,
            case_name,
            "非空 TLV 响应载荷",
            "收到空响应帧（0 字节）",
            "请检查 response_begin / response_end 与 do_request 是否已向 out 写入 TLV 序列化结果。",
        )
        val, end_pos = decode_tlv_value(payload, 0, case_name)
        ensure(
            end_pos == len(payload),
            case_name,
            f"TLV 恰好消耗完整响应帧（{len(payload)} 字节）",
            f"解析结束后还残留 {len(payload) - end_pos} 字节未消费",
        )
        return val

    def cmd_tlv(self, args: Sequence[Union[str, bytes]], case_name: str) -> Tuple[str, Any]:
        """以 TLV 协议发送一条命令并同步接收解析后的 (tag_name, value)。"""
        sent = self.send_cmd(args)
        return self.recv_tlv(case_name, sent_frame=sent)

    def pipeline_v1(
        self, cmds: Sequence[Sequence[Union[str, bytes]]], case_name: str
    ) -> List[Tuple[int, bytes]]:
        """
        将多条 V1 命令拼接为连续字节流批量 Pipelining 发送，并按发送顺序逐条读回响应。
        使用独立子线程执行 sendall 同时主线程并行 recv，避免大批量请求写满双向内核缓冲导致死锁。
        """
        frames = [encode_cmd_frame(c) for c in cmds]
        blob = b"".join(frames)
        results: List[Tuple[int, bytes]] = []
        send_err: List[BaseException] = []

        def _sender() -> None:
            try:
                self.sock.sendall(blob)
            except BaseException as exc:
                send_err.append(exc)

        t = threading.Thread(target=_sender, daemon=True)
        t.start()
        for f in frames:
            results.append(self.recv_v1(case_name, sent_frame=f))
        t.join(timeout=5.0)
        if send_err:
            raise CheckError(case_name, "批量发送成功", f"发送线程异常：{send_err[0]}")
        return results

    def pipeline_tlv(
        self, cmds: Sequence[Sequence[Union[str, bytes]]], case_name: str
    ) -> List[Tuple[str, Any]]:
        """将多条 TLV 命令拼接为批量 Pipelining 发送（并发收发防死锁），并按序解析全部响应。"""
        frames = [encode_cmd_frame(c) for c in cmds]
        blob = b"".join(frames)
        results: List[Tuple[str, Any]] = []
        send_err: List[BaseException] = []

        def _sender() -> None:
            try:
                self.sock.sendall(blob)
            except BaseException as exc:
                send_err.append(exc)

        t = threading.Thread(target=_sender, daemon=True)
        t.start()
        for f in frames:
            results.append(self.recv_tlv(case_name, sent_frame=f))
        t.join(timeout=5.0)
        if send_err:
            raise CheckError(case_name, "批量发送成功", f"发送线程异常：{send_err[0]}")
        return results


def make_deterministic_bytes(size: int, seed: int) -> bytes:
    """快速生成确定性伪随机字节序列（兼容 Python 3.7+）。"""
    rng = random.Random(seed)
    chunk_size = min(4096, max(1, size))
    base = bytes(rng.getrandbits(8) for _ in range(chunk_size))
    if size <= chunk_size:
        return base[:size]
    out = bytearray()
    idx = 0
    while len(out) < size:
        shift = (idx * 131) % chunk_size
        out.extend(base[shift:])
        out.extend(base[:shift])
        idx += 1
    return bytes(out[:size])


# ============================================================================
# Ch.6 黑盒测试：事件循环、流式拆包、Pipelining、并发与非法帧防护
# ============================================================================
def run_chapter_6(host: str, port: int, runner: ServerRunner) -> List[str]:
    """Ch.6 黑盒验收：检验非阻塞事件循环与 4 字节小端长度头拆包（Echo 模式）。"""
    passed: List[str] = []

    # 1. 短消息 Echo（含空载荷与二进制内容）
    case = "Ch.6.1 短消息 Echo（含空帧与二进制字节）"
    with RedisClient(host, port) as cli:
        for msg in [b"", b"hello myredis", b"ping\x00\xff\x01pong", "你好世界".encode("utf-8")]:
            got = cli.echo(msg, case)
            ensure(got == msg, case, f"原样回显 {msg!r}", f"收到 {got!r}")
    runner.check_alive(case)
    passed.append(case)

    # 2. 逐字节半包拆分
    case = "Ch.6.2 逐字节半包拆分拼包校验"
    with RedisClient(host, port) as cli:
        payload = b"byte-by-byte-split-frame-verification-0123456789"
        frame = encode_echo_frame(payload)
        for i in range(len(frame)):
            cli.sock.sendall(frame[i : i + 1])
            time.sleep(0.0015)
        got = cli.recv_raw_frame(case)
        ensure(got == payload, case, f"完整回显 {len(payload)} 字节", f"收到 {len(got)} 字节 ({got!r})")
    runner.check_alive(case)
    passed.append(case)

    # 3. 50 条 Pipelining 批量粘包
    case = "Ch.6.3 50 条 Pipelining 批量粘包"
    with RedisClient(host, port) as cli:
        msgs = [f"pipeline-msg-{i:03d}-".encode() + (b"x" * (i * 7)) for i in range(50)]
        blob = b"".join(encode_echo_frame(m) for m in msgs)
        cli.sock.sendall(blob)
        for idx, expected in enumerate(msgs):
            got = cli.recv_raw_frame(case)
            ensure(
                got == expected,
                case,
                f"第 {idx} 条回显匹配（长度 {len(expected)}）",
                f"长度 {len(got)} 不匹配",
            )
    runner.check_alive(case)
    passed.append(case)

    # 4. 512KB 大包跨多轮事件循环（并发读写防 loopback 缓冲区双向写满死锁）
    case = "Ch.6.4 512KB 大包跨多轮事件循环收发"
    big_payload = make_deterministic_bytes(512 * 1024, seed=604)
    big_frame = encode_echo_frame(big_payload)
    with RedisClient(host, port, timeout=10.0) as cli:
        send_err: List[BaseException] = []

        def _send_big() -> None:
            try:
                cli.sock.sendall(big_frame)
            except BaseException as exc:
                send_err.append(exc)

        t = threading.Thread(target=_send_big, daemon=True)
        t.start()
        got = cli.recv_raw_frame(case)
        t.join(timeout=10.0)
        ensure(not send_err, case, "512KB 大包完整发送", f"发送失败：{send_err}")
        ensure(
            len(got) == len(big_payload) and got == big_payload,
            case,
            f"无损回显 {len(big_payload)} 字节",
            f"实际回显 {len(got)} 字节（内容不匹配）",
        )
    runner.check_alive(case)
    passed.append(case)

    # 5. 5 客户端并发交错收发
    case = "Ch.6.5 5 客户端并发交错收发"
    worker_errors: List[str] = []
    err_lock = threading.Lock()

    def _client_worker(cid: int) -> None:
        try:
            with RedisClient(host, port, timeout=8.0) as cli:
                for step in range(20):
                    if step % 5 == 0:
                        # 批量 3 条粘包
                        batch = [
                            f"c{cid}-s{step}-b{k}".encode() + (b"#" * (k * 100 + cid * 13))
                            for k in range(3)
                        ]
                        cli.sock.sendall(b"".join(encode_echo_frame(x) for x in batch))
                        for expected in batch:
                            got = cli.recv_raw_frame(case)
                            ensure(got == expected, case, f"客户端 {cid} 批量回显匹配", "内容错乱或串包")
                    elif step % 7 == 0:
                        # 16KB 中包
                        mid = make_deterministic_bytes(16 * 1024, seed=cid * 100 + step)
                        got = cli.echo(mid, case)
                        ensure(got == mid, case, f"客户端 {cid} 16KB 回显匹配", "内容不匹配")
                    else:
                        # 拆两段半包
                        msg = f"client-{cid}-iter-{step}-hello".encode()
                        frame = encode_echo_frame(msg)
                        cut = min(3, len(frame) - 1)
                        cli.sock.sendall(frame[:cut])
                        time.sleep(0.001)
                        cli.sock.sendall(frame[cut:])
                        got = cli.recv_raw_frame(case)
                        ensure(got == msg, case, f"客户端 {cid} 半包回显匹配", f"收到 {got!r}")
        except BaseException as exc:
            with err_lock:
                worker_errors.append(f"客户端 {cid}: {exc}")

    threads = [threading.Thread(target=_client_worker, args=(i,)) for i in range(5)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(timeout=15.0)
    ensure(not worker_errors, case, "5 个并发客户端全部成功", "; ".join(worker_errors))
    runner.check_alive(case)
    passed.append(case)

    # 6. 超长非法帧（>32MB 长度头）服务端断开且不影响其他客户端
    case = "Ch.6.6 超长非法帧（>32MB）断连隔离"
    with RedisClient(host, port) as healthy_cli:
        # 先验证健康客户端可用
        ensure(healthy_cli.echo(b"before-bad", case) == b"before-bad", case, "b'before-bad'", "回显异常")

        with RedisClient(host, port, timeout=3.0) as bad_cli:
            bad_header = struct.pack("<I", K_MAX_MSG + 1) + b"junk"
            bad_cli.sock.sendall(bad_header)
            closed_by_server = False
            try:
                resp = bad_cli.sock.recv(64)
                if resp == b"":
                    closed_by_server = True
            except (ConnectionResetError, BrokenPipeError):
                closed_by_server = True
            except socket.timeout:
                closed_by_server = False
            ensure(
                closed_by_server,
                case,
                "服务端检测到 len > 32MB 后主动关闭非法连接",
                "非法连接未被关闭或超时无响应",
            )

        # 原有健康客户端与新建客户端均不受影响
        ensure(
            healthy_cli.echo(b"after-bad", case) == b"after-bad",
            case,
            "其他已建立连接继续正常 Echo",
            "原有健康客户端受到波及",
        )
    with RedisClient(host, port) as fresh_cli:
        ensure(
            fresh_cli.echo(b"fresh-ok", case) == b"fresh-ok",
            case,
            "新连接继续正常 Echo",
            "新连接无法通信",
        )
    runner.check_alive(case)
    passed.append(case)

    return passed


# ============================================================================
# Ch.7 黑盒测试：V1 协议与基础 KV 命令（get / set / del）
# ============================================================================
def run_chapter_7(host: str, port: int, runner: ServerRunner) -> List[str]:
    """Ch.7 黑盒验收：检验 V1 协议（[status][data]）下 get/set/del、二进制值与错误码语义。"""
    passed: List[str] = []

    with RedisClient(host, port) as cli:
        # 1. get 不存在的 key -> RES_NX
        case = "Ch.7.1 get 不存在的 key 返回 RES_NX"
        st, data = cli.cmd_v1(["get", "ch7_missing_key"], case)
        ensure(
            st == RES_NX and data == b"",
            case,
            f"(RES_NX={RES_NX}, b'')",
            f"(status={st}, data={data!r})",
        )
        passed.append(case)

        # 2. set / get / 覆盖写
        case = "Ch.7.2 set / get 与覆盖写"
        st, _ = cli.cmd_v1(["set", "ch7_k1", "value_one"], case)
        ensure(st == RES_OK, case, f"RES_OK({RES_OK})", f"status={st}")
        st, data = cli.cmd_v1(["get", "ch7_k1"], case)
        ensure(st == RES_OK and data == b"value_one", case, "(RES_OK, b'value_one')", f"({st}, {data!r})")

        st, _ = cli.cmd_v1(["set", "ch7_k1", "value_two_overwritten"], case)
        ensure(st == RES_OK, case, f"RES_OK({RES_OK})", f"status={st}")
        st, data = cli.cmd_v1(["get", "ch7_k1"], case)
        ensure(
            st == RES_OK and data == b"value_two_overwritten",
            case,
            "(RES_OK, b'value_two_overwritten')",
            f"({st}, {data!r})",
        )
        passed.append(case)

        # 3. 含空格与 \x00 二进制字节的 value
        case = "Ch.7.3 二进制安全 value（含空格与 \\x00）"
        bin_val = b"hello world\x00middle\x00\xff\x01 end"
        st, _ = cli.cmd_v1([b"set", b"ch7_bin", bin_val], case)
        ensure(st == RES_OK, case, "RES_OK", f"status={st}")
        st, data = cli.cmd_v1([b"get", b"ch7_bin"], case)
        ensure(st == RES_OK and data == bin_val, case, f"(RES_OK, {bin_val!r})", f"({st}, {data!r})")
        passed.append(case)

        # 4. 空字符串 value
        case = "Ch.7.4 空字符串 value 存取"
        st, _ = cli.cmd_v1(["set", "ch7_empty", ""], case)
        ensure(st == RES_OK, case, "RES_OK", f"status={st}")
        st, data = cli.cmd_v1(["get", "ch7_empty"], case)
        ensure(st == RES_OK and data == b"", case, "(RES_OK, b'')", f"({st}, {data!r})")
        passed.append(case)

        # 5. del 后变 RES_NX
        case = "Ch.7.5 del 删除后 get 返回 RES_NX"
        st, _ = cli.cmd_v1(["del", "ch7_k1"], case)
        ensure(st == RES_OK, case, "RES_OK", f"status={st}")
        st, data = cli.cmd_v1(["get", "ch7_k1"], case)
        ensure(st == RES_NX and data == b"", case, "(RES_NX, b'')", f"({st}, {data!r})")
        # 删除不存在的 key 也应返回 RES_OK
        st, _ = cli.cmd_v1(["del", "ch7_never_existed"], case)
        ensure(st == RES_OK, case, "RES_OK", f"status={st}")
        passed.append(case)

        # 6. 未知命令与错误参数个数 -> RES_ERR
        case = "Ch.7.6 未知命令与非法参数返回 RES_ERR"
        for bad_cmd in [["foobar", "a"], ["get"], ["set", "only_key"], ["del", "a", "b"]]:
            st, _ = cli.cmd_v1(bad_cmd, case)
            ensure(st == RES_ERR, case, f"命令 {bad_cmd} 返回 RES_ERR({RES_ERR})", f"status={st}")
        passed.append(case)

        # 7. Pipelined KV 组合
        case = "Ch.7.7 Pipelined KV 批量组合"
        pipe_cmds = [
            ["set", "p_a", "111"],
            ["set", "p_b", "222"],
            ["get", "p_a"],
            ["del", "p_a"],
            ["get", "p_a"],
            ["get", "p_b"],
        ]
        resps = cli.pipeline_v1(pipe_cmds, case)
        expected = [
            (RES_OK, b""),
            (RES_OK, b""),
            (RES_OK, b"111"),
            (RES_OK, b""),
            (RES_NX, b""),
            (RES_OK, b"222"),
        ]
        for idx, (got, exp) in enumerate(zip(resps, expected)):
            ensure(
                got == exp,
                case,
                f"第 {idx} 条命令 {pipe_cmds[idx]} 返回 {exp}",
                f"实际返回 {got}",
            )
        passed.append(case)

    runner.check_alive("Ch.7 收尾检查")
    return passed


# ============================================================================
# Ch.8 黑盒测试：2500 键渐进式 Rehash 零丢失验证（V1 协议）
# ============================================================================
def run_chapter_8(host: str, port: int, runner: ServerRunner) -> List[str]:
    """Ch.8 黑盒验收：通过 2500 键批量写入与交错删改查，验证渐进式 Rehash 哈希表零丢失。"""
    passed: List[str] = []
    total = 2500
    batch_size = 100
    ref: Dict[str, bytes] = {}

    with RedisClient(host, port, timeout=10.0) as cli:
        # 1. 批量写入 2500 key 触发多轮渐进式 rehash
        case = "Ch.8.1 批量写入 2500 键触发多轮渐进式 rehash"
        for start in range(0, total, batch_size):
            cmds = []
            for i in range(start, min(start + batch_size, total)):
                k = f"ch8_key_{i:04d}"
                v = f"val_{i:04d}_{i * 7}".encode()
                ref[k] = v
                cmds.append(["set", k, v])
            resps = cli.pipeline_v1(cmds, case)
            for idx, (st, _) in enumerate(resps):
                ensure(st == RES_OK, case, "每条 set 返回 RES_OK", f"批次 {start}+{idx} 返回 status={st}")
        passed.append(case)

        # 2. 全量读取校验 2500 key 零丢失
        case = "Ch.8.2 全量读取 2500 键校验零丢失"
        for start in range(0, total, batch_size):
            keys = [f"ch8_key_{i:04d}" for i in range(start, min(start + batch_size, total))]
            resps = cli.pipeline_v1([["get", k] for k in keys], case)
            for k, (st, data) in zip(keys, resps):
                ensure(
                    st == RES_OK and data == ref[k],
                    case,
                    f"{k} -> (RES_OK, {ref[k]!r})",
                    f"({st}, {data!r})",
                )
        passed.append(case)

        # 3. 边删一半（偶数键）边覆盖写（部分奇数键）边查
        case = "Ch.8.3 交错删除一半 + 覆盖写 + 实时查询"
        for start in range(0, total, batch_size):
            cmds: List[List[Union[str, bytes]]] = []
            checks: List[Tuple[str, Tuple[int, bytes]]] = []
            for i in range(start, min(start + batch_size, total)):
                k = f"ch8_key_{i:04d}"
                if i % 2 == 0:
                    cmds.append(["del", k])
                    checks.append((f"del {k}", (RES_OK, b"")))
                    ref.pop(k, None)
                    cmds.append(["get", k])
                    checks.append((f"get {k}(已删)", (RES_NX, b"")))
                else:
                    if i % 3 == 0:
                        new_v = f"updated_{i:04d}".encode()
                        ref[k] = new_v
                        cmds.append(["set", k, new_v])
                        checks.append((f"set {k}(覆盖)", (RES_OK, b"")))
                    cmds.append(["get", k])
                    checks.append((f"get {k}", (RES_OK, ref[k])))
            resps = cli.pipeline_v1(cmds, case)
            for (desc, exp), got in zip(checks, resps):
                ensure(got == exp, case, f"{desc} -> {exp}", f"实际 {got}")
        passed.append(case)

        # 4. 最终全量复核 2500 键状态
        case = "Ch.8.4 最终全量复核全部 2500 键状态"
        for start in range(0, total, batch_size):
            keys = [f"ch8_key_{i:04d}" for i in range(start, min(start + batch_size, total))]
            resps = cli.pipeline_v1([["get", k] for k in keys], case)
            for k, (st, data) in zip(keys, resps):
                if k in ref:
                    ensure(
                        st == RES_OK and data == ref[k],
                        case,
                        f"存活键 {k} -> (RES_OK, {ref[k]!r})",
                        f"({st}, {data!r})",
                    )
                else:
                    ensure(
                        st == RES_NX and data == b"",
                        case,
                        f"已删键 {k} -> (RES_NX, b'')",
                        f"({st}, {data!r})",
                    )
        passed.append(case)

    runner.check_alive("Ch.8 收尾检查")
    return passed


# ============================================================================
# Ch.9 黑盒测试：TLV 序列化协议与 keys 命令
# ============================================================================
def run_chapter_9(host: str, port: int, runner: ServerRunner) -> List[str]:
    """Ch.9 黑盒验收：检验 TLV 序列化各类型（NIL/ERR/STR/INT/ARR）及 keys 全量遍历命令。"""
    passed: List[str] = []

    with RedisClient(host, port) as cli:
        # 1. TLV 基础类型校验（NIL / STR / INT / ERR）
        case = "Ch.9.1 TLV 响应类型校验（NIL / STR / INT / ERR）"
        r = cli.cmd_tlv(["get", "ch9_no_such_key"], case)
        ensure(r == ("nil", None), case, "('nil', None)", str(r))

        r = cli.cmd_tlv(["set", "ch9_k1", "hello_tlv"], case)
        ensure(r == ("nil", None), case, "set 返回 ('nil', None)", str(r))

        r = cli.cmd_tlv(["get", "ch9_k1"], case)
        ensure(r == ("str", b"hello_tlv"), case, "('str', b'hello_tlv')", str(r))

        r = cli.cmd_tlv(["del", "ch9_k1"], case)
        ensure(r == ("int", 1), case, "del 存在键返回 ('int', 1)", str(r))

        r = cli.cmd_tlv(["del", "ch9_k1"], case)
        ensure(r == ("int", 0), case, "del 不存在键返回 ('int', 0)", str(r))

        r = cli.cmd_tlv(["unknown_cmd_ch9", "x"], case)
        ensure(
            r[0] == "err" and r[1][0] != 0 and len(r[1][1]) > 0,
            case,
            "未知命令返回 ('err', (非零 code, 非空 msg))",
            str(r),
        )
        passed.append(case)

        # 2. keys 命令全量与删除后同步校验（ARR of STR）
        case = "Ch.9.2 keys 命令返回 TAG_ARR 与删除后同步校验"
        # 先写入 15 个键
        expected_keys = {f"ch9_arr_key_{i:02d}".encode() for i in range(15)}
        for k in sorted(expected_keys):
            r = cli.cmd_tlv(["set", k, b"v_" + k], case)
            ensure(r == ("nil", None), case, "set 返回 NIL", str(r))

        r = cli.cmd_tlv(["keys"], case)
        ensure(r[0] == "arr", case, "keys 返回 TAG_ARR", str(r))
        got_keys = set()
        for elem in r[1]:
            ensure(elem[0] == "str", case, "keys 数组元素全部为 TAG_STR", str(elem))
            got_keys.add(elem[1])
        ensure(
            expected_keys.issubset(got_keys),
            case,
            f"keys 包含全部写入的 {len(expected_keys)} 个键",
            f"缺失键：{sorted(expected_keys - got_keys)[:5]}",
        )
        # 如果是新启动的独占服务端，应该精确相等（无多余未知键）
        if not runner.no_spawn:
            ensure(
                got_keys == expected_keys,
                case,
                f"keys 精确包含 {len(expected_keys)} 个键",
                f"实际返回 {len(got_keys)} 个键",
            )

        # 删除其中 7 个键后再查 keys
        to_delete = sorted(expected_keys)[:7]
        for k in to_delete:
            r = cli.cmd_tlv(["del", k], case)
            ensure(r == ("int", 1), case, f"del {k!r} 返回 INT(1)", str(r))
            expected_keys.remove(k)

        r = cli.cmd_tlv(["keys"], case)
        ensure(r[0] == "arr", case, "删除后 keys 返回 TAG_ARR", str(r))
        got_after = {e[1] for e in r[1] if e[0] == "str"}
        for deleted_k in to_delete:
            ensure(deleted_k not in got_after, case, f"已删键 {deleted_k!r} 不再出现在 keys 中", "仍出现在结果中")
        ensure(
            expected_keys.issubset(got_after),
            case,
            f"剩余 {len(expected_keys)} 个键均仍在 keys 中",
            f"缺失：{sorted(expected_keys - got_after)[:5]}",
        )
        passed.append(case)

    runner.check_alive("Ch.9 收尾检查")
    return passed


# ============================================================================
# Ch.11 黑盒测试：有序集合 ZSet（zadd / zrem / zscore / zquery）
# ============================================================================
def parse_zquery_pairs(resp: Tuple[str, Any], case_name: str) -> List[Tuple[bytes, float]]:
    """解析 zquery 的 TLV 数组响应，校验其严格遵循 [STR(name), DBL(score), ...] 交替布局。"""
    ensure(resp[0] == "arr", case_name, "zquery 返回 TAG_ARR", str(resp))
    elems = resp[1]
    ensure(
        len(elems) % 2 == 0,
        case_name,
        "zquery 返回偶数长度数组 [STR(name), DBL(score), ...]",
        f"实际数组长度={len(elems)}",
    )
    pairs: List[Tuple[bytes, float]] = []
    for i in range(0, len(elems), 2):
        k_elem, s_elem = elems[i], elems[i + 1]
        ensure(
            k_elem[0] == "str" and s_elem[0] == "dbl",
            case_name,
            f"索引 {i},{i + 1} 为 (TAG_STR, TAG_DBL)",
            f"实际为 ({k_elem[0]}, {s_elem[0]})",
        )
        pairs.append((k_elem[1], float(s_elem[1])))
    return pairs


def assert_zquery_match(
    actual: List[Tuple[bytes, float]],
    expected: List[Tuple[bytes, float]],
    case_name: str,
) -> None:
    """逐项比对 zquery 实际结果与期望列表（成员名精确相等，浮点分值使用 1e-9 容差）。"""
    ensure(
        len(actual) == len(expected),
        case_name,
        f"zquery 返回 {len(expected)} 对元素",
        f"实际返回 {len(actual)} 对元素（actual={actual[:6]}）",
    )
    for idx, ((an, asc), (en, esc)) in enumerate(zip(actual, expected)):
        ensure(
            an == en and math.isclose(asc, esc, rel_tol=1e-9, abs_tol=1e-9),
            case_name,
            f"第 {idx} 项为 ({en!r}, {esc})",
            f"实际为 ({an!r}, {asc})",
        )


def run_chapter_11(host: str, port: int, runner: ServerRunner) -> List[str]:
    """Ch.11 黑盒验收：检验 ZSet 增删查、同分字典序、zquery 正负偏移、类型冲突及 300 成员压测。"""
    passed: List[str] = []

    with RedisClient(host, port, timeout=10.0) as cli:
        # 1. zadd 新增/更新、zscore 浮点校验、zrem
        case = "Ch.11.1 zadd 新增/更新、zscore 浮点与 zrem"
        ensure(
            cli.cmd_tlv(["zadd", "z_basic", "1.5", "alice"], case) == ("int", 1),
            case,
            "首次 zadd 返回 INT(1)",
            "返回值不符",
        )
        ensure(
            cli.cmd_tlv(["zadd", "z_basic", "3.25", "alice"], case) == ("int", 0),
            case,
            "更新已有成员 zadd 返回 INT(0)",
            "返回值不符",
        )
        r = cli.cmd_tlv(["zscore", "z_basic", "alice"], case)
        ensure(
            r[0] == "dbl" and math.isclose(r[1], 3.25, rel_tol=1e-9, abs_tol=1e-9),
            case,
            "zscore 返回 DBL(3.25)",
            str(r),
        )
        ensure(
            cli.cmd_tlv(["zscore", "z_basic", "ghost"], case) == ("nil", None),
            case,
            "不存在成员 zscore 返回 NIL",
            "返回值不符",
        )
        ensure(
            cli.cmd_tlv(["zscore", "no_such_zset", "alice"], case) == ("nil", None),
            case,
            "不存在键 zscore 返回 NIL",
            "返回值不符",
        )
        ensure(
            cli.cmd_tlv(["zrem", "z_basic", "alice"], case) == ("int", 1),
            case,
            "zrem 已存在成员返回 INT(1)",
            "返回值不符",
        )
        ensure(
            cli.cmd_tlv(["zrem", "z_basic", "alice"], case) == ("int", 0),
            case,
            "重复 zrem 返回 INT(0)",
            "返回值不符",
        )
        ensure(
            cli.cmd_tlv(["zscore", "z_basic", "alice"], case) == ("nil", None),
            case,
            "zrem 后 zscore 返回 NIL",
            "返回值不符",
        )
        passed.append(case)

        # 2. 同分按 name 字典序与 zquery 正负 offset / limit
        case = "Ch.11.2 同分字典序与 zquery 正负 offset / limit"
        items = [
            (10.0, b"b"),
            (10.0, b"aa"),
            (10.0, b"a"),
            (10.0, b"ab"),
            (5.0, b"z"),
            (20.0, b"m"),
        ]
        for sc, name in items:
            r = cli.cmd_tlv(["zadd", "z_order", str(sc), name], case)
            ensure(r == ("int", 1), case, f"zadd {name!r} 返回 INT(1)", str(r))

        full_expected = [
            (b"z", 5.0),
            (b"a", 10.0),
            (b"aa", 10.0),
            (b"ab", 10.0),
            (b"b", 10.0),
            (b"m", 20.0),
        ]
        got = parse_zquery_pairs(cli.cmd_tlv(["zquery", "z_order", "-100", "", "0", "100"], case), case)
        assert_zquery_match(got, full_expected, case)

        # 正 offset + limit
        got = parse_zquery_pairs(cli.cmd_tlv(["zquery", "z_order", "10", "a", "2", "2"], case), case)
        assert_zquery_match(got, [(b"ab", 10.0), (b"b", 10.0)], case)

        # 负 offset + limit
        got = parse_zquery_pairs(cli.cmd_tlv(["zquery", "z_order", "10", "b", "-2", "3"], case), case)
        assert_zquery_match(got, [(b"aa", 10.0), (b"ab", 10.0), (b"b", 10.0)], case)

        # 越界负 offset 返回空数组
        got = parse_zquery_pairs(cli.cmd_tlv(["zquery", "z_order", "5", "z", "-3", "10"], case), case)
        assert_zquery_match(got, [], case)

        # limit = 0 返回空数组
        got = parse_zquery_pairs(cli.cmd_tlv(["zquery", "z_order", "-100", "", "0", "0"], case), case)
        assert_zquery_match(got, [], case)
        passed.append(case)

        # 3. 类型冲突报错（string 与 zset 混用）
        case = "Ch.11.3 类型冲突报错（string 与 zset 混用）"
        ensure(cli.cmd_tlv(["set", "plain_str", "hello"], case) == ("nil", None), case, "set 返回 NIL", "失败")
        for bad_cmd in [
            ["zadd", "plain_str", "1.0", "m"],
            ["zscore", "plain_str", "m"],
            ["zrem", "plain_str", "m"],
            ["zquery", "plain_str", "0", "", "0", "10"],
            ["get", "z_order"],
        ]:
            r = cli.cmd_tlv(bad_cmd, case)
            ensure(
                r[0] == "err" and r[1][0] == ERR_BAD_TYP,
                case,
                f"命令 {bad_cmd} 返回 ERR_BAD_TYP({ERR_BAD_TYP})",
                str(r),
            )
        passed.append(case)

        # 4. 300 成员随机增删改查有序性压测
        case = "Ch.11.4 300 成员随机增删改查有序性压测"
        rng = random.Random(20241111)
        zkey = "z_stress_300"
        model: Dict[bytes, float] = {}

        # 先铺底 300 个成员（含大量同分）
        init_cmds = []
        for i in range(300):
            name = f"u_{i:03d}".encode()
            score = rng.randint(-30, 30) * 0.5
            model[name] = score
            init_cmds.append(["zadd", zkey, f"{score}", name])
        for start in range(0, len(init_cmds), 100):
            resps = cli.pipeline_tlv(init_cmds[start : start + 100], case)
            for r in resps:
                ensure(r == ("int", 1), case, "铺底 zadd 返回 INT(1)", str(r))

        # 300 步随机更新/新增/删除/zscore
        for step in range(300):
            idx = rng.randint(0, 349)
            name = f"u_{idx:03d}".encode()
            op = rng.randint(0, 99)
            if op < 55:
                sc = rng.randint(-30, 30) * 0.5
                exp_ret = 0 if name in model else 1
                r = cli.cmd_tlv(["zadd", zkey, f"{sc}", name], case)
                ensure(r == ("int", exp_ret), case, f"第 {step} 步 zadd 返回 INT({exp_ret})", str(r))
                model[name] = sc
            elif op < 80:
                exp_ret = 1 if name in model else 0
                r = cli.cmd_tlv(["zrem", zkey, name], case)
                ensure(r == ("int", exp_ret), case, f"第 {step} 步 zrem 返回 INT({exp_ret})", str(r))
                model.pop(name, None)
            else:
                r = cli.cmd_tlv(["zscore", zkey, name], case)
                if name not in model:
                    ensure(r == ("nil", None), case, "zscore 不存在成员返回 NIL", str(r))
                else:
                    ensure(
                        r[0] == "dbl" and math.isclose(r[1], model[name], rel_tol=1e-9, abs_tol=1e-9),
                        case,
                        f"zscore 返回 {model[name]}",
                        str(r),
                    )

        # 全量有序性 + 20 组随机 zquery 校验
        ordered = sorted([(sc, nm) for nm, sc in model.items()])
        got_all = parse_zquery_pairs(cli.cmd_tlv(["zquery", zkey, "-1e9", "", "0", "1000"], case), case)
        assert_zquery_match(got_all, [(nm, sc) for sc, nm in ordered], case)

        for _ in range(20):
            qscore = rng.randint(-30, 30) * 0.5
            qname = f"u_{rng.randint(0, 349):03d}".encode()
            offset = rng.randint(-10, 15)
            limit = rng.randint(0, 25)
            # 参考实现：先找第一个 >= (qscore, qname) 的位置，再加 offset 取最多 limit 个
            pos = None
            for i, pair in enumerate(ordered):
                if pair >= (qscore, qname):
                    pos = i
                    break
            exp_slice: List[Tuple[bytes, float]] = []
            if pos is not None and limit > 0:
                start_idx = pos + offset
                if 0 <= start_idx < len(ordered):
                    exp_slice = [(nm, sc) for sc, nm in ordered[start_idx : start_idx + limit]]
            got_slice = parse_zquery_pairs(
                cli.cmd_tlv(["zquery", zkey, f"{qscore}", qname, str(offset), str(limit)], case),
                case,
            )
            assert_zquery_match(got_slice, exp_slice, case)

        passed.append(case)

    runner.check_alive("Ch.11 收尾检查")
    return passed


# ============================================================================
# Ch.12 黑盒测试：空闲连接超时踢出与活跃连接保活
# ============================================================================
def run_chapter_12(host: str, port: int, runner: ServerRunner) -> List[str]:
    """Ch.12 黑盒验收：以 500ms 空闲超时运行 server，验证静默连接被踢出而活跃连接持续保活。"""
    passed: List[str] = []
    if runner.no_spawn:
        print(yellow("[WARN] --no-spawn 模式下请确保目标服务端启动参数包含 --idle-timeout-ms 500"))

    # 1. 静默连接超时主动关闭 & 活跃连接持续保活（并发同时验证）
    case_idle = "Ch.12.1 静默连接超时（500ms）后被服务端主动关闭"
    case_active = "Ch.12.2 持续收发请求的活跃连接不被误踢"

    active_errors: List[str] = []
    stop_active = threading.Event()

    def _active_loop() -> None:
        try:
            with RedisClient(host, port, timeout=3.0) as acli:
                i = 0
                start_t = time.monotonic()
                # 持续活跃 1.3 秒（> 2.5 倍 500ms 超时阈值）
                while time.monotonic() - start_t < 1.3 and not stop_active.is_set():
                    val = f"hb_{i}".encode()
                    r1 = acli.cmd_tlv(["set", "__ch12_hb", val], case_active)
                    ensure(r1 == ("nil", None), case_active, "心跳 set 返回 NIL", str(r1))
                    r2 = acli.cmd_tlv(["get", "__ch12_hb"], case_active)
                    ensure(r2 == ("str", val), case_active, f"心跳 get 返回 {val!r}", str(r2))
                    i += 1
                    time.sleep(0.15)
                ensure(i >= 6, case_active, "活跃期间至少完成 6 次交互", f"仅完成 {i} 次")
        except BaseException as exc:
            active_errors.append(str(exc))

    active_thread = threading.Thread(target=_active_loop, daemon=True)
    active_thread.start()

    try:
        with RedisClient(host, port, timeout=2.0) as idle_cli:
            connect_t = time.monotonic()
            # 先确认 180ms 内不会被过早误断
            idle_cli.sock.settimeout(0.18)
            premature_close = False
            try:
                data = idle_cli.sock.recv(16)
                if data == b"":
                    premature_close = True
            except socket.timeout:
                premature_close = False
            except ConnectionResetError:
                premature_close = True
            ensure(
                not premature_close,
                case_idle,
                "静默连接在 180ms 内保持存活（超时阈值 500ms）",
                "连接在 180ms 内就被提前关闭",
            )

            # 等待超时触发断连（最长再等 1.6s）
            idle_cli.sock.settimeout(1.6)
            closed = False
            try:
                data = idle_cli.sock.recv(16)
                if data == b"":
                    closed = True
            except (ConnectionResetError, BrokenPipeError):
                closed = True
            except socket.timeout:
                closed = False

            elapsed = time.monotonic() - connect_t
            ensure(
                closed,
                case_idle,
                "静默超过 500ms 后服务端主动关闭连接（收到 EOF / RST）",
                f"静默等待 {elapsed:.2f}s 后连接依然未关闭",
            )
        passed.append(case_idle)
    finally:
        active_thread.join(timeout=5.0)
        stop_active.set()

    ensure(
        not active_errors,
        case_active,
        "活跃连接持续 1.3s 全部请求正常响应",
        "; ".join(active_errors),
    )
    passed.append(case_active)

    # 3. 断连清理后新建连接依然健康
    case_after = "Ch.12.3 超时清理后服务端仍正常服务新连接"
    with RedisClient(host, port) as cli:
        ensure(cli.cmd_tlv(["set", "ch12_after", "ok"], case_after) == ("nil", None), case_after, "NIL", "失败")
        ensure(
            cli.cmd_tlv(["get", "ch12_after"], case_after) == ("str", b"ok"),
            case_after,
            "('str', b'ok')",
            "失败",
        )
    passed.append(case_after)

    runner.check_alive("Ch.12 收尾检查")
    return passed


# ============================================================================
# Ch.13 黑盒测试：TTL 过期与最小堆定时器（pexpire / pttl）
# ============================================================================
def run_chapter_13(host: str, port: int, runner: ServerRunner) -> List[str]:
    """Ch.13 黑盒验收：检验 pttl/pexpire 语义、TTL 续期与缩短、ZSet 过期及 200 键阶梯过期。"""
    passed: List[str] = []

    with RedisClient(host, port, timeout=10.0) as cli:
        # 1. pttl 三种返回值语义与 pexpire 返回值
        case = "Ch.13.1 pttl（-2 / -1 / >=0）与 pexpire 返回值语义"
        ensure(
            cli.cmd_tlv(["pttl", "ch13_missing"], case) == ("int", -2),
            case,
            "不存在键 pttl 返回 INT(-2)",
            "返回值不符",
        )
        ensure(
            cli.cmd_tlv(["pexpire", "ch13_missing", "500"], case) == ("int", 0),
            case,
            "不存在键 pexpire 返回 INT(0)",
            "返回值不符",
        )
        ensure(cli.cmd_tlv(["set", "ch13_persist", "v"], case) == ("nil", None), case, "NIL", "失败")
        ensure(
            cli.cmd_tlv(["pttl", "ch13_persist"], case) == ("int", -1),
            case,
            "未设过期的键 pttl 返回 INT(-1)",
            "返回值不符",
        )
        passed.append(case)

        # 2. pexpire 到期后自动消失
        case = "Ch.13.2 pexpire 到期后自动消失"
        cli.cmd_tlv(["set", "ch13_short", "bye"], case)
        ensure(
            cli.cmd_tlv(["pexpire", "ch13_short", "250"], case) == ("int", 1),
            case,
            "pexpire 返回 INT(1)",
            "返回值不符",
        )
        r_ttl = cli.cmd_tlv(["pttl", "ch13_short"], case)
        ensure(
            r_ttl[0] == "int" and 0 <= r_ttl[1] <= 350,
            case,
            "刚设置 250ms TTL 时 pttl 在 [0, 350] 内",
            str(r_ttl),
        )
        ensure(cli.cmd_tlv(["get", "ch13_short"], case) == ("str", b"bye"), case, "过期前可读", "读失败")
        time.sleep(0.45)
        ensure(
            cli.cmd_tlv(["get", "ch13_short"], case) == ("nil", None),
            case,
            "过期后 get 返回 NIL",
            "过期键未消失",
        )
        ensure(
            cli.cmd_tlv(["pttl", "ch13_short"], case) == ("int", -2),
            case,
            "过期后 pttl 返回 INT(-2)",
            "返回值不符",
        )
        passed.append(case)

        # 3. 更新已有 TTL（延长与缩短）及 ZSet 过期
        case = "Ch.13.3 更新已有 TTL（续期/缩短）与 ZSet 过期"
        cli.cmd_tlv(["set", "ch13_upd", "keep"], case)
        ensure(cli.cmd_tlv(["pexpire", "ch13_upd", "200"], case) == ("int", 1), case, "INT(1)", "失败")
        # 立即续期为 1200ms
        ensure(cli.cmd_tlv(["pexpire", "ch13_upd", "1200"], case) == ("int", 1), case, "INT(1)", "失败")
        time.sleep(0.35)
        ensure(
            cli.cmd_tlv(["get", "ch13_upd"], case) == ("str", b"keep"),
            case,
            "续期后超过原 200ms 仍应存活",
            "续期未生效，键被提前删除",
        )
        r_ttl = cli.cmd_tlv(["pttl", "ch13_upd"], case)
        ensure(
            r_ttl[0] == "int" and r_ttl[1] > 400,
            case,
            "续期后剩余 TTL > 400ms",
            str(r_ttl),
        )
        # 缩短 TTL 至 150ms
        ensure(cli.cmd_tlv(["pexpire", "ch13_upd", "150"], case) == ("int", 1), case, "INT(1)", "失败")
        time.sleep(0.35)
        ensure(
            cli.cmd_tlv(["get", "ch13_upd"], case) == ("nil", None),
            case,
            "缩短 TTL 后应迅速过期消失",
            "缩短 TTL 未生效",
        )

        # ZSet 设置过期
        cli.cmd_tlv(["zadd", "ch13_zset", "1.0", "m1"], case)
        ensure(cli.cmd_tlv(["pexpire", "ch13_zset", "200"], case) == ("int", 1), case, "INT(1)", "失败")
        time.sleep(0.38)
        ensure(
            cli.cmd_tlv(["zscore", "ch13_zset", "m1"], case) == ("nil", None),
            case,
            "ZSet 过期后 zscore 返回 NIL",
            "ZSet 未过期",
        )
        passed.append(case)

        # 4. 批量 200 key 阶梯过期校验
        case = "Ch.13.4 批量 200 键阶梯过期校验（100 键 250ms + 100 键 1100ms）"
        short_keys = [f"ch13_fast_{i:03d}" for i in range(100)]
        long_keys = [f"ch13_slow_{i:03d}" for i in range(100)]

        setup_cmds: List[List[str]] = []
        for k in short_keys:
            setup_cmds.append(["set", k, "fast"])
        for k in long_keys:
            setup_cmds.append(["set", k, "slow"])
        cli.pipeline_tlv(setup_cmds, case)

        t0 = time.monotonic()
        exp_cmds: List[List[str]] = []
        for k in short_keys:
            exp_cmds.append(["pexpire", k, "250"])
        for k in long_keys:
            exp_cmds.append(["pexpire", k, "1100"])
        resps = cli.pipeline_tlv(exp_cmds, case)
        for r in resps:
            ensure(r == ("int", 1), case, "批量 pexpire 返回 INT(1)", str(r))

        # 第一检查点：~550ms（快组全部过期，慢组全部存活）
        wait1 = 0.55 - (time.monotonic() - t0)
        if wait1 > 0:
            time.sleep(wait1)

        fast_res = cli.pipeline_tlv([["get", k] for k in short_keys], case)
        for k, r in zip(short_keys, fast_res):
            ensure(r == ("nil", None), case, f"快过期键 {k} 在 550ms 时应已消失", str(r))

        slow_res = cli.pipeline_tlv([["get", k] for k in long_keys], case)
        for k, r in zip(long_keys, slow_res):
            ensure(r == ("str", b"slow"), case, f"慢过期键 {k} 在 550ms 时仍应存活", str(r))

        # 第二检查点：~1400ms（慢组全部过期）
        wait2 = 1.40 - (time.monotonic() - t0)
        if wait2 > 0:
            time.sleep(wait2)

        slow_res2 = cli.pipeline_tlv([["get", k] for k in long_keys], case)
        for k, r in zip(long_keys, slow_res2):
            ensure(r == ("nil", None), case, f"慢过期键 {k} 在 1400ms 时应已消失", str(r))
        passed.append(case)

    runner.check_alive("Ch.13 收尾检查")
    return passed


# ============================================================================
# Ch.14 黑盒测试：线程池与大容器（>1000 成员 ZSet）异步删除压测
# ============================================================================
def run_chapter_14(host: str, port: int, runner: ServerRunner) -> List[str]:
    """Ch.14 黑盒验收：构造超阈值（>1000）大 ZSet，验证异步删除与并发读写流畅稳定无崩溃。"""
    passed: List[str] = []

    def populate_big_zset(cli: RedisClient, key: str, count: int, case_name: str) -> None:
        """通过分批 Pipelining 快速构造含 count 个成员的大 ZSet。"""
        batch = 200
        for start in range(0, count, batch):
            cmds = [
                ["zadd", key, f"{i * 0.25}", f"mem_{i:05d}"]
                for i in range(start, min(start + batch, count))
            ]
            resps = cli.pipeline_tlv(cmds, case_name)
            for r in resps:
                ensure(r == ("int", 1), case_name, f"构造大 ZSet {key} 返回 INT(1)", str(r))

    # 1. 构造 2000 成员大 ZSet，并发发送常规命令同时触发 del
    case = "Ch.14.1 2000 成员大 ZSet 异步 del + 并发读写流畅性校验"
    bg_errors: List[str] = []
    bg_ops = [0]
    bg_max_ms = [0.0]
    bg_lock = threading.Lock()
    stop_evt = threading.Event()

    def _bg_worker(wid: int) -> None:
        try:
            with RedisClient(host, port, timeout=5.0) as wcli:
                seq = 0
                while not stop_evt.is_set():
                    k = f"ch14_bg_{wid}_{seq % 16}"
                    v = f"v_{wid}_{seq}".encode()
                    t_s = time.monotonic()
                    r1 = wcli.cmd_tlv(["set", k, v], case)
                    r2 = wcli.cmd_tlv(["get", k], case)
                    dt_ms = (time.monotonic() - t_s) * 1000.0
                    ensure(r1 == ("nil", None), case, "并发 set 返回 NIL", str(r1))
                    ensure(r2 == ("str", v), case, f"并发 get 返回 {v!r}", str(r2))
                    with bg_lock:
                        bg_ops[0] += 2
                        if dt_ms > bg_max_ms[0]:
                            bg_max_ms[0] = dt_ms
                    seq += 1
        except BaseException as exc:
            with bg_lock:
                bg_errors.append(f"并发线程 {wid}: {exc}")

    with RedisClient(host, port, timeout=15.0) as cli:
        populate_big_zset(cli, "big_zset_main", 2000, case)
        # 抽查首尾成员
        r_first = cli.cmd_tlv(["zscore", "big_zset_main", "mem_00000"], case)
        r_last = cli.cmd_tlv(["zscore", "big_zset_main", "mem_01999"], case)
        ensure(r_first[0] == "dbl" and r_last[0] == "dbl", case, "大 ZSet 写入完整", f"{r_first}, {r_last}")

        workers = [threading.Thread(target=_bg_worker, args=(i,), daemon=True) for i in range(3)]
        for w in workers:
            w.start()
        try:
            time.sleep(0.05)
            t_del = time.monotonic()
            r_del = cli.cmd_tlv(["del", "big_zset_main"], case)
            del_ms = (time.monotonic() - t_del) * 1000.0
            ensure(r_del == ("int", 1), case, "del 大 ZSet 返回 INT(1)", str(r_del))
            ensure(
                cli.cmd_tlv(["zscore", "big_zset_main", "mem_00000"], case) == ("nil", None),
                case,
                "del 后立刻查询大 ZSet 返回 NIL",
                "大 ZSet 仍可查到",
            )
            time.sleep(0.25)
        finally:
            stop_evt.set()
            for w in workers:
                w.join(timeout=5.0)

        ensure(not bg_errors, case, "并发常规命令全部成功", "; ".join(bg_errors))
        ensure(bg_ops[0] >= 30, case, "并发期间完成足够常规命令", f"仅完成 {bg_ops[0]} 次")
        print(
            cyan(
                f"       [指标] del 2000 成员耗时 {del_ms:.2f}ms，"
                f"并发常规命令 {bg_ops[0]} 次，单轮(set+get)最大延迟 {bg_max_ms[0]:.2f}ms"
            )
        )
    runner.check_alive(case)
    passed.append(case)

    # 2. 多轮大 ZSet 异步删除（含 del 与 pexpire 过期释放）稳定性压测
    case = "Ch.14.2 多轮大 ZSet 异步释放（del + pexpire）稳定性压测"
    with RedisClient(host, port, timeout=15.0) as cli:
        for round_idx in range(4):
            key = f"big_zset_round_{round_idx}"
            size = 1500 + round_idx * 150
            populate_big_zset(cli, key, size, case)
            if round_idx < 3:
                r = cli.cmd_tlv(["del", key], case)
                ensure(r == ("int", 1), case, f"第 {round_idx + 1} 轮 del {key} 返回 INT(1)", str(r))
            else:
                r = cli.cmd_tlv(["pexpire", key, "150"], case)
                ensure(r == ("int", 1), case, f"第 {round_idx + 1} 轮 pexpire {key} 返回 INT(1)", str(r))
                time.sleep(0.35)
            # 紧接常规命令确认服务健康无内存破坏
            probe_k = f"ch14_probe_{round_idx}"
            ensure(cli.cmd_tlv(["set", probe_k, "alive"], case) == ("nil", None), case, "NIL", "失败")
            ensure(cli.cmd_tlv(["get", probe_k], case) == ("str", b"alive"), case, "b'alive'", "失败")
            ensure(
                cli.cmd_tlv(["zscore", key, "mem_00000"], case) == ("nil", None),
                case,
                f"{key} 已被清理",
                "仍存在残留",
            )
    runner.check_alive(case)
    passed.append(case)

    return passed


# ============================================================================
# C++ 单元测试调度（--unit）
# ============================================================================
def run_unit_tests(unit_arg: str, server_path: str) -> int:
    """根据 --server 所在构建目录定位并执行指定 C++ 数据结构/线程池单元测试二进制。"""
    build_dir = os.path.dirname(os.path.abspath(server_path))
    targets = UNIT_TARGETS if unit_arg == "all" else [unit_arg]

    print(cyan(f"=== 运行 C++ 单元测试（构建目录：{build_dir}）==="))
    failures = 0
    for name in targets:
        exe = os.path.join(build_dir, f"test_{name}")
        if not os.path.isfile(exe) or not os.access(exe, os.X_OK):
            print(red(f"[FAIL] 找不到单元测试可执行文件：{exe}"))
            print("       提示：请先执行编译：cmake -B build && cmake --build build")
            failures += 1
            continue

        print(cyan(f"---> 执行 {exe}"))
        proc = subprocess.run([exe], text=True)
        if proc.returncode == 0:
            print(green(f"[PASS] test_{name}"))
        else:
            print(red(f"[FAIL] test_{name}（退出码={proc.returncode}）"))
            failures += 1

    if failures == 0:
        print(green(f"=== C++ 单元测试全部通过（共 {len(targets)} 项） ==="))
        return 0
    print(red(f"=== C++ 单元测试有 {failures}/{len(targets)} 项未通过 ==="))
    return 1


# ============================================================================
# CLI 入口
# ============================================================================
CHAPTER_RUNNERS = {
    6: run_chapter_6,
    7: run_chapter_7,
    8: run_chapter_8,
    9: run_chapter_9,
    11: run_chapter_11,
    12: run_chapter_12,
    13: run_chapter_13,
    14: run_chapter_14,
}


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="myredis 分章黑盒验收测试与 C++ 单元测试脚本",
        formatter_class=argparse.RawTextHelpFormatter,
    )
    parser.add_argument(
        "--chapter",
        type=int,
        choices=[6, 7, 8, 9, 11, 12, 13, 14],
        help="运行指定章节的黑盒验收测试（Ch.10 AVL 树请使用 --unit avl）",
    )
    parser.add_argument(
        "--unit",
        choices=["hashtable", "avl", "zset", "heap", "thread_pool", "all"],
        help="运行指定 C++ 数据结构/运行时单元测试（默认从 --server 同目录寻找 test_*）",
    )
    parser.add_argument(
        "--server",
        default="./build/server",
        help="服务端可执行文件路径（默认：./build/server）",
    )
    parser.add_argument(
        "--host",
        default="127.0.0.1",
        help="连接/监听主机地址（默认：127.0.0.1）",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=None,
        help="连接/监听端口（默认：自动选择空闲端口；配合 --no-spawn 时默认 1234）",
    )
    parser.add_argument(
        "--no-spawn",
        action="store_true",
        help="不自动拉起/销毁服务端，直接连接已在 --host:--port 运行的进程",
    )
    return parser


def main() -> int:
    parser = build_arg_parser()
    args = parser.parse_args()

    if args.chapter is None and args.unit is None:
        parser.print_help()
        print(
            "\n"
            + yellow(
                "请至少指定 --chapter {6,7,8,9,11,12,13,14} 或 --unit {hashtable,avl,zset,heap,thread_pool,all}。"
            )
        )
        return 2

    overall_rc = 0

    if args.unit is not None:
        unit_rc = run_unit_tests(args.unit, args.server)
        if unit_rc != 0:
            overall_rc = unit_rc

    if args.chapter is not None:
        chapter: int = args.chapter
        port = args.port
        if port is None:
            port = 1234 if args.no_spawn else pick_free_port(args.host)

        idle_ms = 500 if chapter == 12 else None
        runner = ServerRunner(
            server_path=args.server,
            host=args.host,
            port=port,
            idle_timeout_ms=idle_ms,
            no_spawn=args.no_spawn,
        )

        print(cyan(f"=== 开始运行 Ch.{chapter} 黑盒验收测试 ==="))
        try:
            runner.start()
            passed_cases = CHAPTER_RUNNERS[chapter](args.host, port, runner)
            for name in passed_cases:
                print(green(f"[PASS] {name}"))
            print(green(f"=== Ch.{chapter} 全部 {len(passed_cases)} 项测试通过！ ==="))
        except CheckError as exc:
            print(red(f"[FAIL] {exc.case_name}"))
            print(f"  预期: {exc.expected}")
            print(f"  实际: {exc.actual}")
            if exc.extra_hint:
                print(yellow(f"  额外诊断: {exc.extra_hint}"))
            print(yellow(f"  排查建议: {CHAPTER_HINTS[chapter]}"))
            stderr_txt = runner.get_stderr()
            if stderr_txt:
                print(red("  服务端 stderr 输出:"))
                for line in stderr_txt.splitlines():
                    print(f"    {line}")
            overall_rc = 1
        except Exception as exc:
            print(red(f"[FAIL] Ch.{chapter} 执行异常：{exc}"))
            print(yellow(f"  排查建议: {CHAPTER_HINTS[chapter]}"))
            stderr_txt = runner.get_stderr()
            if stderr_txt:
                print(red("  服务端 stderr 输出:"))
                for line in stderr_txt.splitlines():
                    print(f"    {line}")
            overall_rc = 1
        finally:
            runner.stop()

    return overall_rc


if __name__ == "__main__":
    sys.exit(main())
