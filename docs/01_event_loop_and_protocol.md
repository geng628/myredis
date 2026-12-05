# 01. 事件循环与二进制帧协议

> 对应《Build Your Own Redis with C/C++》（[中文译本](https://docs.hanzel.top/redis/)）第 1~6 章：连接层。  
> 本文记录网络层与帧协议的模块结构、数据流、状态机以及相对原书示例所做的实现调整。

---

## 1. 模块结构

原书第 3、4、6 章分别以独立单文件（`03_server.cpp`、`04_server.cpp`、`06_server.cpp`）演示连接层演进。本项目将其拆分为几个职责独立的模块，便于后续章节逐步接入 KV 引擎、哈希表、AVL/ZSet、定时器与线程池。

### 1.1 文件与核心符号一览

| 模块路径 | 核心类 / 函数 / 常量 | 对应原书章节 | 职责 |
| :--- | :--- | :---: | :--- |
| `src/common/common.h` | `kMaxMsgSize`（32 MiB）、`kDefaultPort`（1234）、`container_of`、`log_info/warn/error/errno` | 第 1、4、8 章 | 全局边界常量、侵入式容器宏、保留 `errno` 的日志辅助函数 |
| `src/common/buffer.h`<br>`src/common/buffer.cpp` | `Buffer` (`append`, `append_u32_le`, `data`, `size`, `empty`, `consume`, `clear`, `capacity`, `wasted_prefix`, `kMinCapacity`) | 第 6 章 | 游标式字节缓冲区，替代 `std::vector::erase(begin)` 的 $O(N)$ 搬移 |
| `src/protocol/codec.h`<br>`src/protocol/codec.cpp` | `kFrameHeaderSize`（4）、`ParseStatus`、`FrameDecodeResult`、`try_decode_frame()`、`encode_frame()` | 第 4、6 章 | 4 字节小端长度前缀帧编解码器，处理 TCP 半包与粘包 |
| `src/net/conn.h` | `Conn` (`fd`, `want_read`, `want_write`, `want_close`, `incoming`, `outgoing`, `close()`) | 第 6 章 | RAII 连接对象（禁拷贝/移动）与读写意图状态 |
| `src/net/event_loop.h`<br>`src/net/event_loop.cpp` | `RequestHandler`、`EventLoop` (`kOutgoingHighWater`, `listen()`, `bound_port()`, `run()`, `stop()`, `active_connections()`, `handle_accept()`, `handle_read()`, `process_requests()`, `try_one_request()`, `handle_write()`, `close_conn()`, `init_wakeup_pipe()`) | 第 2、3、5、6 章 | 非阻塞 Socket + `poll()` 单线程事件循环、TCP Pipelining、写缓冲背压与 self-pipe 退出 |
| `src/server_main.cpp` | `main()`、`--bind`/`--port`、`SIGINT`/`SIGTERM` 处理、`PING`/`echo` 回调 | 第 3、6 章 | 服务端入口，通过 `RequestHandler` 与网络层解耦 |
| `src/client_main.cpp` | `main()`、`ScopedFd`、`read_full()`、`write_all()`、`read_one_response()`、`--host`/`--port`/`--pipeline` | 第 3、4、6 章 | CLI 客户端，支持串行与管道批量收发 |
| `tests/test_buffer.cpp`<br>`tests/test_protocol.cpp` | GoogleTest 单元测试 | 配套测试 | 覆盖缓冲压缩、半包/粘包/超长包头边界 |
| `tests/test_m1_integration.py` | 端到端集成测试（支持普通版与 ASan 版服务端） | 配套测试 | 覆盖逐字节半包、200 请求 Pipeline、1 MiB 大帧、50 并发、优雅退出与零泄漏 |

### 1.2 源码阅读路径（自底向上）

按模块依赖顺序查阅源码更清晰：

1. `src/common/common.h` 与 `src/common/buffer.h/.cpp`：常量定义与游标缓冲区的内存布局和压缩条件。
2. `src/protocol/codec.h/.cpp`：长度前缀帧格式与 `try_decode_frame()` 的三种解析状态。
3. `src/net/conn.h`：单条连接维护的状态标志与收发缓冲。
4. `src/net/event_loop.h/.cpp`：`run()` 单轮 `poll()` 事件派发、`process_requests()` 管道消费与背压流控。
5. `src/server_main.cpp` 与 `src/client_main.cpp`：业务回调注入、信号处理与客户端收发流程。

---

## 2. 二进制长度前缀帧协议

### 2.1 TCP 字节流与半包 / 粘包

TCP 提供的是**可靠、有序、无消息边界的字节流**，发送端一次 `write()` 与接收端一次 `read()` 之间不存在一一对应关系：

- 发送端内核可能受 Nagle 算法、发送窗口或缓冲合并影响，将多次 `write()` 合并进同一个 TCP Segment；
- 网络链路与接收端内核可能受 MSS 分片或接收缓冲余量影响，将一条完整消息拆分为多次 `read()` 返回。

因此单次 `read()` 拿到的数据经常出现两种情况：

```text
发送端逻辑消息:   [ Frame 1: "PING" ]  [ Frame 2: "hello world" ]

场景 A · 半包 (Partial Read) —— 一次 read 只读到消息的一截：
  read #1 -> [ len=4 | "PI" ]              (头部齐了，但 payload 缺 2 字节)
  read #2 -> [ "NG" | len=11 | "hello " ]  (补齐了 Frame 1，又带了半个 Frame 2)
  read #3 -> [ "world" ]                   (补齐 Frame 2)

场景 B · 粘包 (Coalesced Frames) —— 一次 read 读到多条粘在一起的消息：
  read #1 -> [ len=4 | "PING" | len=11 | "hello world" ]
```

### 2.2 帧格式定义

为了在字节流中明确划分消息边界，每条消息前添加固定 **4 字节无符号小端整数（`uint32_t` little-endian）** 作为载荷长度：

```text
+-------------------------------+----------------------------------------+
|  4 bytes: uint32_t length (LE)|         length bytes: payload          |
+-------------------------------+----------------------------------------+
| b0 | b1 | b2 | b3             | byte 0 | byte 1 | ... | byte (len - 1) |
+-------------------------------+----------------------------------------+
   ^
   +-- length = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24)
       约束: length <= kMaxMsgSize (32 MiB)，否则判为协议错误并断开连接
```

采用长度前缀的主要考虑：

- **二进制安全**：payload 中允许包含任意 `\0`、`\r\n` 等原始字节，不需要转义；
- **解析开销 $O(1)$**：读取前 4 字节即可得知整帧总长度 `kFrameHeaderSize + body_len`，无需逐字节扫描分隔符；
- **字节序与对齐安全**：`read_u32_le` 与 `Buffer::append_u32_le` 均通过显式位移编解码，不依赖宿主 CPU 字节序，也避免未对齐指针强转引发的 UB。

### 2.3 `try_decode_frame` 在 `kNeedMore` 时不消费缓冲

`src/protocol/codec.cpp` 中 `try_decode_frame(Buffer& in)` 的执行路径如下：

```text
  in.size() < kFrameHeaderSize (4) ? ----Yes----> 返回 kNeedMore（in 原地不动）
        | No
        v
  read_u32_le(in.data()) 解析 body_len（只读探测，不修改 in.read_pos_）
        |
  body_len > kMaxMsgSize ? ----Yes----> 返回 kError（非法帧，上层立即断连）
        | No
        v
  in.size() < 4 + body_len ? --Yes----> 返回 kNeedMore（in 原地不动）
        | No
        v
  提取 payload（in.data() + 4, body_len）
  in.consume(4 + body_len)              <-- 仅在整帧完整就绪时原子消费
  返回 kOk
```

不提前 `consume(4)` 的原因在于保持解码器**无状态**：如果先消费了 4 字节头再发现 payload 不完整，调用方就不得不在 `Conn` 里维护 `has_header`、`expected_body_len` 等中间状态。通过"原子探测 + 完整才消费"，`in.data()` 始终对齐在帧起始位置，实现更简洁，也降低了后续扩展复杂协议时的状态维护成本。

---

## 3. 非阻塞 I/O 与 `poll()` 事件循环

### 3.1 单线程非阻塞 I/O 模型

相比第 3 章的阻塞式单连接服务（会被单个慢连接卡死全服）以及每连接一线程模型（高并发下线程栈内存、上下文切换和共享数据结构加锁成本高），内存键值服务单次命令执行耗时极短，瓶颈主要在网络 I/O 等待。

本项目采用 **单线程 + `O_NONBLOCK` + `poll()`（Reactor）** 模型：

- 所有 socket（监听 fd 与客户端 fd）均设置为非阻塞模式，`accept()` / `read()` / `write()` 不会阻塞主线程，内核无数据可读或写缓冲满时立即返回 `-1` 并置 `errno = EAGAIN`；
- 通过 `poll()` 将所有活跃 fd 关心的事件交给内核统一监听，线程阻塞休眠直到任意 fd 就绪或收到退出唤醒信号，再统一分发处理：

```text
                   +-------------------------------------------+
                   |        Single EventLoop Thread            |
                   |                                           |
                   |   1. 按 Conn 状态组装 poll_args            |
                   |   2. poll(fds, nfds, timeout)  ------>----+----+
                   |   3. 遍历 revents 派发回调                |    |
                   |      - wakeup_fd POLLIN -> 检查退出        |    | 一次系统调用
                   |      - listen_fd POLLIN -> handle_accept  |    | 监听全部连接
                   |      - conn_fd   POLLIN -> handle_read    |    |
                   |      - conn_fd  POLLOUT -> handle_write   |    |
                   |      - POLLERR/want_close -> close_conn   |    |
                   +-------------------------------------------+    |
                                        ^                           v
       =================================|===========================|=== User / Kernel
                                        | 唤醒并返回就绪 revents     |
                   +--------------------+---------------------------+--+
                   |                 Linux Kernel                      |
                   |  [listen_fd] [wakeup_fd] [conn #1] ... [conn #N]  |
                   +---------------------------------------------------+
```

### 3.2 `Conn` 状态机与单轮 `poll()` 生命周期

在非阻塞事件循环中，每条连接通过 `src/net/conn.h` 中的三个标志记录当前 I/O 意图：

```cpp
struct Conn {
    int fd = -1;
    bool want_read = false;   // 是否向 poll 注册 POLLIN（想从内核读请求）
    bool want_write = false;  // 是否向 poll 注册 POLLOUT（outgoing 有待发响应）
    bool want_close = false;  // 本轮结束后立即关闭并释放该连接
    Buffer incoming;          // 应用层读缓冲（存放已 read 但尚未拼完/未消费的字节）
    Buffer outgoing;          // 应用层写缓冲（存放已编码但尚未完全 write 进内核的响应）
};
```

连接状态流转如下：

```text
                       handle_accept() 新建连接
                                  |
                                  v
            +-------------------------------------------+
            |             READ_READY (等待请求)           |
            |   want_read = true,  want_write = false   |
            +-------------------------------------------+
                   |                             ^
         POLLIN 触发|                             | handle_write() 发空 outgoing
         handle_read()                           | want_write = false
                   v                             | want_read  = true (若未关闭)
            +-------------------------------------------+
            |  read() -> incoming (单次上限 64 KiB)       |
            |  process_requests(): while(try_one_request)|
            |  尝试同步直写 handle_write() 省一轮 poll   |
            +-------------------------------------------+
              |                |                       |
   全部一次发完 |   写缓冲仍有剩余|            EOF / 错误 /| 协议非法帧 (kError)
              v   (内核满 EAGAIN)                      v
      保持 READ_READY          |             +-------------------+
                               v             |   want_close=true |
            +------------------------------+ |   (关闭 fd 并释放) |
            |   WRITE_PENDING (等待可写)    | +-------------------+
            |   want_write = true          |           ^
            |   want_read  = (未触发背压)   |-----------+
            +------------------------------+  write() 错误或 POLLERR/POLLNVAL
```

`EventLoop::run()` 每轮循环的执行顺序（见 `src/net/event_loop.cpp`）：

1. **构建 `poll_args` 数组**：
   - `poll_args[0]` 固定放 `listen_fd_`，监听 `POLLIN`；
   - 若 self-pipe 可用，`poll_args[1]` 放 `wakeup_read_fd_`，监听 `POLLIN`，用于在 `stop()` 被信号或外部线程调用时立刻唤醒阻塞中的 `poll()`；
   - 从 `first_conn_idx` 起遍历 `fd2conn_`，为每条活跃连接设置 `events = POLLERR | (want_read ? POLLIN : 0) | (want_write ? POLLOUT : 0)`。
2. **阻塞等待 `poll()`**：
   - self-pipe 可用时 `timeout_ms = -1`（完全休眠，无空转）；若管道初始化失败，则回退到 `kFallbackPollTimeoutMs = 50` ms；
   - 若返回 `-1` 且 `errno == EINTR`（如收到 `SIGINT`/`SIGTERM`），回到循环头重检 `stop_requested_`。
3. **检查唤醒管道与监听 socket**：
   - 若 `wakeup_read_fd_` 就绪，调用 `drain_wakeup_pipe()` 排空管道并检查 `stop_requested_`，命中即退出循环；
   - 若 `listen_fd_` 就绪，调用 `handle_accept()` **循环 `accept()` 至 `EAGAIN`/`EWOULDBLOCK`**，避免高并发建连积压在全连接队列；新 fd 统一设置 `FD_CLOEXEC`、`O_NONBLOCK` 和 `TCP_NODELAY`，初始化 `want_read = true` 并放入 `fd2conn_[fd]`。
4. **分发客户端连接事件**：
   - `(ready & POLLIN) && conn->want_read` -> `handle_read(conn)`；
   - `!conn->want_close && (ready & POLLOUT) && conn->want_write` -> `handle_write(conn)`；
   - `(ready & (POLLERR | POLLNVAL))` 或 `((ready & POLLHUP) && !(ready & POLLIN))`（仅在没有未读数据时因 `POLLHUP` 关闭，避免丢弃对端关闭前发送的最后一批字节）或 `conn->want_close` -> `close_conn(fd)`（`unique_ptr::reset()` 触发 `~Conn()` 关闭 fd）。

### 3.3 为什么不能一直注册 `POLLOUT`？

TCP 内核发送缓冲区（`SO_SNDBUF`）在空闲时几乎总是存在可用空间。`poll()` 是**水平触发（Level-Triggered）**的：只要内核发送缓冲区未满，注册了 `POLLOUT` 的 fd 就会立刻就绪返回。如果 `outgoing` 为空却一直挂着 `POLLOUT`，`poll()` 每次都会 0ms 返回，导致事件循环陷入死循环空转、单核 CPU 跑满 100%。

因此 `POLLOUT` 必须**按需注册**：

1. 默认 `want_write = false`，不注册 `POLLOUT`；
2. `handle_read()` 生成响应并追加进 `outgoing` 后，先**直接尝试一次非阻塞 `handle_write()`**——大多数小响应一次即可写入内核，省去下一轮 `poll(POLLOUT)` 的系统调用往返；
3. 仅当发生短写或内核缓冲满（`EAGAIN`）导致 `!outgoing.empty()` 时，才保持 `want_write = true` 等待下一轮 `POLLOUT`；
4. 一旦 `handle_write()` 发空 `outgoing`，立即置 `want_write = false` 取消关注。

### 3.4 TCP Pipelining 与 `process_requests()` 循环

在串行请求-响应模式中，客户端发 1 条请求必须等待 1 个 RTT 收到回复后再发下一条，$N$ 条请求至少耗时 $N \times \text{RTT}$。**TCP Pipelining** 允许客户端连续发送多条请求帧，服务端按序处理并批量合并返回，大幅摊薄 RTT 等待与 `read`/`write` 系统调用次数：

```text
串行模式 (3 次请求 = 3 RTT)               TCP Pipelining (3 次请求 ≈ 1 RTT)
Client                     Server       Client                     Server
  | ---- Req 1 ----------> |              | ---- Req 1 ----------> |
  | <--------- Resp 1 ---- |              | ---- Req 2 ----------> | (一次 read 读入 3 帧)
  | ---- Req 2 ----------> |              | ---- Req 3 ----------> | while(try_one_request)
  | <--------- Resp 2 ---- |              |                        | 响应连续编码进 outgoing
  | ---- Req 3 ----------> |              | <---- Resp 1+2+3 ----- | 一次 write 批量发出
  | <--------- Resp 3 ---- |
```

服务端在 `EventLoop::process_requests(Conn* conn)` 中循环消费 `incoming` 中所有完整帧：

```cpp
while (!conn->want_close && conn->outgoing.size() < kOutgoingHighWater) {
    if (!try_one_request(conn)) {
        break;
    }
}
```

这里必须使用 `while` 而不是单次 `if`：当客户端一次发送多条帧并被单次 `read()` 全部读入用户态 `conn->incoming` 后，内核接收缓冲区已经为空。如果只处理一帧就退出，其余请求会滞留在用户态缓冲中，而客户端在等待响应不会再发新字节，内核也不会再触发 `POLLIN`，连接就会卡死。

另外，如果某轮循环因为触发背压（`outgoing.size() >= kOutgoingHighWater`）而提前暂停解包，后续 `handle_write()` 将 `outgoing` 刷到高水位以下时，会立刻再次调用 `process_requests(conn)` 继续消化 `incoming` 中剩余的 pipelined 请求，防止同样的数据滞留问题。

---

## 4. 关键实现细节（相对原书示例的调整）

### 4.1 游标式 `Buffer`（替代 `std::vector::erase(begin)`）

原书第 6 章的 `buf_consume` 使用 `buf.erase(buf.begin(), buf.begin() + n)`，每次从头部消费都会触发 `memmove` 搬移剩余字节。在 Pipelining 场景下（如单次读入 200 帧并逐帧消费），整体拷贝复杂度会退化到 $O(K^2)$。

`src/common/buffer.h/.cpp` 改用双游标 `[read_pos_, write_pos_)` 维护有效区间：

```text
   buf_ 底层连续内存 (std::vector<uint8_t>)
  +------------------+--------------------------+------------------+
  |  已消费 (wasted)  |    有效未读数据 (size)    |   尾部空闲空间    |
  +------------------+--------------------------+------------------+
  0              read_pos_                  write_pos_          buf_.size()
```

- `consume(n)` 仅递增 `read_pos_`，时间复杂度严格 $O(1)$；当 `n >= size()`（读空或越界夹紧）时立即将 `read_pos_ = write_pos_ = 0`，直接复用整段内存。
- `ensure_writable(len)` 的惰性压缩条件：
  ```cpp
  read_pos_ > 0 && read_pos_ + tail_avail >= len &&
      (read_pos_ >= buf_.size() / 2 || read_pos_ >= readable)
  ```
  额外检查 `read_pos_ >= buf_.size() / 2 || read_pos_ >= readable` 是为了避免“10 MiB 缓冲每消费 1 字节再追加 1 字节就搬移 10 MiB”的 $O(N^2)$ 退化——每次 `memmove` 搬移的 `readable` 字节数不超过此前已消费的字节数（或至少回收一半空间），从而保持严格的均摊 $O(1)$ 复杂度。不满足压缩条件时以 `kMinCapacity = 256` 起步按倍增策略扩容，顺带丢弃前缀空洞。`Buffer::data()` 也规避了空 `vector` 上的 `nullptr + 0` 算术，避免 UBSan 告警。

### 4.2 `SIGPIPE` 忽略与 `EAGAIN` / `EINTR` 区分

- **忽略 `SIGPIPE`**：对端已断开（FIN/RST）时继续 `write()` 会触发内核发送 `SIGPIPE`，默认动作是终止整个进程。服务端 `EventLoop::ignore_sigpipe()` 与客户端 `client_main.cpp` 均通过 `sigaction(SIGPIPE, ...)` 设为 `SIG_IGN`，使断连转化为 `write() == -1 && errno == EPIPE`，只关闭单个异常连接。
- **区分 `EAGAIN` 与 `EINTR`**：
  - `EAGAIN` / `EWOULDBLOCK` 表示非阻塞资源暂时不可用，正常返回等待下一轮 `poll()`；
  - `EINTR` 表示系统调用被信号打断，`read()` / `write()` 在 `do ... while (rv < 0 && errno == EINTR)` 中安全重试，`poll()` 则回到循环头部检查 `stop_requested_`；
  - 仅在真正出现其他错误（如 `ECONNRESET`、`EPIPE`）时标记 `want_close = true`。

### 4.3 `kMaxMsgSize` 防 OOM 与 `outgoing` 背压保护

- **长度上限**：`kMaxMsgSize = 32 MiB`（`32u << 20`）。`try_decode_frame()` 读取 4 字节头后立刻校验 `body_len > kMaxMsgSize`，超限时返回 `ParseStatus::kError` 并由事件循环关闭连接；`encode_frame()` 侧同样校验并在超限时抛出 `std::length_error`。
- **写缓冲高水位背压**：`EventLoop::kOutgoingHighWater = 4 MiB`（`4u << 20`）。当慢客户端只发请求不读响应导致 `outgoing` 达到高水位时，暂停该连接的解包和 `want_read`（取消 `POLLIN`，借由 TCP 接收窗口反压对端发送速率）；待 `handle_write()` 刷出数据并低于高水位后，再先消化 `incoming` 残留帧并恢复 `want_read`。
- **半关闭（`SHUT_WR`）处理**：`handle_read()` 读到 EOF（`rv == 0`）时，若 `incoming` 为空而 `outgoing` 仍有未发送完的响应，仅关闭 `want_read = false`，待响应全部写出后再关闭连接；若 `incoming` 残留不完整半包，则直接标记 `want_close = true`。

### 4.4 业务解耦、self-pipe 退出与 Socket 选项

- **`RequestHandler` 解耦**：`EventLoop` 通过 `std::function<void(std::string_view, std::string&)>` 回调调用上层逻辑，网络层不感知具体命令语义。
- **异步信号安全的 `stop()`**：`EventLoop` 内部维护非阻塞 self-pipe（`wakeup_read_fd_` / `wakeup_write_fd_`）和编译期验证无锁的 `std::atomic<bool> stop_requested_`。`SIGINT`/`SIGTERM` 处理器（不设 `SA_RESTART`）直接调用 `loop->stop()` 向管道写 1 字节并在前后保存/恢复 `errno`，可零延迟唤醒阻塞在 `poll(..., -1)` 的主循环；退出前 `close_all()` 通过 `Conn` 的 RAII 析构释放全部 fd，ASan/LSan 下验证零泄漏。
- **Socket 选项与测试支持**：所有 fd 均设置 `FD_CLOEXEC`（避免后续引入 `fork()` 时泄漏句柄）；监听 socket 设置 `SO_REUSEADDR` 并支持 `port == 0` 由内核分配空闲端口（经 `getsockname()` 暴露给 `bound_port()`）；客户端 socket 设置 `TCP_NODELAY` 关闭 Nagle 算法；`handle_read()` 单次读取上限设为 `kReadChunkSize = 64 KiB`，避免单连接长期独占事件循环。

---

## 5. 小结与下一步

至此，连接层与单线程非阻塞事件循环已具备完整的收发、分帧、Pipelining、背压和优雅退出能力，目前在 `src/server_main.cpp` 中挂载了简单的 `PING` / `echo` 回调验证整条链路。

下一阶段（**第 7 章：最小键值服务器**）将在不改动 `EventLoop` 核心框架的前提下，扩展请求协议为字符串数组命令格式，接入命令解析与分发逻辑，先以 `std::map` 打通 `GET` / `SET` / `DEL` 的端到端读写闭环。
