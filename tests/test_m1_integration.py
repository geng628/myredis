#!/usr/bin/env python3
"""Milestone 1 end-to-end integration test suite for myredis-server & myredis-cli.

Usage:
    python3 tests/test_m1_integration.py
    python3 tests/test_m1_integration.py --server build/myredis-server-asan
    MYREDIS_SERVER=build/myredis-server-asan python3 tests/test_m1_integration.py
"""

from __future__ import annotations

import argparse
import os
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import List, Optional, Tuple

K_MAX_MSG_SIZE = 32 << 20  # 32 MiB
DEFAULT_TIMEOUT = 10.0


def encode_frame(payload: bytes) -> bytes:
    return struct.pack("<I", len(payload)) + payload


def recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks: List[bytes] = []
    remaining = n
    while remaining > 0:
        data = sock.recv(remaining)
        if not data:
            raise EOFError(f"Connection closed with {remaining}/{n} bytes still expected")
        chunks.append(data)
        remaining -= len(data)
    return b"".join(chunks)


def recv_frame(sock: socket.socket) -> bytes:
    header = recv_exact(sock, 4)
    (length,) = struct.unpack("<I", header)
    return recv_exact(sock, length)


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def connect_client(host: str, port: int, timeout: float = DEFAULT_TIMEOUT) -> socket.socket:
    sock = socket.create_connection((host, port), timeout=timeout)
    sock.settimeout(timeout)
    return sock


class ServerHandle:
    """Manages myredis-server subprocess with non-blocking stdout/stderr capture."""

    def __init__(self, server_bin: Path, host: str, port: int) -> None:
        self.server_bin = server_bin
        self.host = host
        self.port = port
        self.proc: Optional[subprocess.Popen[bytes]] = None
        self.stdout_lines: List[str] = []
        self.stderr_lines: List[str] = []
        self._ready_event = threading.Event()
        self._lock = threading.Lock()
        self._threads: List[threading.Thread] = []

    def _drain(self, stream, target: List[str], check_ready: bool) -> None:
        try:
            for raw in iter(stream.readline, b""):
                line = raw.decode("utf-8", errors="replace")
                with self._lock:
                    target.append(line)
                if check_ready and "listening" in line.lower():
                    self._ready_event.set()
        finally:
            stream.close()

    def start(self, startup_timeout: float = 5.0) -> None:
        cmd = [str(self.server_bin), "--bind", self.host, "--port", str(self.port)]
        self.proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        assert self.proc.stdout is not None and self.proc.stderr is not None

        t_out = threading.Thread(
            target=self._drain, args=(self.proc.stdout, self.stdout_lines, True), daemon=True
        )
        t_err = threading.Thread(
            target=self._drain, args=(self.proc.stderr, self.stderr_lines, False), daemon=True
        )
        t_out.start()
        t_err.start()
        self._threads = [t_out, t_err]

        deadline = time.monotonic() + startup_timeout
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                self._join_readers(1.0)
                raise RuntimeError(
                    f"Server exited early with code {self.proc.returncode}\n"
                    f"stdout:\n{self.get_stdout()}\nstderr:\n{self.get_stderr()}"
                )
            if self._ready_event.is_set():
                return
            # Fallback TCP probe in case stdout wording differs
            try:
                with socket.create_connection((self.host, self.port), timeout=0.1):
                    return
            except OSError:
                time.sleep(0.02)

        raise TimeoutError(
            f"Server did not become ready within {startup_timeout}s\n"
            f"stdout:\n{self.get_stdout()}\nstderr:\n{self.get_stderr()}"
        )

    def _join_readers(self, timeout: float = 2.0) -> None:
        for t in self._threads:
            t.join(timeout=timeout)

    def get_stdout(self) -> str:
        with self._lock:
            return "".join(self.stdout_lines)

    def get_stderr(self) -> str:
        with self._lock:
            return "".join(self.stderr_lines)

    def terminate_gracefully(self, timeout: float = 1.0) -> Tuple[int, float]:
        assert self.proc is not None
        t0 = time.monotonic()
        self.proc.send_signal(signal.SIGTERM)
        rc = self.proc.wait(timeout=timeout)
        elapsed = time.monotonic() - t0
        self._join_readers(2.0)
        return rc, elapsed

    def force_cleanup(self) -> None:
        if self.proc is not None and self.proc.poll() is None:
            self.proc.kill()
            try:
                self.proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                pass
        self._join_readers(1.0)


def test_basic_ping_and_echo(host: str, port: int) -> None:
    with connect_client(host, port) as sock:
        # PING -> PONG
        sock.sendall(encode_frame(b"PING"))
        resp = recv_frame(sock)
        assert resp == b"PONG", f"Expected b'PONG', got {resp!r}"

        # Plain echo
        sock.sendall(encode_frame(b"hello world"))
        resp = recv_frame(sock)
        assert resp == b"echo: hello world", f"Expected echo response, got {resp!r}"

        # Empty payload
        sock.sendall(encode_frame(b""))
        resp = recv_frame(sock)
        assert resp == b"echo: ", f"Expected b'echo: ', got {resp!r}"

        # Binary payload with embedded NUL bytes
        binary = bytes(range(256))
        sock.sendall(encode_frame(binary))
        resp = recv_frame(sock)
        assert resp == b"echo: " + binary, "Binary payload mismatch"


def test_extreme_half_packet_byte_by_byte(host: str, port: int) -> None:
    with connect_client(host, port) as sock:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

        frames = [
            (b"PING", b"PONG"),
            (b"byte-by-byte-reassembly-test-12345", b"echo: byte-by-byte-reassembly-test-12345"),
        ]
        wire = b"".join(encode_frame(req) for req, _ in frames)

        # Trickle 1 byte at a time with tiny intervals to force severe TCP fragmentation
        for b in wire:
            sock.sendall(bytes([b]))
            time.sleep(0.002)

        for req, expected in frames:
            resp = recv_frame(sock)
            assert resp == expected, f"Trickle test failed for {req!r}: got {resp!r}"


def test_sticky_pipelining_200(host: str, port: int) -> None:
    count = 200
    requests: List[Tuple[bytes, bytes]] = []
    for i in range(count):
        if i % 10 == 0:
            requests.append((b"PING", b"PONG"))
        else:
            msg = f"pipeline-msg-{i:04d}-{'x' * (i % 37)}".encode("ascii")
            requests.append((msg, b"echo: " + msg))

    blob = b"".join(encode_frame(req) for req, _ in requests)

    with connect_client(host, port) as sock:
        sock.sendall(blob)
        for idx, (_, expected) in enumerate(requests):
            resp = recv_frame(sock)
            assert resp == expected, (
                f"Pipeline response mismatch at index {idx}: "
                f"expected {expected!r}, got {resp!r}"
            )


def test_large_frame_1mib(host: str, port: int) -> None:
    size = 1024 * 1024  # 1 MiB
    # Deterministic varied byte pattern so corruption/offset bugs cannot hide
    pattern = bytes((i * 31 + 7) & 0xFF for i in range(251))
    payload = (pattern * (size // len(pattern) + 1))[:size]
    expected = b"echo: " + payload

    with connect_client(host, port, timeout=15.0) as sock:
        # 1) Single 1 MiB frame (concurrent send/recv thread avoids loopback buffer stall)
        send_err: List[BaseException] = []

        def sender(data: bytes) -> None:
            try:
                sock.sendall(data)
            except BaseException as exc:
                send_err.append(exc)

        wire = encode_frame(payload) + encode_frame(b"PING")
        t = threading.Thread(target=sender, args=(wire,))
        t.start()

        resp1 = recv_frame(sock)
        resp2 = recv_frame(sock)
        t.join(timeout=15.0)

        assert not send_err, f"Sender error during 1 MiB test: {send_err[0]}"
        assert len(resp1) == len(expected), f"1 MiB len mismatch: {len(resp1)} vs {len(expected)}"
        assert resp1 == expected, "1 MiB payload content mismatch"
        assert resp2 == b"PONG", f"Follow-up PING failed after 1 MiB frame: {resp2!r}"

    # 2) Multi-frame large pipeline (6 x 1 MiB > 4 MiB kOutgoingHighWater) with delayed reader
    #    and half-close (SHUT_WR) to stress POLLOUT, outgoing backpressure, and drain-on-EOF.
    chunk_size = 1024 * 1024
    large_msgs = [bytes([(i * 53 + 11) & 0xFF]) * chunk_size for i in range(6)]
    blob = b"".join(encode_frame(m) for m in large_msgs)

    with connect_client(host, port, timeout=20.0) as sock:
        send_err2: List[BaseException] = []

        def sender2() -> None:
            try:
                sock.sendall(blob)
                sock.shutdown(socket.SHUT_WR)
            except BaseException as exc:
                send_err2.append(exc)

        t2 = threading.Thread(target=sender2)
        t2.start()

        # Brief pause so server outgoing buffer builds up past 4 MiB high-water mark
        time.sleep(0.05)

        for idx, msg in enumerate(large_msgs):
            resp = recv_frame(sock)
            assert resp == b"echo: " + msg, f"1 MiB pipelined frame {idx} mismatch"

        # After draining all responses on a half-closed socket, server should close cleanly
        eof = sock.recv(64)
        assert eof == b"", f"Expected EOF after half-closed drain, got {len(eof)} bytes"

        t2.join(timeout=20.0)
        assert not send_err2, f"Sender error during 6x1 MiB backpressure test: {send_err2[0]}"


def test_concurrent_50_clients(host: str, port: int) -> None:
    num_clients = 50
    rounds = 5
    batch_size = 20
    barrier = threading.Barrier(num_clients)
    errors: List[str] = []
    errors_lock = threading.Lock()

    def worker(cid: int) -> None:
        try:
            with connect_client(host, port, timeout=15.0) as sock:
                barrier.wait(timeout=10.0)
                for r in range(rounds):
                    expected_list: List[bytes] = []
                    wire_parts: List[bytes] = []
                    for seq in range(batch_size):
                        msg = f"c{cid:02d}-r{r}-s{seq:02d}".encode("ascii")
                        wire_parts.append(encode_frame(msg))
                        expected_list.append(b"echo: " + msg)
                    sock.sendall(b"".join(wire_parts))

                    for seq, expected in enumerate(expected_list):
                        got = recv_frame(sock)
                        if got != expected:
                            raise AssertionError(
                                f"client {cid} round {r} seq {seq}: "
                                f"expected {expected!r}, got {got!r}"
                            )
        except BaseException as exc:
            with errors_lock:
                errors.append(f"client {cid}: {type(exc).__name__}: {exc}")

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(num_clients)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(timeout=30.0)
        if t.is_alive():
            errors.append("worker thread timed out (hung)")

    assert not errors, "Concurrency failures:\n" + "\n".join(errors[:10])


def test_malicious_and_abrupt_eof(host: str, port: int) -> None:
    # Keep a healthy canary connection alive across all malformed attacks
    with connect_client(host, port) as canary:
        canary.sendall(encode_frame(b"PING"))
        assert recv_frame(canary) == b"PONG"

        # 1) Oversized frame header: kMaxMsgSize + 1
        for bad_len in (K_MAX_MSG_SIZE + 1, 0xFFFFFFFF):
            with connect_client(host, port, timeout=3.0) as bad:
                bad.sendall(struct.pack("<I", bad_len) + b"junk")
                try:
                    data = bad.recv(64)
                    assert data == b"", (
                        f"Expected server to close connection on len={bad_len}, got {data!r}"
                    )
                except (ConnectionResetError, BrokenPipeError):
                    pass  # RST is also a valid server-initiated disconnect

        # 2) Premature EOF mid-header (2 bytes)
        with connect_client(host, port) as s:
            s.sendall(b"\x10\x00")

        # 3) Premature EOF mid-body (claims 1024 bytes, sends 10, closes)
        with connect_client(host, port) as s:
            s.sendall(struct.pack("<I", 1024) + b"0123456789")

        # 4) Pipelined burst followed by immediate hard close (tests SIGPIPE safety)
        with connect_client(host, port) as s:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            s.sendall(encode_frame(b"A" * 4096) * 10)

        # Give event loop a brief moment to process disconnects
        time.sleep(0.05)

        # Canary connection must remain completely unaffected
        canary.sendall(encode_frame(b"still-alive"))
        assert recv_frame(canary) == b"echo: still-alive"

    # Brand-new connection must also succeed cleanly
    with connect_client(host, port) as fresh:
        fresh.sendall(encode_frame(b"PING"))
        assert recv_frame(fresh) == b"PONG"


def test_cli_pipeline(cli_bin: Path, host: str, port: int) -> None:
    cmd = [
        str(cli_bin),
        "--host",
        host,
        "--port",
        str(port),
        "--pipeline",
        "PING",
        "hello",
        "world",
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=10.0)
    assert proc.returncode == 0, (
        f"CLI failed with exit code {proc.returncode}\n"
        f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
    )

    out = proc.stdout
    idx_pong = out.find("PONG")
    idx_hello = out.find("echo: hello")
    idx_world = out.find("echo: world")
    assert idx_pong != -1 and idx_hello != -1 and idx_world != -1, (
        f"CLI output missing expected responses:\n{out}"
    )
    assert idx_pong < idx_hello < idx_world, (
        f"CLI pipeline responses out of order:\n{out}"
    )

    # Also test without --host (defaults to 127.0.0.1) matching exact brief command
    cmd_default_host = [
        str(cli_bin),
        "--port",
        str(port),
        "--pipeline",
        "PING",
        "hello",
        "world",
    ]
    proc2 = subprocess.run(cmd_default_host, capture_output=True, text=True, timeout=10.0)
    assert proc2.returncode == 0, (
        f"CLI (default host) failed with exit code {proc2.returncode}\n"
        f"stdout:\n{proc2.stdout}\nstderr:\n{proc2.stderr}"
    )
    assert "PONG" in proc2.stdout and "echo: hello" in proc2.stdout and "echo: world" in proc2.stdout


def test_graceful_sigterm_and_sanitizers(server: ServerHandle) -> None:
    rc, elapsed = server.terminate_gracefully(timeout=1.0)
    stdout = server.get_stdout()
    stderr = server.get_stderr()

    assert rc == 0, (
        f"Server exited with non-zero code {rc} on SIGTERM (elapsed {elapsed:.3f}s)\n"
        f"stdout:\n{stdout}\nstderr:\n{stderr}"
    )
    assert elapsed < 1.0, f"Server took {elapsed:.3f}s to exit on SIGTERM (expected < 1.0s)"

    sanitizer_markers = (
        "AddressSanitizer",
        "LeakSanitizer",
        "UndefinedBehaviorSanitizer",
        "runtime error:",
        "SUMMARY: AddressSanitizer",
    )
    for marker in sanitizer_markers:
        assert marker not in stderr and marker not in stdout, (
            f"Sanitizer error detected ({marker}):\nstdout:\n{stdout}\nstderr:\n{stderr}"
        )


def parse_args() -> argparse.Namespace:
    repo_root = Path(__file__).resolve().parent.parent
    default_server = os.environ.get("MYREDIS_SERVER", str(repo_root / "build/myredis-server"))
    default_cli = os.environ.get("MYREDIS_CLI", str(repo_root / "build/myredis-cli"))

    parser = argparse.ArgumentParser(description="MyRedis Milestone 1 integration tests")
    parser.add_argument("--server", default=default_server, help="Path to myredis-server binary")
    parser.add_argument("--cli", default=default_cli, help="Path to myredis-cli binary")
    parser.add_argument("--host", default="127.0.0.1", help="Bind/connect host (default 127.0.0.1)")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    server_bin = Path(args.server)
    cli_bin = Path(args.cli)

    if not server_bin.is_file():
        print(f"[FAIL] Server binary not found: {server_bin}", file=sys.stderr)
        return 1
    if not cli_bin.is_file():
        print(f"[FAIL] CLI binary not found: {cli_bin}", file=sys.stderr)
        return 1

    port = find_free_port()
    server = ServerHandle(server_bin, args.host, port)
    print(f"=== Running M1 Integration Tests (server={server_bin}, port={port}) ===")

    tests = [
        ("1. Basic PING & echo", lambda: test_basic_ping_and_echo(args.host, port)),
        ("2. Extreme half-packet (byte-by-byte)", lambda: test_extreme_half_packet_byte_by_byte(args.host, port)),
        ("3. Sticky packet + TCP Pipelining (200 reqs)", lambda: test_sticky_pipelining_200(args.host, port)),
        ("4. Large frame (1 MiB + 6x1 MiB backpressure & POLLOUT)", lambda: test_large_frame_1mib(args.host, port)),
        ("5. Multi-client concurrency (50 clients x 100 reqs)", lambda: test_concurrent_50_clients(args.host, port)),
        ("6. Malicious oversized header & premature EOF", lambda: test_malicious_and_abrupt_eof(args.host, port)),
        ("7. CLI --pipeline verification", lambda: test_cli_pipeline(cli_bin, args.host, port)),
        ("8. Graceful SIGTERM & zero leaks", lambda: test_graceful_sigterm_and_sanitizers(server)),
    ]

    try:
        server.start()
        for name, fn in tests:
            t0 = time.monotonic()
            fn()
            dt = time.monotonic() - t0
            print(f"  [PASS] {name} ({dt:.3f}s)")
    except BaseException as exc:
        print(f"  [FAIL] {type(exc).__name__}: {exc}", file=sys.stderr)
        print("--- server stdout ---", file=sys.stderr)
        print(server.get_stdout(), file=sys.stderr)
        print("--- server stderr ---", file=sys.stderr)
        print(server.get_stderr(), file=sys.stderr)
        return 1
    finally:
        server.force_cleanup()

    print(f"=== All {len(tests)} M1 Integration Tests PASSED ({server_bin.name}) ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
