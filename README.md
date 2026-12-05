# MyRedis

> A minimal Redis-like in-memory KV store built from scratch in C++17.  
> 参考《Build Your Own Redis with C/C++》使用 C++17 从零实现的轻量级内存键值存储，按章节分步演进。

[![CI](https://github.com/geng628/myredis/actions/workflows/ci.yml/badge.svg)](https://github.com/geng628/myredis/actions/workflows/ci.yml)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://isocpp.org/)
[![Platform](https://img.shields.io/badge/platform-Linux-lightgrey.svg)](https://www.kernel.org/)
[![Progress](https://img.shields.io/badge/Progress-Ch.%201--6-brightgreen.svg)](#roadmap)

---

## 简介

**MyRedis** 参考 [Build Your Own Redis with C/C++](https://build-your-own.org/redis/)（[中文译本](https://docs.hanzel.top/redis/)），使用 C++17 与 Linux POSIX 系统调用分模块实现，并按章节通过独立 PR 逐步推进。

当前特点：

- **无外部运行时依赖**：服务端与客户端仅依赖 C++17 标准库和 Linux 系统调用（测试使用 GoogleTest 与 Python3 标准库）。
- **清晰的模块边界**：将缓冲、帧编解码、非阻塞事件循环与请求处理器拆分，便于后续章节逐步替换存储引擎与协议层。
- **完整的自动化校验**：覆盖 GoogleTest 单元测试、Python 端到端集成测试（逐字节半包、200 请求 Pipeline、1 MiB 大帧、50 并发连接、超长包头、优雅退出），并在 GitHub Actions 上运行 GCC / Clang + ASan / UBSan 检查。
- **配套设计说明**：`docs/` 目录记录各阶段的模块结构、协议格式、状态机与关键实现细节。

---

## 架构概览

```text
  +-------------------------------------------------------------------+
  |                      Client / myredis-cli                         |
  |             (Single Request / TCP Pipelining Client)              |
  +-------------------------------------------------------------------+
                                    |
                     TCP Byte Stream (Non-blocking)
                                    v
  +-------------------------------------------------------------------+
  |                   Network & Event Loop Layer                      |
  |  src/net/{event_loop,conn}     |  src/common/{buffer,common}      |
  |                                |                                  |
  |  - Single-threaded Reactor     |  - Cursor-based Buffer           |
  |  - poll() Multiplexing (Ch.6)  |    (O(1) amortized consume)      |
  |    -> EventPoller/epoll (Ext)  |  - SIGPIPE ignore & EINTR/EAGAIN |
  |  - Per-Conn State Machine      |  - 4 MiB Outgoing Backpressure   |
  |    (want_read/write/close)     |  - Self-pipe Graceful Shutdown   |
  +-------------------------------------------------------------------+
                                    |
                    Frame Bytes (4B LE Len + Payload)
                                    v
  +-------------------------------------------------------------------+
  |                         Protocol Layer                            |
  |  src/protocol/codec                                               |
  |                                                                   |
  |  - Frame Decoder: try_decode_frame (kOk / kNeedMore / kError)     |
  |  - Frame Encoder: encode_frame + kMaxMsgSize (32 MiB) Guard       |
  |  - [Ch.7/9] Command Array & TLV Serialization  |  [Ext] RESP2     |
  +-------------------------------------------------------------------+
                                    |
                  RequestHandler Callback (Decoupled)
                                    v
  +-------------------------------------------------------------------+
  |                Storage Engine & Runtime Layer                     |
  |  [Ch.1-6]  PING / Echo Handler (Event Loop & Pipelining Baseline) |
  |  [Ch.7-9]  KV Commands -> Intrusive HashMap (Rehash) -> TLV       |
  |  [Ch.10-11] Intrusive Augmented AVL Tree -> Sorted Set (ZSet)     |
  |  [Ch.12-14] Idle DList -> TTL Min-Heap -> Async Free ThreadPool   |
  |  [Ext]     AOF + fork() Rewrite | maxmemory Approx-LRU / LFU      |
  +-------------------------------------------------------------------+
```

---

## Roadmap

按《Build Your Own Redis with C/C++》章节逐个 PR 推进：

| 章节 | 主题 | 核心内容 | 状态 |
| :--- | :--- | :--- | :---: |
| **第 1~6 章** | 连接层与事件循环 | 工程骨架、`Makefile`、游标式 `Buffer`、4B 小端帧 `codec`、`Conn` 状态机、非阻塞 I/O + `poll()` 事件循环、TCP Pipelining、写缓冲背压、self-pipe 退出、`myredis-cli`、GTest + ASan/UBSan + 集成测试 + CI | ✅ 已完成 |
| **第 7 章** | 最小键值服务器 | 字符串数组请求协议、命令解析与分发，先以 `std::map` 打通 `GET` / `SET` / `DEL` 闭环 | 🚧 下一步 |
| **第 8 章** | 侵入式哈希表与渐进式 Rehash | 侵入式链地址哈希表（`container_of` + FNV-1a）、双表渐进式 Rehash 均摊扩容开销 | 📋 待推进 |
| **第 9 章** | TLV 序列化协议 | 自定义 TLV 二进制响应协议（`NIL` / `ERR` / `STR` / `INT` / `DBL` / `ARR`），支持 `KEYS` 等命令 | 📋 待推进 |
| **第 10 章** | 增广 AVL 树 | 侵入式 AVL 树（维护子树高度 `height` 与节点数 `cnt`）、旋转再平衡与随机对拍测试 | 📋 待推进 |
| **第 11 章** | ZSet 有序集合 | Hash + AVL 双索引有序集合、$O(\log N)$ 按排名偏移 `avl_offset`（`ZADD` / `ZREM` / `ZSCORE` / `ZQUERY`） | 📋 待推进 |
| **第 12 章** | 空闲连接超时链表 | 侵入式双向链表 `DList` + `CLOCK_MONOTONIC` 实现 $O(1)$ 空闲连接超时驱逐 | 📋 待推进 |
| **第 13 章** | 最小堆 TTL 过期 | 带反向索引的二叉最小堆实现 $O(\log N)$ TTL 过期淘汰（`PEXPIRE` / `PTTL`） | 📋 待推进 |
| **第 14 章** | 线程池异步删除大 Key | 固定工作线程池后台释放超大容器（类似 `UNLINK` / lazyfree），避免阻塞事件循环 | 📋 待推进 |
| **后续可选探索** | 扩展实验 | `EventPoller` 抽象与 Linux `epoll` 对比、RESP2 协议兼容、AOF 持久化与 `fork()` 重写、`maxmemory` 近似 LRU / LFU | 💡 可选 |

---

## 目录结构

```text
myredis/
├── .clang-format                      # C++17 代码风格配置
├── .github/
│   └── workflows/
│       └── ci.yml                     # GitHub Actions CI（GCC/Clang + ASan/UBSan + E2E）
├── .gitignore                         # 构建产物与临时文件忽略规则
├── Makefile                           # 构建、GTest 单测、ASan/UBSan 目标
├── README.md                          # 项目说明
├── docs/
│   └── 01_event_loop_and_protocol.md  # 01. 事件循环与二进制帧协议设计说明
├── src/
│   ├── common/
│   │   ├── common.h                   # 全局常量 (kMaxMsgSize/kDefaultPort)、container_of、日志函数
│   │   ├── buffer.h / buffer.cpp      # 游标式字节缓冲区（O(1) 摊还消费 + 惰性压缩）
│   ├── protocol/
│   │   ├── codec.h / codec.cpp        # 4B 小端长度前缀帧编解码器 (kFrameHeaderSize = 4)
│   ├── net/
│   │   ├── conn.h                     # RAII 连接对象与读写意图状态机
│   │   ├── event_loop.h / .cpp        # 非阻塞 poll() 事件循环、Pipelining、背压与 self-pipe 退出
│   ├── server_main.cpp                # 服务端入口（当前挂载 PING / echo 处理器）
│   └── client_main.cpp                # CLI 客户端（支持串行与 --pipeline 批量发送）
└── tests/
    ├── test_buffer.cpp                # Buffer 单元测试 (GoogleTest)
    ├── test_protocol.cpp              # 协议编解码单元测试 (GoogleTest)
    └── test_m1_integration.py         # 端到端集成测试（半包/粘包/大帧/并发/恶意帧/ASan）
```

---

## 构建与测试

### 依赖环境

- **OS**：Linux（POSIX Socket + `poll`）
- **编译器**：支持 C++17 的 `g++` 或 `clang++`（默认启用 `-std=c++17 -Wall -Wextra -Wpedantic`）
- **工具链**：`make`、`gtest`（`pkg-config gtest_main`）、`python3`（仅用标准库）

### 常用命令

```bash
# 1. 编译服务端与客户端（产出 build/myredis-server 与 build/myredis-cli）
make

# 2. 运行 GoogleTest 单元测试（Buffer + Protocol Codec）
make test

# 3. 运行 ASan + UBSan 检测（同时构建 build/myredis-server-asan）
make asan-test

# 4. 运行端到端集成测试
python3 tests/test_m1_integration.py

# 5. 使用 ASan+UBSan 版服务端运行端到端集成测试
python3 tests/test_m1_integration.py --server build/myredis-server-asan

# 6. 清理构建产物
make clean
```

---

## 运行示例

**终端 1：启动服务端**

```bash
# 支持 --bind <ip>（默认 0.0.0.0）与 --port <0-65535>（默认 1234，0 表示内核分配随机端口）
./build/myredis-server --port 1234
# 输出：
# MyRedis M1 server listening on 0.0.0.0:1234
```

**终端 2：运行客户端**

```bash
# 1. 不带消息参数：默认依次发送 PING / hello / pipelined-msg
./build/myredis-cli --host 127.0.0.1 --port 1234
# 输出：
# [1] PONG
# [2] echo: hello
# [3] echo: pipelined-msg

# 2. 使用 --pipeline 一次性发送多条请求帧并按序接收响应
./build/myredis-cli --host 127.0.0.1 --port 1234 --pipeline PING hello "myredis pipelining"
# 输出：
# [1] PONG
# [2] echo: hello
# [3] echo: myredis pipelining
```

---

## 设计文档

1. **[01. 事件循环与二进制帧协议（第 1~6 章）](docs/01_event_loop_and_protocol.md)** ✅
2. *02. 最小键值服务器与数组命令协议（第 7 章）* — 待补充
3. *03. 侵入式哈希表与渐进式 Rehash（第 8 章）* — 待补充
4. *04. TLV 二进制序列化协议（第 9 章）* — 待补充
5. *05. 侵入式增广 AVL 树（第 10 章）* — 待补充
6. *06. Hash + AVL 双索引 ZSet（第 11 章）* — 待补充
7. *07. 双向链表与空闲连接超时（第 12 章）* — 待补充
8. *08. 二叉最小堆与 TTL 过期（第 13 章）* — 待补充
9. *09. 线程池与异步释放大 Key（第 14 章）* — 待补充

---

## 参考资料

- [Build Your Own Redis with C/C++](https://build-your-own.org/redis/) — James Smith
- [手写 Redis · 从 socket 到键值存储（中文译本）](https://docs.hanzel.top/redis/)
