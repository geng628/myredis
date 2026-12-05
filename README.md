# MyRedis

> 从零手写的现代 C++17 高性能类 Redis 内存键值存储引擎  
> A modular, high-performance Redis-like in-memory KV store built from scratch in modern C++17.

[![CI](https://github.com/geng628/myredis/actions/workflows/ci.yml/badge.svg)](https://github.com/geng628/myredis/actions/workflows/ci.yml)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://isocpp.org/)
[![Platform](https://img.shields.io/badge/platform-Linux-lightgrey.svg)](https://www.kernel.org/)
[![Milestone](https://img.shields.io/badge/Milestone-M1%20Completed-brightgreen.svg)](#roadmap-路线图)

---

## 项目简介

**MyRedis** 对照经典教程《Build Your Own Redis with C/C++》（[中文导读版](https://docs.hanzel.top/redis/)）循序演进，**不直接照抄单文件教学脚本**，而是按照工业级存储与网络服务标准，使用现代 **C++17 + Linux POSIX 系统调用** 进行模块化重构，并融入多项生产级工程强化：

- **零外部运行时依赖**：服务端与客户端仅依赖 C++17 标准库与 Linux 系统调用（测试依赖 GoogleTest 与 Python3 标准库）。
- **直面底层工程细节**：游标式 `Buffer` 消除头部 `memmove` 开销、非阻塞 I/O + 精准事件注册防 `POLLOUT` 忙轮询、`TCP_NODELAY` 低延迟、TCP Pipelining 批处理、4 MiB 写缓冲背压保护、`kMaxMsgSize`（32 MiB）防 OOM、`SIGPIPE` 忽略、self-pipe 异步信号安全优雅退出与 RAII 生命周期管理。
- **高覆盖测试与内存安全保障**：单元测试（GoogleTest）+ 端到端集成测试（半包 / 粘包 / 200 请求 Pipeline / 1 MiB 大帧 / 50 并发连接 / 恶意超长包头 / 优雅退出）+ **ASan / UBSan 零告警验证**。
- **配套源码级原理导读**：每个里程碑配备直击底层本质的中文精讲文档，含代码地图、ASCII 状态机与架构图、工程化权衡分析及大厂后端面试高频追问。

---

## 整体架构分层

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
  |  - poll() Multiplexing (M1)    |    (O(1) amortized consume)      |
  |    -> EventPoller/epoll (Ext)  |  - SIGPIPE ignore & EINTR/EAGAIN |
  |  - Per-Conn State Machine      |  - Outgoing Backpressure Guard   |
  |    (want_read/write/close)     |  - Graceful SIGINT/SIGTERM Stop  |
  +-------------------------------------------------------------------+
                                    |
                    Frame Bytes (4B LE Len + Payload)
                                    v
  +-------------------------------------------------------------------+
  |                         Protocol Layer                            |
  |  src/protocol/codec                                               |
  |                                                                   |
  |  - Frame Decoder: try_decode_frame (kOk / kNeedMore / kError)     |
  |  - Frame Encoder: encode_frame + kMaxMsgSize (32 MiB) OOM Guard   |
  |  - [M2+] Command Array & TLV Serialization  |  [Ext] RESP2        |
  +-------------------------------------------------------------------+
                                    |
                  RequestHandler Callback (Decoupled)
                                    v
  +-------------------------------------------------------------------+
  |                Storage Engine & Runtime Layer                     |
  |  [M1]  PING / Echo Stub (Verifies Event Loop & Pipelining)        |
  |  [M2]  Intrusive HashMap + Progressive Rehash (GET/SET/DEL/KEYS)  |
  |  [M3]  Intrusive Augmented AVL Tree + Sorted Set (ZADD/ZQUERY)    |
  |  [M4]  Idle Timeout DList + TTL Min-Heap + Lazy-Free ThreadPool   |
  |  [Ext] AOF + fork() BGREWRITEAOF | maxmemory Approx-LRU / LFU     |
  +-------------------------------------------------------------------+
```

---

## Roadmap 路线图

本项目按原书第 1~14 章划分为 4 个核心里程碑（M1~M4），随后进入面向生产架构的进阶扩展阶段：

| 阶段 | 对应原书章节 | 核心交付物与关键机制 | 状态 |
| :--- | :--- | :--- | :---: |
| **Milestone 1** | 第 1~6 章<br>连接层与事件循环 | 模块化骨架、`Makefile`、游标式 `Buffer`、4B 小端帧协议 `codec`、`Conn` 状态机、非阻塞 I/O + `poll()` 单线程 Reactor、TCP Pipelining、写缓冲背压保护、CLI 工具、GTest + ASan/UBSan + Python 端到端集成测试 | ✅ 已完成 |
| **Milestone 2** | 第 7~9 章<br>KV 引擎与渐进 Rehash | 字符串数组命令协议、侵入式链地址哈希表（`container_of` + FNV-1a）、双表渐进式 Rehash 消除扩容长尾毛刺、TLV 二进制响应序列化、`GET` / `SET` / `DEL` / `KEYS` | 🚧 待推进 |
| **Milestone 3** | 第 10~11 章<br>AVL 树与有序集合 | 侵入式增广 AVL 树（维护子树高度 `height` 与节点计数 `cnt`）、$O(\log N)$ 按排名偏移 `avl_offset`、Hash + AVL 双索引 ZSet（`ZADD` / `ZREM` / `ZSCORE` / `ZQUERY`） | 🚧 待推进 |
| **Milestone 4** | 第 12~14 章<br>定时器与异步释放 | 侵入式 `DList` $O(1)$ 空闲连接超时驱逐、双向索引二叉最小堆 $O(\log N)$ TTL 过期（`PEXPIRE` / `PTTL`）、固定线程池异步释放大 Key（对标 Redis `UNLINK` / lazyfree） | 🚧 待推进 |
| **进阶扩展** | 生产级演进方向 | ① `EventPoller` 抽象 + Linux **`epoll`**（输出 `poll` vs `epoll` QPS/P99 压测对比）<br>② **RESP2** 协议兼容（直接对接官方 `redis-cli` / `redis-benchmark`）<br>③ **AOF 持久化** + `fork()` COW 无阻塞后台重写（`BGREWRITEAOF`）<br>④ `maxmemory` 字节计账 + 近似 **LRU / LFU** 内存淘汰策略 | 📋 规划中 |

---

## 目录结构

```text
myredis/
├── .clang-format                      # C++17 代码风格配置
├── .gitignore                         # 构建产物与编辑器临时文件忽略规则
├── Makefile                           # 构建、GTest 单测、ASan/UBSan 检测
├── README.md                          # 项目总览与快速开始
├── docs/
│   └── 01_event_loop_and_protocol.md  # Milestone 1 原理精讲与面试指南
├── src/
│   ├── common/
│   │   ├── common.h                   # 全局常量 (kMaxMsgSize/kDefaultPort)、container_of、日志函数
│   │   ├── buffer.h / buffer.cpp      # 游标式字节缓冲区（O(1) 摊还消费 + 惰性压缩）
│   ├── protocol/
│   │   ├── codec.h / codec.cpp        # 4B 小端长度前缀帧编解码器 (kFrameHeaderSize = 4)
│   ├── net/
│   │   ├── conn.h                     # RAII 连接对象与读写意图状态机
│   │   ├── event_loop.h / .cpp        # 非阻塞 poll() 事件循环、Pipelining、背压与 self-pipe 优雅退出
│   ├── server_main.cpp                # 服务端入口（M1 挂载 PING / echo 处理器）
│   └── client_main.cpp                # CLI 测试客户端（支持单条与 --pipeline 批量发送）
└── tests/
    ├── test_buffer.cpp                # Buffer 单元测试 (GoogleTest)
    ├── test_protocol.cpp              # 协议编解码单元测试 (GoogleTest)
    └── test_m1_integration.py         # 端到端集成测试（半包/粘包/大帧/高并发/恶意帧/ASan）
```

---

## 快速构建与测试

### 环境要求

- **操作系统**：Linux（POSIX Socket + `poll`）
- **编译器**：支持 C++17 的 `g++` 或 `clang++`（编译启用 `-std=c++17 -Wall -Wextra -Wpedantic`）
- **构建与测试**：`make`、`gtest`（`pkg-config gtest_main`）、`python3`（仅用标准库）

### 构建与验证命令

```bash
# 1. 编译服务端与客户端（产出 build/myredis-server 与 build/myredis-cli）
make

# 2. 运行 GoogleTest 单元测试（Buffer + Protocol Codec）
make test

# 3. 运行 ASan + UBSan 内存与未定义行为检测（同时构建 build/myredis-server-asan）
make asan-test

# 4. 运行端到端集成测试（覆盖半包、200 请求 Pipeline、1 MiB 大帧、50 并发、恶意包头、优雅退出）
python3 tests/test_m1_integration.py

# 5. 使用 ASan+UBSan 版服务端复测全套端到端集成测试（验证零内存泄漏与零 UB）
python3 tests/test_m1_integration.py --server build/myredis-server-asan

# 6. 清理构建产物
make clean
```

---

## 运行示例

打开两个终端体验服务端与客户端（含 TCP Pipelining）：

**终端 1：启动服务端**

```bash
# 支持 --bind <ip>（默认 0.0.0.0）与 --port <0-65535>（默认 1234，0 表示随机空闲端口）
./build/myredis-server --port 1234
# 输出：
# MyRedis M1 server listening on 0.0.0.0:1234
```

**终端 2：发送单条请求与 Pipelining 批量请求**

```bash
# 1. 不带消息参数：默认依次发送 PING / hello / pipelined-msg
./build/myredis-cli --host 127.0.0.1 --port 1234
# 输出：
# [1] PONG
# [2] echo: hello
# [3] echo: pipelined-msg

# 2. 使用 --pipeline 一次性连续发送多条帧并按序接收响应
./build/myredis-cli --host 127.0.0.1 --port 1234 --pipeline PING hello "myredis pipelining"
# 输出：
# [1] PONG
# [2] echo: hello
# [3] echo: myredis pipelining
```

---

## 学习导读索引

本仓库的每份导读都围绕「**代码地图 -> 底层原理与状态机 -> 工程化升级 -> 面试高频追问**」展开：

1. **[Milestone 1 原理精讲：非阻塞事件循环与二进制帧协议（原书第 1~6 章）](docs/01_event_loop_and_protocol.md)** ✅
2. *Milestone 2 原理精讲：侵入式哈希表、渐进式 Rehash 与 TLV 序列化（原书第 7~9 章）* — 即将更新
3. *Milestone 3 原理精讲：增广 AVL 树与双索引有序集合 ZSet（原书第 10~11 章）* — 即将更新
4. *Milestone 4 原理精讲：空闲超时、最小堆 TTL 与异步大 Key 回收（原书第 12~14 章）* — 即将更新

---

## 致谢与参考

- [Build Your Own Redis with C/C++](https://build-your-own.org/redis/) by James Smith
- [手写 Redis · 从 socket 到键值存储（中文版）](https://docs.hanzel.top/redis/)
