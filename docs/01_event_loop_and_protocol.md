# Milestone 1 原理精讲：非阻塞事件循环与二进制帧协议

> 对应《Build Your Own Redis with C/C++》（[中文版](https://docs.hanzel.top/redis/)）**第 1~6 章：连接层**  
> 本导读带你从零打通「字节流定界 -> 非阻塞 I/O -> 单线程 `poll()` Reactor -> TCP Pipelining -> 工程级防护」的完整底层链路。

---

## 一、代码地图与推荐阅读顺序

原书第 3、4、6 章分别给出了独立的单文件脚本（`03_server.cpp`、`04_server.cpp`、`06_server.cpp`）。在 **MyRedis** 中，我们直接按照生产级架构将其拆分为清晰的层次模块，方便后续 Milestone 2~4（KV 引擎、AVL/ZSet、定时器、线程池）零侵入接入。

### 1.1 文件与原书章节对照表

| 模块路径 | 核心类 / 函数 / 常量 | 对应原书章节 | 职责定位 |
| :--- | :--- | :---: | :--- |
| `src/common/common.h` | `kMaxMsgSize`（32 MiB）、`kDefaultPort`（1234）、`container_of`、`log_info/warn/error/errno` | 全书基础（Ch. 1, 4, 8） | 全局协议边界、侵入式数据结构宏与保留 `errno` 的统一日志 |
| `src/common/buffer.h`<br>`src/common/buffer.cpp` | `Buffer` (`append`, `append_u32_le`, `data`, `size`, `empty`, `consume`, `clear`, `capacity`, `wasted_prefix`, `kMinCapacity`) | 第 6 章（工程化升级） | 游标式字节缓冲区，替代原书 `vector::erase(begin)` 的 $O(N)$ 搬移 |
| `src/protocol/codec.h`<br>`src/protocol/codec.cpp` | `kFrameHeaderSize`（4）、`ParseStatus`、`FrameDecodeResult`、`try_decode_frame()`、`encode_frame()` | 第 4 章 & 第 6 章 | 4 字节小端长度前缀帧编解码器，解决 TCP 粘包与半包 |
| `src/net/conn.h` | `Conn` (`fd`, `want_read`, `want_write`, `want_close`, `incoming`, `outgoing`, `close()`) | 第 6 章 | RAII 独占连接对象（禁拷贝/移动）与读写意图状态机 |
| `src/net/event_loop.h`<br>`src/net/event_loop.cpp` | `RequestHandler`、`EventLoop` (`kOutgoingHighWater`, `listen()`, `bound_port()`, `run()`, `stop()`, `active_connections()`, `handle_accept()`, `handle_read()`, `process_requests()`, `try_one_request()`, `handle_write()`, `close_conn()`, `init_wakeup_pipe()`) | 第 2、3、5、6 章 | 非阻塞 Socket + `poll()` 单线程事件循环、Pipelining、背压保护与 self-pipe 优雅退出 |
| `src/server_main.cpp` | `main()`、`--bind`/`--port`、`SIGINT`/`SIGTERM` 信号处理、M1 `PING`/`echo` 回调 | 第 3 & 6 章 | 服务端启动入口（通过 `RequestHandler` 与网络层解耦） |
| `src/client_main.cpp` | `main()`、`ScopedFd`、`read_full()`、`write_all()`、`read_one_response()`、`--host`/`--port`/`--pipeline` | 第 3、4、6 章 | CLI 演示客户端，直观验证串行与管道批量收发 |
| `tests/test_buffer.cpp`<br>`tests/test_protocol.cpp` | GoogleTest 单元测试用例 | 工程化扩展 | 验证缓冲压缩、半包/粘包/超长恶意帧边界 |
| `tests/test_m1_integration.py` | 端到端集成测试套件（支持普通版与 ASan 版服务端） | 工程化扩展 | 验证逐字节半包、200 请求 Pipeline、1 MiB 大帧、50 并发、ASan 零泄漏 |

### 1.2 推荐阅读顺序（自底向上，约 30 分钟读通 M1）

不要一上来就扎进 `event_loop.cpp`！建议按依赖关系从下往上读，每看一个文件带着一个问题：

1. **先看 `src/common/common.h` + `src/common/buffer.h/.cpp`**：搞清楚为什么不直接用 `std::vector<uint8_t>`，游标 `read_pos_`/`write_pos_` 是如何避免频繁内存拷贝的。
2. **再看 `src/protocol/codec.h/.cpp`**：重点看 `try_decode_frame` 的三种返回状态（`kOk` / `kNeedMore` / `kError`），理解"无副作用探测"如何简化半包处理。
3. **接着看 `src/net/conn.h`**：看清一个 TCP 连接在服务端到底需要记住哪几样状态。
4. **核心精读 `src/net/event_loop.h/.cpp`**：跟着 `run()` 走完一轮 `poll()` 生命周期：`poll_args` 构建 -> `poll()` 阻塞唤醒 -> `handle_accept` / `handle_read` / `handle_write` / 连接清理。
5. **最后看 `src/server_main.cpp` 与 `src/client_main.cpp`**：看业务如何作为 `RequestHandler` 注入 `EventLoop`，以及客户端如何一次发多帧触发服务端 Pipelining。

---

## 二、核心原理逐层拆解

### 2.1 为什么 TCP 是字节流？4 字节小端帧如何解决粘包与半包？

初学者最容易陷入的误区是以为「客户端调一次 `write("hello")`，服务端调一次 `read()` 就会恰好收到 `"hello"`」。**TCP 并不保证这一点！**

TCP 协议只提供**可靠、有序、无边界的字节流（Byte Stream）**，就像一根自来水管：
- **发送端内核**可能因为 Nagle 算法、窗口大小或延迟确认，把你连续调用两次 `write("PING")` 和 `write("hello")` 合并到同一个 TCP Segment 里发出去；
- **网络链路与接收端内核**可能因为 MSS（通常 1460 字节）分片、网卡中断时机或接收缓冲区余量，把一条大消息拆成多次 `read()` 才能读完。

于是服务端单次 `read()` 拿到的数据，必然会出现下面两种常态现象：

```text
发送端逻辑消息:   [ Frame 1: "PING" ]  [ Frame 2: "hello world" ]

场景 A · 半包 (Partial Read) —— 一次 read 只读到消息的一截：
  read #1 -> [ len=4 | "PI" ]              (头部齐了，但 payload 缺 2 字节!)
  read #2 -> [ "NG" | len=11 | "hello " ]  (补齐了 Frame 1，又带了半个 Frame 2!)
  read #3 -> [ "world" ]                   (补齐 Frame 2)

场景 B · 粘包 (Coalesced Frames) —— 一次 read 读到多条粘在一起的消息：
  read #1 -> [ len=4 | "PING" | len=11 | "hello world" ]
```

#### 解决方案：定长头部 + 变长载荷（Length-Prefixed Framing）

为了在连续字节流中精确切出消息边界，我们在每条消息前加一个 **4 字节无符号小端整数（`uint32_t` little-endian）** 表示载荷长度：

```text
+-------------------------------+----------------------------------------+
|  4 bytes: uint32_t length (LE)|         length bytes: payload          |
+-------------------------------+----------------------------------------+
| b0 | b1 | b2 | b3             | byte 0 | byte 1 | ... | byte (len - 1) |
+-------------------------------+----------------------------------------+
   ^
   +-- length = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24)
       约束: length <= kMaxMsgSize (32 MiB)，否则立即判为非法帧断开连接
```

**为什么选长度前缀而不是 `\n` 分隔符？**
- 长度前缀是**二进制安全（Binary-safe）**的：payload 里可以包含任意 `\0`、`\r\n` 甚至图片字节，不需要任何转义；
- 解析开销 $O(1)$：读出前 4 字节就能立刻知道整帧长度 `4 + len`，直接判断缓冲区字节够不够，无需逐字节扫描分隔符；
- 显式按小端序编解码（位移拼装/拆解，而非依赖裸结构体内存强转），既避免了对齐未定义行为（UB），也保证跨大小端架构的一致性。

#### 关键设计：`try_decode_frame` 为什么在 `kNeedMore` 时绝不消费数据？

看 `try_decode_frame(Buffer& in)` 的逻辑：

```text
  in.size() < kFrameHeaderSize (4) ? ----Yes----> 返回 kNeedMore（in 保持原封不动！）
        | No
        v
  read_u32_le(in.data()) 解析 body_len（不修改 in.read_pos_！）
        |
  body_len > kMaxMsgSize ? ----Yes----> 返回 kError（恶意/损坏帧，上层立即断连）
        | No
        v
  in.size() < 4 + body_len ? --Yes----> 返回 kNeedMore（in 保持原封不动！）
        | No
        v
  拷贝 payload（in.data() + 4, body_len）
  in.consume(4 + body_len)              <-- 只有在整帧完全就绪时，才原子性地消费！
  返回 kOk
```

**为什么 `kNeedMore` 时绝不能先 `consume(4)` 把头部吃掉？**
- 设想如果先消费了 4 字节头，然后发现 payload 只到了 10 字节（还差 90 字节），返回 `kNeedMore`。等下一轮 `read()` 补来 90 字节时，缓冲区头部已经没有那 4 字节长度信息了！你被迫在 `Conn` 里额外维护 `has_header`、`expected_body_len` 等子状态字段；一旦未来协议升级为 M2 的嵌套数组或 M3 的复杂命令，这种手写半包状态机很快会膨胀成难以维护的 bug 温床。
- **不消费数据 = 原子探测（Atomic Peek）**：缓冲区始终对齐在"帧起始位置"，解码器保持**完全无状态（Stateless）**——字节不够就原地不动，下次凑齐了从头再看一眼即可，4 字节读取成本几乎为零，代码却极度简洁可靠！

---

### 2.2 为什么需要非阻塞 I/O + `poll()`？单线程如何扛住成千上万连接？

回顾原书第 3~5 章的演进痛点：

1. **单线程阻塞 I/O（第 3 章）**：主线程在 `read(conn_A)` 阻塞等待客户端 A 发数据时，哪怕客户端 B~Z 早已发来海量请求，整个服务器也完全动弹不得——一个慢客户端就能堵死所有人。
2. **每连接一线程（Thread-per-Connection）**：开 1 万个线程就对应 1 万个内核线程与用户栈（Linux 默认单线程栈 8 MiB，即使缩减也要数百 MiB 虚拟/物理内存），大量线程在就绪队列间频繁上下文切换会把 CPU 缓存（L1/L2/TLB）刷得支离破碎；而且多线程并发访问 KV 哈希表/AVL 树必然引入细粒度锁与锁竞争。
3. **Redis 的破局之道：单线程 + 非阻塞 I/O + I/O 多路复用（Reactor 模式）**：
   - Redis 是内存数据库，执行一条 `GET`/`SET` 只需几十到几百纳秒，瓶颈根本不在 CPU 计算，而在等待网络字节到达；
   - 把所有 socket（包括 `listen_fd` 和每个客户端 `conn_fd`）通过 `fcntl(..., O_NONBLOCK)` 设为**非阻塞模式**：此时 `accept()`/`read()`/`write()` 永远不会挂起线程——内核有数据就立刻拿走，没数据就瞬间返回 `-1` 并置 `errno = EAGAIN`；
   - 配合 **`poll()` 系统调用**，单线程把所有连接关心的事件打包交由内核统一托管并挂起休眠；只要任意 1 个或 100 个连接就绪，内核立刻唤醒主线程一次性批量处理：

```text
                   +-------------------------------------------+
                   |        Single EventLoop Thread            |
                   |                                           |
                   |   1. 收集所有 fd 的 want_read / want_write|
                   |   2. poll(fds, nfds, timeout)  ------>----+----+
                   |   3. 遍历 revents 派发回调                |    |
                   |      - listen_fd POLLIN -> handle_accept  |    | 一次系统调用
                   |      - conn_fd   POLLIN -> handle_read    |    | 托管 N 个连接
                   |      - conn_fd  POLLOUT -> handle_write   |    |
                   |      - POLLERR/want_close -> close_conn   |    |
                   +-------------------------------------------+    |
                                        ^                           v
       =================================|===========================|=== User / Kernel
                                        | 唤醒并返回就绪 revents     |
                   +--------------------+---------------------------+--+
                   |                 Linux Kernel                      |
                   |  [listen_fd]  [conn #1]  [conn #2] ... [conn #N]  |
                   |   SYN/Accept   Recv/Send  Recv/Send     Recv/Send |
                   +---------------------------------------------------+
```

这样，**1 个线程** 就能以近乎零上下文切换、零锁竞争的方式，同时维护成千上万条并发 TCP 连接。

---

### 2.3 `Conn` 连接状态机与一次完整 `poll()` 生命周期

在事件驱动模型中，因为每个连接都不能阻塞等待，连接必须记住自己当前「想读、想写、还是准备关闭」。这就是 `src/net/conn.h` 中三个核心布尔标志的意义：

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

#### `Conn` 状态流转与单轮 `poll()` 生命周期图

```text
                       handle_accept() 新建连接
                                  |
                                  v
            +-------------------------------------------+
            |             READ_READY (空闲等待)           |
            |   want_read = true,  want_write = false   |
            +-------------------------------------------+
                   |                             ^
         POLLIN 触发|                             | handle_write() 发空 outgoing
         handle_read()                           | want_write = false
                   v                             | want_read  = true (若未关闭)
            +-------------------------------------------+
            |  read() -> incoming (单次上限 64 KiB)       |
            |  process_requests(): while(try_one_request)|
            |  尝试同步直写 handle_write() 省一轮 poll!  |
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

单轮 `EventLoop::run()` 循环按以下严格步骤执行（见 `src/net/event_loop.cpp`）：

1. **构建 `poll_args` 数组**：
   - `poll_args[0]` 固定放 `listen_fd_`，监听 `POLLIN`；
   - 可选 `poll_args[1]` 放 **self-pipe 读端 `wakeup_read_fd_`**（监听 `POLLIN`），用于在 `stop()` 被信号或外部线程调用时零延迟唤醒阻塞中的 `poll()`；
   - 从 `first_conn_idx` 起遍历 `fd2conn_` 中所有活跃连接，根据 `want_read`/`want_write` 组合 `events = POLLERR | (want_read ? POLLIN : 0) | (want_write ? POLLOUT : 0)`。
2. **调用 `poll(poll_args.data(), poll_args.size(), timeout_ms)`**：
   - 当 self-pipe 可用时 `timeout_ms = -1`（完全阻塞零空转）；若管道初始化失败，则自动回退到 `kFallbackPollTimeoutMs = 50` ms 短超时轮询退出标志；
   - 若返回 `-1` 且 `errno == EINTR`（被 `SIGINT`/`SIGTERM` 等信号打断），直接 `continue` 回到循环头重检 `stop_requested_`。
3. **优先检查退出唤醒与监听 socket**：
   - 若 `wakeup_read_fd_` 就绪（`POLLIN`），调用 `drain_wakeup_pipe()` 排空管道并检查 `stop_requested_`，命中即干净退出主循环；
   - 若 `poll_args[0].revents & POLLIN`，调用 `handle_accept()`：**循环调用 `accept()` 直到 `EAGAIN`/`EWOULDBLOCK`**，避免高并发建连尖峰时漏接全连接队列；为每个新 fd 设置 `FD_CLOEXEC`、`O_NONBLOCK` 与 **`TCP_NODELAY`**（关闭 Nagle 算法降低小包延迟），初始化 `want_read = true` 并存入 `fd2conn_[fd]`。
4. **分发客户端连接事件**：
   - 若 `(ready & POLLIN) && conn->want_read` -> `handle_read(conn)`；
   - 若 `!conn->want_close && (ready & POLLOUT) && conn->want_write` -> `handle_write(conn)`；
   - 若 `(ready & (POLLERR | POLLNVAL))` 或 `((ready & POLLHUP) && !(ready & POLLIN))`（注意：仅在没有未读数据时因 `POLLHUP` 关闭，避免丢弃对端半关闭前发来的最后一批字节）或 `conn->want_close` -> `close_conn(fd)`（`unique_ptr::reset()` 触发 `~Conn()` 自动 `::close(fd)`）。

#### 核心灵魂追问：为什么绝对不能一直注册 `POLLOUT`？

这是网络编程新手最容易踩爆线上 CPU 的坑：

- 内核为每条 TCP 连接分配了发送缓冲区（`SO_SNDBUF`，Linux 下通常几十 KB 到数 MB）。
- 当连接空闲、服务端根本没响应要发时，内核发送缓冲区是**空的 = 可写状态**！
- `poll()` 采用的是**水平触发（Level-Triggered）**：只要发送缓冲区还有空位，注册了 `POLLOUT` 的 fd 就会**瞬间满足就绪条件**，`poll()` 立刻 0ms 返回！
- 后果：事件循环彻底丧失休眠能力，退化成 `while (true)` 死循环空转，**即使一个请求都没有，CPU 也会直接飙到 100%**！

因此必须严格遵循 **按需注册 `POLLOUT`** 原则：
1. 平时 `want_write = false`，绝不监听 `POLLOUT`；
2. 业务产出响应写进 `outgoing` 后，先**同步乐观直写一次 `handle_write()`**——绝大多数小响应一次 `write()` 就全部拷进内核发完了，连注册 `POLLOUT` 的机会都不需要，直接省掉一整轮 `poll()` 往返延迟！
3. 只有当内核发送缓冲区写满返回 `EAGAIN`、或一次只发了一半（短写）导致 `!outgoing.empty()` 时，才置 `want_write = true` 托管给 `poll()` 等待 `POLLOUT`；
4. 一旦后续 `handle_write()` 把 `outgoing` 全部刷空，立刻置 `want_write = false` 摘除 `POLLOUT`。

---

### 2.4 TCP Pipelining 是如何实现的？为什么能大幅提升吞吐？

普通「一问一答（Stop-and-Wait）」模式中，客户端发 1 条请求，必须苦等一个完整网络往返（RTT）收到响应，才能发下一条；发 $N$ 条请求至少耗时 $N \times \text{RTT}$，大量时间耗费在网络传输空等上。

**TCP Pipelining（管道化）** 允许客户端不等上一条响应返回，一口气连续把 $N$ 条请求帧塞进 TCP 连接，服务端按顺序处理后依次把 $N$ 条响应发回：

```text
普通串行模式 (3 次请求 = 3 RTT)          TCP Pipelining (3 次请求 ≈ 1 RTT)
Client                     Server       Client                     Server
  | ---- Req 1 ----------> |              | ---- Req 1 ----------> |
  | <--------- Resp 1 ---- |              | ---- Req 2 ----------> | (一次 read 读到 3 帧)
  | ---- Req 2 ----------> |              | ---- Req 3 ----------> | while(try_one_request)
  | <--------- Resp 2 ---- |              |                        | 批量编码进 outgoing
  | ---- Req 3 ----------> |              | <---- Resp 1+2+3 ----- | 一次 write 合并发出!
  | <--------- Resp 3 ---- |
```

#### 实现关键：`process_requests()` 中的 `while (try_one_request(conn))`

在 `handle_read()` 中，从内核 `read()` 拿到新字节追加到 `conn->incoming` 后，**绝不能只调一次 `try_one_request(conn)`**，我们在 `EventLoop::process_requests(Conn* conn)` 中写成带背压保护的 `while` 循环（见 `src/net/event_loop.cpp`）：

```cpp
// 尽可能榨干 incoming 缓冲区中已到达的所有完整请求帧，同时受写缓冲高水位保护
while (!conn->want_close && conn->outgoing.size() < kOutgoingHighWater) {
    if (!try_one_request(conn)) {
        break;
    }
}
```

为什么这里如果写成 `if (try_one_request(conn))` 会出**严重 Bug**？
- 假如客户端用 Pipelining 一次发来了 3 条帧，内核在一次 `read()` 中把 3 条帧的字节全部交给了用户态 `conn->incoming`；
- 此时**内核接收缓冲区已经空了**！
- 如果你只用 `if` 处理了第 1 帧就退出 `handle_read`，第 2、3 帧就会滞留在用户态的 `conn->incoming` 里；而客户端正在傻等第 2、3 帧的响应，不会再发任何新字节——于是内核永远不会再触发 `POLLIN`，**连接发生死锁假死**！
- 换成 `process_requests()` 循环后：
  - `try_decode_frame` 返回 `kOk` -> 调用业务 `handler_` -> 校验响应未超 `kMaxMsgSize` -> `encode_frame` 写入 `outgoing` -> 返回 `true` 继续下一帧；
  - 直到 `kNeedMore`（剩余字节不足一帧）、`kError`（标记 `want_close = true`）或 `outgoing.size() >= kOutgoingHighWater`（触发背压暂停）才跳出循环；
  - 紧接着一次 `handle_write()` 把累积在 `outgoing` 里的多条响应**批量合并发出**，既消除了 RTT 空等，又大幅摊薄了 `read`/`write` 系统调用次数（Batching 效应），吞吐往往能提升 5~10 倍！
  - **额外防死锁细节**：如果刚才是因为 `outgoing >= kOutgoingHighWater` 暂停了解包而 `incoming` 里还留着未处理的 pipelined 帧，一旦后续 `handle_write()` 把 `outgoing` 刷到高水位以下，会立刻再次调用 `process_requests(conn)` 消化剩余帧，彻底杜绝"数据滞留用户态假死"！

---

## 三、相比原书示例代码的工程化升级（简历亮点）

原书代码以教学极简为主，删去了许多线上必须处理的细节。MyRedis 在保持原理清晰的前提下，补齐了以下 6 项工业级工程能力：

### 3.1 游标式 `Buffer` 替代 `std::vector::erase(begin)`

原书第 6 章的 `buf_consume(buf, n)` 直接执行 `buf.erase(buf.begin(), buf.begin() + n)`：
- **性能隐患**：每次消费头部都要用 `memmove` 把后面所有未消费字节往前挪！在 TCP Pipelining 场景中，假如一次 `read()` 读入 200 条请求帧，逐帧调用 `erase(begin)` 会触发 200 次整块前移，复杂度退化为 $O(K^2)$！
- **MyRedis 方案（`src/common/buffer.h/.cpp`）**：维护双游标 `read_pos_` 和 `write_pos_`：

```text
   buf_ 底层连续内存 (std::vector<uint8_t>)
  +------------------+--------------------------+------------------+
  |  已消费 (wasted)  |    有效未读数据 (size)    |   尾部空闲空间    |
  +------------------+--------------------------+------------------+
  0              read_pos_                  write_pos_          buf_.size()
```

- **消费 `consume(n)`**：只需 `read_pos_ += n` —— 严格 **$O(1)$**，零内存拷贝！当 `n >= size()`（消费完或越界夹紧）时，瞬间将双游标归零（`read_pos_ = write_pos_ = 0`），直接复用整块内存；
- **严格均摊 $O(1)$ 的惰性压缩（Lazy Compaction）**：在 `ensure_writable(len)` 中，并不是只要“前缀 + 尾部够用”就立刻 `memmove`（否则往 10 MiB 缓冲里每消费 1 字节再追加 1 字节就会次次搬移 10 MiB，退化成 $O(N^2)$！）。我们额外要求满足：
  ```cpp
  read_pos_ > 0 && read_pos_ + tail_avail >= len &&
      (read_pos_ >= buf_.size() / 2 || read_pos_ >= readable)
  ```
  这样每次 `memmove` 搬移的 `readable` 字节数绝不超过此前已经消费掉的 `read_pos_`（或至少回收了一半容量），数学上保证每个字节的搬移成本均摊不超过常数次，真正做到**严格均摊 $O(1)$**；不满足压缩条件时则按最小初始容量 `kMinCapacity = 256` + 倍增策略扩容，并在拷贝新缓冲时顺带丢弃前缀空洞。同时 `Buffer::data()` 特别规避了空 `vector` 上的 `nullptr + 0` 算术，确保 UBSan 零告警。

### 3.2 `SIGPIPE` 忽略（防止单客户端断连炸毁整个进程）

Linux 默认行为：当客户端已经关闭连接（收到 FIN/RST），服务端若继续对该 socket 调用 `write()`，内核不仅返回错误，还会向进程发送 `SIGPIPE` 信号——**默认动作是直接终止整个服务器进程！**
- 我们在 `EventLoop::ignore_sigpipe()`（以及客户端 `client_main.cpp`）中通过 POSIX `sigaction(SIGPIPE, ...)` 显式设置 `SIG_IGN`，使内核不再杀进程，而是通过 `write() == -1` 且 `errno == EPIPE` 安全通知，由 `handle_write` 仅关闭该异常连接，保障其余所有在线客户端丝毫不受影响。

### 3.3 `EAGAIN` / `EWOULDBLOCK` 与 `EINTR` 的精确区分

很多教程代码把所有 `rv < 0` 粗暴当作连接错误处理，线上极易引发误断连：
- `EAGAIN` / `EWOULDBLOCK`：非阻塞模式下内核暂时无数据可读或发送缓冲已满——属于**正常流控信号**，直接返回等待下一次 `poll()` 通知；
- `EINTR`：系统调用被异步信号（如定时器、调试信号或 `SIGTERM`）打断——并不代表 TCP 连接损坏，`read`/`write` 可直接重试或安全返回，`poll()` 则检查停止标志决定是继续循环还是优雅退出；
- 其他 `errno`（如 `ECONNRESET`、`EPIPE`、`ETIMEDOUT`）：才判定为真实 I/O 故障，标记 `want_close = true`。

### 3.4 `kMaxMsgSize`（32 MiB）协议级防 OOM

如果没有帧长度上限校验，恶意客户端只需发送 4 字节 `0xFF 0xFF 0xFF 0x7F`（约 2 GiB），就能诱骗服务端持续无限缓存甚至直接 OOM 崩溃。`try_decode_frame` 在读取完 4 字节头后立刻校验 `body_len > kMaxMsgSize`，第一时间返回 `ParseStatus::kError` 并由事件循环断开该连接（`encode_frame` 侧同样校验 `payload.size() > kMaxMsgSize` 并抛出 `std::length_error`）。

### 3.5 `outgoing` 写缓冲背压保护（Backpressure）与半关闭处理

设想一个恶意或网络极差的「慢客户端」：它只管拼命往服务端灌 Pipeline 请求，却完全不调用 `recv()` 读取响应。
- 服务端 `write()` 很快被内核发送缓冲满挡住（`EAGAIN`），所有响应都会越积越多地堆在用户态 `conn->outgoing` 中，最终打爆服务器内存！
- **MyRedis 方案**：在 `EventLoop` 中定义高水位常量 `kOutgoingHighWater = 4 MiB`（`4u << 20`）。当单连接的 `outgoing.size() >= kOutgoingHighWater` 时，`process_requests()` 停止继续解包并将 `want_read = false`（不再从内核 `read()` 新请求，利用 TCP 协议栈接收窗口降为 0 自然反压客户端降速）；直到 `handle_write()` 将待发响应刷出、回落到高水位以下时，第一时间先继续消化 `incoming` 中残留的 pipelined 请求，再根据水位恢复 `want_read = true`。
- **优雅 EOF 半关闭（`SHUT_WR`）**：当 `read()` 返回 `0`（对端关闭写端）时，如果 `incoming` 无残缺半包但 `outgoing` 仍有尚未发完的响应，不会粗暴直接断开，而是先设 `want_read = false` 待剩余响应刷完后再回收连接。

### 3.6 `RequestHandler` 回调解耦、self-pipe 异步信号安全退出与生产细节

- **网络与业务解耦**：`EventLoop` 通过构造函数注入 `RequestHandler` 回调，完全不感知上层具体是 `PING`/`echo` 还是未来的 Redis KV 引擎；M2 只需替换 `server_main.cpp` 中绑定的处理器，网络层与事件循环一行代码都不用动。
- **异步信号安全的零延迟优雅退出**：`EventLoop` 内置非阻塞 self-pipe（`wakeup_read_fd_` / `wakeup_write_fd_`）配合编译期断言无锁的 `std::atomic<bool> stop_requested_`（`static_assert(std::atomic<bool>::is_always_lock_free)`）。当 `SIGINT`/`SIGTERM` 到达时，信号处理器（刻意不设 `SA_RESTART`）可直接调用 `loop->stop()` 向管道写入 1 字节，既线程安全又满足 POSIX 异步信号安全，瞬间唤醒阻塞在 `poll(..., -1)` 的主循环；退出前 `close_all()` 统一释放所有 `Conn`（RAII 析构自动 `::close(fd)`），经 **ASan / UBSan** 实测零内存泄漏。
- **连接细节与可测试性**：监听与客户端 fd 均设置 `FD_CLOEXEC`（防未来 `fork()` BGREWRITEAOF 时泄露句柄），客户端连接开启 `TCP_NODELAY` 关闭 Nagle 算法；支持 `listen(0)` 绑定内核随机空闲端口并通过 `bound_port()` 查询，让自动化测试零端口冲突。

---

## 四、字节跳动后端 / 基础架构面试高频追问（5 题）

面试时如果把 MyRedis 写进简历，面试官几乎一定会沿着网络模型深挖底层。以下 5 题是字节基础架构/后端最高频的连环追问与高分答题框架：

---

### Q1：`poll()` 为什么扛不住 C10K / C100K？Linux `epoll` 是如何解决的？你打算怎么演进？

**高分答法**：
1. **直击 `poll` 的两大 $O(N)$ 瓶颈**：
   - **每次全量拷贝**：`poll` 在内核里没有持久化状态，每次调用都要把整个 `pollfd` 数组从用户态完整拷贝到内核态；
   - **双端线性扫描**：内核要线性遍历所有 $N$ 个 fd 检查状态；返回后用户态也要遍历所有 $N$ 个 `pollfd` 的 `revents` 找就绪连接。哪怕 10 万个长连接里同时活跃的只有 50 个，每轮也要白扫 10 万次，CPU 大量浪费在无效扫描上。
2. **`epoll` 的三大底层机制（复杂度从 $O(N)$ 降到 $O(\text{active})$）**：
   - **红黑树增量维护**：通过 `epoll_create1` 创建内核实例，用 `epoll_ctl(ADD/MOD/DEL)` 仅在连接状态变化时增量修改红黑树，彻底消除全量数组拷贝；
   - **回调驱动就绪链表**：每个 fd 注册到内核等待队列回调（`ep_poll_callback`），网卡收到数据触发软中断后，直接把该 fd 挂入就绪双向链表 `rdllist`，无需轮询扫描；
   - **精准返回活跃集合**：`epoll_wait` 只把 `rdllist` 中真正就绪的少量事件拷贝回用户态。
3. **本项目的演进思路**：
   - 抽象统一的 `EventPoller` 接口（`add_fd` / `mod_fd` / `del_fd` / `wait`），保留 `PollPoller` 作为教学与对照基线，新增 `EpollPoller` 作为 Linux 默认实现，后续可用压测工具直接量化 100 / 1,000 / 10,000 并发连接下两者的 QPS 与 P99 延迟差距。

---

### Q2：水平触发（LT）和边缘触发（ET）有什么本质区别？为什么 Redis 默认用 LT 而 Nginx 常用 ET？

**高分答法**：
1. **本质区别**：
   - **LT（Level-Triggered，水平触发）**：只要内核缓冲区还有未读数据（或发送缓冲区还有空位），每次 `epoll_wait` / `poll` 都会持续通知；
   - **ET（Edge-Triggered，边缘触发）**：仅在状态从「不可读 -> 可读」或「不可写 -> 可写」跳变的瞬间通知一次。因此 ET **必须**配合非阻塞 I/O 循环 `read`/`write` 直到返回 `EAGAIN`，否则残留数据再也不会被唤醒（连接假死）。
2. **Redis vs Nginx 的工程权衡**：
   - **Redis 选择 LT**：Redis 是单线程事件循环且命令极其短小，对尾延迟和**连接间公平性**要求极高。使用 LT 时，每次回调只需定量读取固定块（如 Redis 默认 16 KiB、本项目 `kReadChunkSize = 64 KiB`）即可让出执行权给其他连接，不用担心单个高速写入的客户端在 `while(read)` 循环里把主线程“饿死”；同时 LT 容错率更高，不易因漏读产生假死 bug。
   - **Nginx 倾向 ET**：Nginx 偏向大块静态文件/代理流式转发，多 Worker 进程架构，采用 ET 可以减少重复的就绪事件触发次数（减少一次次从内核回调出来的开销），在高吞吐场景更省 CPU。
   - **补充加分点**：无论是 LT 还是 ET，写事件（`POLLOUT`/`EPOLLOUT`）都必须按需注册、发空即删，否则 LT 会导致 100% CPU 忙轮询，ET 也需要严谨的状态同步。

---

### Q3：事件循环中为什么不能一直监听 `POLLOUT` / `EPOLLOUT`？发送响应的最佳实践是什么？

**高分答法**：
1. **根因**：TCP 发送缓冲区绝大多数时间都未写满（处于可写状态）。在 LT 模式下，只要注册了 `POLLOUT`/`EPOLLOUT` 就会立刻就绪返回，即使应用层没有任何数据要发，也会让事件循环空转把单核 CPU 打满到 100%。
2. **生产级最佳实践（乐观直写 + 按需挂起）**：
   - 当 `outgoing` 原先为空且产出新响应时，**优先直接尝试一次非阻塞 `write()`**（本项目在 `handle_read` 末尾尝试同步 `handle_write`，与 Muduo / Redis 思路一致）——99% 的小包响应会一次写入内核缓冲区成功，连注册可写事件和等待下一轮 `poll` 的延迟都直接省掉！
   - 只有当内核发送缓冲区满（返回 `EAGAIN`）或发生短写（只写了部分字节）时，才把剩余字节保留在 `outgoing` 中，并开启 `want_write = true`（注册 `POLLOUT` / `EPOLLOUT`）；
   - 当可写回调把 `outgoing` 刷空后，第一时间置 `want_write = false` 取消关注。

---

### Q4：TCP 粘包/半包是什么？TCP Pipelining 为什么能提高吞吐，又会引入哪些隐患？

**高分答法**：
1. **概念纠偏（加分点）**：严格来说 TCP 没有“粘包/半包”这个协议术语，因为 TCP 是无消息边界的**字节流**；所谓粘包/半包，本质是应用层逻辑消息边界与 TCP 分段及内核 `read()` 边界不对齐，必须在应用层通过帧协议（长度前缀、分隔符或 RESP 等自描述协议）重新定界。
2. **Pipelining 吞吐提升的底层原因**：
   - 消除了多条请求之间串行等待的 RTT 空隙；
   - 在服务端天然形成 **Batching（批处理）效应**：单次 `read()` 读多帧、单次 `write()` 回多帧，显著减少内核态/用户态切换的系统调用次数与网卡小包中断数。
3. **三大工程隐患**：
   - **应用层队头阻塞（Head-of-Line Blocking）**：协议要求响应必须与请求严格按序一一对应，如果管道第 1 条是耗时慢命令（如扫描大集合），后面 199 条微秒级 `GET` 也必须陪跑排队；
   - **服务端内存放大**：客户端单次灌入数万条管道命令，服务端在发回前会把所有响应累积在 `outgoing` 缓冲中，容易引发内存尖刺，需要配合分批限制与背压；
   - **部分失败与幂等性**：管道执行到一半断连，客户端无法得知哪些写命令已落地，非幂等命令重试需业务层兜底。

---

### Q5：线上遇到「慢客户端」（只狂发请求、不读响应或带宽极低）怎么办？怎么设计背压与内存治理？

**高分答法**：
1. **故障链条**：慢客户端不消费对端接收缓冲 -> 服务端内核发送缓冲迅速填满 -> `write()` 持续返回 `EAGAIN` -> 服务端应用层 `outgoing` 无限膨胀 -> 最终触发宿主机 OOM Killer 把整个存储进程杀掉。
2. **四层递进式治理体系**：
   - **第一层·读侧背压（MyRedis M1 已落地）**：监控 `conn->outgoing.size()`，超过高水位阈值（`kOutgoingHighWater = 4 MiB`）时主动暂停解包并关闭 `want_read`（取消 `POLLIN`），停止从该 socket 读取新请求；内核 `SO_RCVBUF` 填满后通过 TCP **Zero Window（零窗口）** 机制把压力逐跳反压回发送端；待响应刷出回落到水位以下时先续跑 `process_requests()` 消化残留请求再恢复读取。
   - **第二层·缓冲硬/软上限熔断（对标 Redis `client-output-buffer-limit`）**：在 Pub/Sub 或主从复制等服务端主动推送场景下，停读也挡不住写缓冲增长。因此必须配置软阈值（超限持续 $T$ 秒断开）与硬阈值（瞬时超限立刻踢掉慢连接），以「牺牲单个异常连接」保护全局稳定性。
   - **第三层·超时清理（MyRedis M4 落地）**：借助双向链表空闲定时器，定期驱逐长期无进展的半开/僵死连接，防止 fd 与内存泄漏。
   - **第四层·缓冲区缩容（Buffer Shrinking）**：如果某个连接偶发处理过一条 16 MiB 大帧，发空后其底层 `vector` 的 `capacity` 仍占着 16 MiB；应在清空且容量超过警戒线时主动回收（`shrink_to_fit` 或重建小缓冲），避免长连接长期霸占高水位内存。
