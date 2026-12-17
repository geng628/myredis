# myredis — 从零手写高性能 C++17 内存键值数据库

> 基于教程 [Build Your Own Redis with C/C++](https://docs.hanzel.top/redis/) 完成全书 **Ch.1–14**，并在其上持续完成 **Stage 0–5（含 Stage 4.1 / 5.1 / 5.2）** 工程化性能优化、跨平台多路复用、多线程 I/O 与 RESP2 协议适配。
>
> 面向 **macOS (Apple Clang)** 与 **Linux (GCC / Clang)**，采用纯 ISO **C++17**（`-Wall -Wextra -Wpedantic`）构建，5 套构建矩阵（Mac Apple Clang Release/ASan、Linux GCC 16 Release/ASan、Linux Clang 23 Release）全部 **0 错误、0 警告**，并通过 **ASan/UBSan** 与 **9 项** C++ 单元测试及黑盒回归验收。

## 项目定位与核心亮点

本项目是一套从底层 TCP 字节流与侵入式数据结构手写起步、以性能剖面（macOS `sample` / Linux `perf`）驱动演进的轻量级单机内存键值数据库：

- **Ch.1–14 全线完成**：
  - 非阻塞 Reactor 事件循环、TCP 半包/粘包与 Pipelining 处理、4 字节小端长度前缀二进制协议（当前激活 Ch.9–14 TLV 递归序列化）；
  - **侵入式数据结构**（基于 `container_of` 与 `offsetof`，零额外节点分配、支持单宿主多索引）：双表渐进式 Rehash 哈希表（`k_max_load_factor = 1`、空桶扫描上限 `k_max_empty_visits = 1280`）、增强型 AVL 树（维护 `height` / `cnt`，支持 `O(log N)` 按排名偏移 `avl_offset`）、双索引有序集合 `ZSet`（AVL + HMap，尾部 `char name[1]` 变长内联节点）、双向循环链表 `DList`（空闲连接超时）、索引回写最小堆（`*ref = pos`，TTL 定时过期）；
  - **异步大 Key 回收**：4 线程 POSIX 线程池，删除或过期清理超过 `k_large_container_size = 1000` 成员的 `ZSet` 时，由主线程先从索引与 TTL 堆摘除后移交后台释放，避免阻塞主事件循环。
- **清晰解耦的扩展边界**：
  - `IProtocol` 解耦线协议与存储引擎：默认使用 `BinaryProtocol`，通过 `--protocol resp` 无侵入接入 `RespProtocol`（RESP2），未改动 `KVStore`、`EventLoop` 与 `BinaryProtocol`；
  - `Poller` 解耦 I/O 多路复用后端：以 Pimpl 封装 macOS/BSD `kqueue`、Linux `epoll`（其余 POSIX 平台兜底 `poll`），统一水平触发（LT）语义。
- **Stage 0–5（含 Stage 4.1 / 5.1 / 5.2）量化演进**：
  - **Stage 0（基准与度量衡）**：引入 Release `-O3` 构建与独立 C++17 压测工具 `bench_redis` / `run_bench.py`，建立同机隔离 6 场景基线与 `sample` 热点剖面。
  - **Stage 1（零拷贝与游标缓冲）**：以原始内存游标 `Buffer`（`read_pos_` / `write_pos_`）替代 `std::vector<uint8_t>`，消费降至均摊 `O(1)`，支持直接 `read()` 与按需紧缩；请求解析改用复用 `cmd_buf_` 的 `std::string_view` 与 C++17 `std::from_chars`。
  - **Stage 2（跨平台 `Poller`）**：接入 `kqueue` / `epoll` 与 `Conn::watched_events` 增量同步，事件等待从 `O(总连接数)` 降至 `O(活跃连接数)`。
  - **Stage 3（热点与内存布局）**：64 位 8 字节分块哈希（MurmurHash64A 风格）、哈希表负载因子 `8 → 1` 对照调优、命令长度 `switch` 快速分发、事件循环 `now_ms_` 时钟缓存，以及 `Entry` 内存瘦身（macOS `144B → 80B`，`-44.4%`；后在跨平台校验中以标准布局 RAII 标记联合体 `EntryValue` 替换 `std::variant`，三端体积不变且满足 `std::is_standard_layout_v<Entry>`）。
  - **Stage 4（Redis 6.0 风格多线程 I/O）**：三阶段并发（`Phase A` 并行 `read()`、`Phase B` 主线程无锁执行 `KVStore`、`Phase C` 并行 `write()`），辅助线程槽位按 `alignas(128)` 防伪共享，采用 Dekker `seq_cst` 混合自旋/休眠唤醒；低并发（`< max(8, 2 * T)`）主线程内联执行，默认 `--io-threads 1`。
  - **Stage 4.1（迟滞缩容修复缺页风暴）**：`Buffer` 新增 `kShrinkIdleDrains = 64` 迟滞计数，根治 Linux 下 `4KB` 大包多线程流水线的 `mmap`/`munmap` 缺页风暴（`minor-faults` 降幅 `-99.7%`）。
  - **Stage 5（RESP2 协议适配与 `Valkey 9.2.2` 对标）**：实现 `RespProtocol`（Multi-Bulk / Inline、命令名大小写不敏感、二进制安全、常用握手命令、内部复用 `tlv_buf_` 线性转译），补充 `test_resp` 与 `tests/test_resp.py` 验收，并在 `y7000` 完成原生 `valkey-cli 9.2.2`（Redis 开源分支）20 条命令联调与 `valkey-benchmark` 12 组同口径对标。
  - **Stage 5.2（`64KB` 单次写上限与 `RESP2 4KB` 排障）**：经 `perf` LBR 排除 `tlv_buf_` 二次拷贝瓶颈（仅 `4.48%` / 实际拷贝 `2.77%`），并用 `TTFB`/`TTLB` 探针定位 `valkey-benchmark` 首包计时口径与单连接整批独占差异；在 `EventLoop::do_write_io` 增加 `kMaxWritePerEvent = 64 * 1024`，小包零回退，`d=4096` 下 `TTLB P99` 在 `T=1` / `T=4` 分别降低 `36.2%` / `34.9%`。

---

## 架构分层与目录结构

### 架构分层

```text
                        TCP Stream (Pipelining / Half-packet)
                                         │
                                         ▼
┌────────────────────────────────────────────────────────────────────────────┐
│  应用入口层 (src/main.cpp, src/client.cpp)                                  │
│  CLI 解析 (--host/--port/--idle-timeout-ms/--io-threads/--protocol)         │
│  SIGINT / SIGTERM + self-pipe 异步信号安全优雅退出                           │
└────────────────────────────────────────┬───────────────────────────────────┘
                                         ▼
┌────────────────────────────────────────────────────────────────────────────┐
│  网络事件层 (src/net/)                                                      │
│  EventLoop (非阻塞 Reactor · 乐观写 · 64KB 单次写上限 · 时钟缓存 · 定时器)   │
│    ├── Poller       : kqueue (macOS/BSD) / epoll (Linux) / poll (兜底)      │
│    ├── IoThreadPool : Phase A 并行 read() / Phase C 并行 write()            │
│    │                  alignas(128) 槽位 · Dekker seq_cst 混合唤醒           │
│    └── Conn         : incoming/outgoing 游标 Buffer · idle_node (DList)     │
└────────┼───────────────────────────────┬───────────────────────────────────┘
         │ next_timer_ms() /             │ Phase B (主线程独占，无锁)
         │ process_timers()              │ 调用 try_one_request()
         │                               ▼
         │     ┌─────────────────────────────────────────────────────────────┐
         │     │  协议抽象层 (src/protocol/)                                  │
         │     │  IProtocol (抽象接口，解耦线协议与存储引擎)                    │
         │     │    ├── BinaryProtocol : 默认，小端长度前缀帧 (Ch.9-14 TLV)   │
         │     │    └── RespProtocol   : --protocol resp，RESP2 + TLV 转译    │
         │     └─────────────────────────┬───────────────────────────────────┘
         │                               │ std::string_view 零拷贝参数 & 响应
         ▼                               ▼
┌────────────────────────────────────────────────────────────────────────────┐
│  存储引擎层 (src/storage/kv_store.{hpp,cpp})                                │
│  KVStore: 命令分发 (get/set/del/keys/z*/pexpire/pttl) · 过期清理 · 异步删大Key│
│  Entry (标准布局: macOS 80B / Linux 96B，内含 EntryValue RAII 标记联合体)    │
└─────────────────────────┬──────────────────────────────┬───────────────────┘
                          ▼                              ▼
┌─────────────────────────────────────────┐  ┌───────────────────────────────┐
│  侵入式数据结构层 (src/ds/)              │  │  并发运行时层 (src/runtime/)    │
│  ├── hashtable.* : 渐进式 Rehash 哈希表  │  │  └── thread_pool.*            │
│  ├── avl.*       : 增强型 AVL + cnt 排名 │  │      4 线程 POSIX 线程池       │
│  ├── zset.*      : AVL + HMap 双索引    │  │      (大 ZSet 后台异步释放)    │
│  ├── dlist.hpp   : 双向循环链表 (空闲超时)│  └───────────────────────────────┘
│  └── heap.*      : 索引回写最小堆 (TTL)  │
└─────────────────────────────────────────┘
```

公共基础层 `src/common/` 提供全局常量、`container_of`、64 位分块哈希 `str_hash`、`CLOCK_MONOTONIC` 单调时钟（`common.hpp`）及游标迟滞缩容缓冲区 `Buffer`（`buffer.hpp`）。

### 目录结构

```text
myredis/
├── .github/
│   └── workflows/
│       └── ci.yml                      # GitHub Actions CI（Linux GCC/Clang + macOS，Release/ASan + -Werror）
├── CMakeLists.txt                      # 构建配置（C++17 / -Wall -Wextra -Wpedantic / ENABLE_ASAN / ENABLE_LTO）
├── README.md                           # 项目主页（架构、快速上手、基准对比、排障记录与面试清单）
├── docs/
│   └── benchmarks.md                   # Stage 0–5 完整基准记录、热点采样、Linux/macOS 实测与验收日志
├── src/
│   ├── common/
│   │   ├── common.hpp                  # 全局常量、container_of、64 位分块哈希、单调时钟
│   │   └── buffer.hpp                  # 原始内存游标 Buffer（按需紧缩 + 迟滞缩容 kShrinkIdleDrains=64）
│   ├── net/
│   │   ├── conn.hpp                    # 连接对象（读写 Buffer、watched_events、idle_node）
│   │   ├── poller.{hpp,cpp}            # 跨平台 Poller 抽象（kqueue / epoll / poll 兜底）
│   │   ├── io_thread_pool.{hpp,cpp}    # Redis 6.0 风格 I/O 线程池（并行 read/write + Dekker 唤醒）
│   │   └── event_loop.{hpp,cpp}        # 非阻塞 Reactor 事件循环、三阶段并行调度与定时器驱动
│   ├── protocol/
│   │   ├── protocol.hpp                # IProtocol 抽象接口
│   │   ├── binary_protocol.{hpp,cpp}   # 默认二进制协议（当前激活 Ch.9–14 TLV 零拷贝解析）
│   │   └── resp_protocol.{hpp,cpp}     # RESP2 协议适配器（Multi-Bulk / Inline + TLV 线性转译）
│   ├── ds/
│   │   ├── hashtable.{hpp,cpp}         # Ch.8 侵入式渐进式 Rehash 哈希表（LF=1，空桶扫描上限 1280）
│   │   ├── avl.{hpp,cpp}               # Ch.10 增强型侵入式 AVL 树（parent/height/cnt，avl_offset）
│   │   ├── zset.{hpp,cpp}              # Ch.11 双索引有序集合（AVL + HMap，char name[1] 内联节点）
│   │   ├── dlist.hpp                   # Ch.12 侵入式双向循环链表（空闲连接超时）
│   │   └── heap.{hpp,cpp}              # Ch.13 侵入式索引回写最小堆（TTL 过期定时）
│   ├── runtime/
│   │   └── thread_pool.{hpp,cpp}       # Ch.14 POSIX 线程池（大容器后台异步销毁）
│   ├── storage/
│   │   └── kv_store.{hpp,cpp}          # KV 存储引擎、EntryValue 标记联合体与命令路由
│   ├── main.cpp                        # 服务端入口与 CLI 解析
│   └── client.cpp                      # 内置二进制协议调试客户端
└── tests/
    ├── bench_redis.cpp                 # C++17 独立基准压测客户端（支持 --json 与 --idle-conns）
    ├── run_bench.py                    # 6 场景隔离基准压测脚本（Python 3 标准库）
    ├── test_redis.py                   # 分章黑盒验收脚本（binary 协议）
    ├── test_resp.py                    # RESP2 黑盒验收脚本（5 组测试，含 >64KB 分片写回）
    └── unit/                           # 9 个独立 C++ 单元测试（通过 ctest 统一运行）
        ├── test_buffer.cpp             # 游标 Buffer 复用、紧缩、扩容与迟滞缩容
        ├── test_resp.cpp               # RESP2 解析、转译、半包与错误映射
        ├── test_poller.cpp             # Poller 读写触发、取消监听、HUP 与 fd 复用
        ├── test_io_threads.cpp         # IoThreadPool 内联、精确一次并行派发、休眠唤醒与停机
        ├── test_hashtable.cpp          # 渐进式 Rehash 与稀疏表空桶扫描上限
        ├── test_avl.cpp                # AVL 平衡不变式与 avl_offset 排名偏移
        ├── test_zset.cpp               # ZSet 差分模型校验
        ├── test_heap.cpp               # 索引回写最小堆随机更新与删除
        └── test_thread_pool.cpp        # 线程池并发任务与优雅退出
```

### 服务端 CLI 参数（`src/main.cpp`）

| 参数 | 说明 | 默认值 |
| :--- | :--- | :--- |
| `--host <ip>` | 监听的 IPv4 地址 | `127.0.0.1` |
| `--port <port>` | 监听端口，范围 `1-65535` | `1234` |
| `--idle-timeout-ms <ms>` | 空闲连接超时毫秒数 | `5000` |
| `--io-threads <N>` | 总 I/O 线程数（含主线程），范围 `1-64` | `1` |
| `--protocol <name>` | 通信协议：`binary` 或 `resp`（亦接受别名 `resp2`） | `binary` |
| `-h`, `--help` | 显示帮助信息 | — |

---

## 快速上手

### 1. 环境要求

- 支持 **C++17** 且完整实现浮点 `std::from_chars` / `std::to_chars` 的编译器（如 Apple Clang 14+ / GCC 11+ / Clang 14+）
- **CMake >= 3.16**
- **Python 3**（仅使用标准库，用于运行集成测试与一键基准脚本）
- 可选：`redis-cli` / `valkey-cli` / `valkey-benchmark`（用于直接交互测试 RESP2 或同口径对标压测）

### 2. 编译构建

**Release 构建（`-O3 -DNDEBUG -g`，可选 `-DENABLE_LTO=ON`）：**

```bash
cmake -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j
```

**ASan + UBSan 构建（内存越界、UAF、泄漏与未定义行为检测）：**

```bash
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DENABLE_ASAN=ON
cmake --build build-asan -j
```

> 如需在本地启用与 CI 一致的零告警门禁，可在 `cmake` 配置时追加 `-DCMAKE_CXX_FLAGS="-Werror"`。

### 3. 启动服务端

**默认 `binary` 协议（单线程，推荐小包与低并发场景）：**

```bash
./build-release/server --host 127.0.0.1 --port 1234 --idle-timeout-ms 5000
# macOS 启动后 stdout 输出：
# [myredis] listening on 127.0.0.1:1234 (protocol=binary, poller=kqueue, io_threads=1, idle_timeout_ms=5000)
# Linux 下 poller 为 epoll（其余 POSIX 平台兜底为 poll）
```

**RESP2 协议 + 多线程 I/O：**

```bash
./build-release/server --protocol resp --io-threads 4
# Linux 启动后 stdout 输出示例：
# [myredis] listening on 127.0.0.1:1234 (protocol=resp2, poller=epoll, io_threads=4, idle_timeout_ms=5000)
```

> 注：通过 `--protocol resp`（或 `--protocol resp2`）启动时，`RespProtocol::name()` 返回 `resp2`，因此启动日志固定打印 `protocol=resp2`。

### 4. 客户端使用示例

**内置 `client`（连接默认 `binary` 协议，使用当前激活的 Ch.9–14 TLV 帧）：**

```bash
./build-release/client set name crane
./build-release/client get name
./build-release/client keys
./build-release/client zadd rank 99.5 alice
./build-release/client zscore rank alice
./build-release/client zquery rank 0 "" 0 10
./build-release/client zrem rank alice
./build-release/client pexpire name 3000
./build-release/client pttl name
./build-release/client del name
```

**RESP2 协议示例（启动服务端时加 `--protocol resp`）：**

若本机已安装 `redis-cli`：

```bash
redis-cli -p 1234 PING
redis-cli -p 1234 SET name crane
redis-cli -p 1234 GET name
redis-cli -p 1234 KEYS '*'
redis-cli -p 1234 ZADD rank 99.5 alice
redis-cli -p 1234 ZSCORE rank alice
redis-cli -p 1234 ZQUERY rank 0 "" 0 10
redis-cli -p 1234 PEXPIRE name 3000
redis-cli -p 1234 PTTL name
```

未安装 `redis-cli` 时，也可以直接用 Python 3 标准库发送 RESP2 Multi-Bulk 请求：

```bash
python3 - <<'PY'
import socket
with socket.create_connection(("127.0.0.1", 1234), timeout=2) as s:
    s.sendall(b"*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$5\r\nhello\r\n")
    print(s.recv(64))  # b'+OK\r\n'
    s.sendall(b"*2\r\n$3\r\nGET\r\n$2\r\nk1\r\n")
    print(s.recv(64))  # b'$5\r\nhello\r\n'
PY
```

**RESP2 支持命令与边界说明：**

- **数据命令**（命令名大小写不敏感，键值二进制安全）：`GET`、`SET`、`DEL`、`KEYS` / `KEYS *`、`ZADD`、`ZREM`、`ZSCORE`、`ZQUERY`、`PEXPIRE`、`PTTL`。
- **内建与握手命令**：`PING`、`ECHO`、`COMMAND`（`COUNT` / `DOCS` / `INFO` / `LIST`）、`HELLO`（支持 `HELLO` / `HELLO 2`，其他版本返回 `-NOPROTO`）、`CLIENT`（`SETNAME` / `SETINFO` / `GETNAME`）、`SELECT`（仅支持 `SELECT 0`）、`QUIT`。
- **协议细节**：支持 Multi-Bulk 与 Inline 行命令（Inline 上限 64KB）、逐字节半包与 Pipeline；`SET` 成功返回 `+OK`，空值返回 `$-1`，键类型冲突映射为 `-WRONGTYPE`。
- **诚实边界**：
  - `KEYS` **仅支持无参或 `KEYS *`**，不支持通配符模式匹配（例如 `KEYS user:*` 会返回 `-ERR only 'KEYS' or 'KEYS *' is supported.`）；
  - 未实现真 Redis 全部命令集与可选参数（例如 `MGET`、`HSET`、`LPUSH`、`ZRANGE`、`EXPIRE`、`SET ... EX NX` 等）；
  - 当前为单库（DB 0）纯内存引擎，暂未实现 AOF/RDB 持久化、主从复制、哨兵/集群、事务或 Lua 脚本。

### 5. 运行测试与基准压测

**运行全部 9 个 C++ 单元测试（`ctest`）：**

```bash
ctest --test-dir build-release --output-on-failure
ctest --test-dir build-asan --output-on-failure
```

> 注：`tests/test_redis.py --unit` 仅包含早期的 5 个基础单元测试（`hashtable` / `avl` / `zset` / `heap` / `thread_pool`），**请使用 `ctest`** 运行全部 9 个单测，避免遗漏 `test_buffer`、`test_resp`、`test_poller` 与 `test_io_threads`。

**运行分章黑盒集成测试（默认 `binary` 协议，自动选空闲端口并托管启停）：**

```bash
for ch in 9 11 12 13 14; do
    python3 tests/test_redis.py --chapter "$ch" --server ./build-release/server
done
```

> 注：当前 `src/protocol/binary_protocol.cpp` 默认激活 **Ch.9–14 TLV 协议**。Ch.6（Echo）与 Ch.7–8（V1）为旧版过渡协议分支（已在 `BinaryProtocol::try_one_request()` 中注释停用），因此 `--chapter 6/7/8` **不会**直接通过；Ch.10 AVL 树由 `test_avl` 单测验证。若使用 `--no-spawn` 连接手动启动的服务端（如测试 `--io-threads 4`），运行 `--chapter 12` 时服务端须显式传入 `--idle-timeout-ms 500`。

**运行 RESP2 黑盒集成测试（5 组）：**

```bash
python3 tests/test_resp.py --server ./build-release/server
```

**运行 6 场景隔离基准压测（`binary` 协议，自动为每个场景独立启停服务端并采集 RSS）：**

```bash
python3 tests/run_bench.py --server ./build-release/server --bench ./build-release/bench_redis --label "Release T=1"
python3 tests/run_bench.py --server ./build-release/server --bench ./build-release/bench_redis --io-threads 4 --label "Release T=4"
```

---

## 性能基准与真实排障亮点

> **口径声明**：以下两套数据分别在各自机器的本机 `127.0.0.1` 回环上、以**同机同参数独立隔离实例**实测（所有场景错误数均为 `0`）。两台机器的 CPU、内核与编译器不同，**严禁跨机混算提升百分比**。完整数据与采样报告请参阅 [docs/benchmarks.md](docs/benchmarks.md)。
>
> **指标说明**：`QPS` 为每秒完成请求数；`P99` 为 99 分位延迟（`P=1` 时为单请求 RTT，`P>1` 时为整批流水线 RTT，单位 `μs`）。`c` 表示活跃并发连接数，`P` 表示每批 Pipeline 深度，`idle` 表示额外保持打开的空闲连接数，`T` 表示 `--io-threads` 总线程数（含主线程），`d` 表示值字节大小。

### 1. Linux x86_64 同机对比（Arch Linux / i7-13650HX / GCC 16.2.1 / `epoll`）

环境：Intel Core i7-13650HX（14 核 20 线程：6 P-core / 8 E-core）、23 GiB 内存、Arch Linux `7.3.6-zen1-2-zen`、GCC `16.2.1` Release（`-O3 -DNDEBUG -g`）。

**标准 6 场景 + `idle=2000`（Stage 0 `802aa0a` vs Stage 4 `T=1` / `T=4`）：**

| 场景 | Stage 0 QPS | Stage 4 `T=1` QPS (`vs S0`) | Stage 4 `T=4` QPS (`vs S0` / `vs T=1`) | S0 → `T=1` → `T=4` P99 (μs) | RSS `T=1`/`T=4` (MB) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| GET 单连接 (c=1, P=1) | 143,121 | 166,479 (+16.3%) | 162,132 (+13.3%) | 20.0 → 12.0 → 13.0 | 6.6 / 6.6 |
| SET 并发 (c=16, P=1) | 401,553 | 430,856 (+7.3%) | **590,850** (+47.1% / **+37.1%**) | 78.0 → 71.0 → 94.0 | 12.4 / 12.5 |
| GET 并发 (c=16, P=1) | 411,005 | 407,538 (-0.8%) | **627,077** (+52.6% / **+53.9%**) | 73.0 → 79.0 → 54.0 | 19.2 / 19.3 |
| GET Pipeline (c=16, P=64) | 4,999,150 | **10,253,976** (+105.1%) | **12,807,736** (+156.2% / **+24.9%**) | 405.0 → 194.0 → **127.0** | 19.3 / 19.5 |
| GET 高空闲连接 (c=16, P=1, idle=500) | 184,726 | **428,385** (+131.9%) | **533,204** (+188.6% / **+24.5%**) | 125.0 → 70.0 → 101.0 | 6.7 / 6.8 |
| ZQUERY (c=16, P=16) | 2,031,604 | 2,158,389 (+6.2%) | **3,029,108** (+49.1% / **+40.3%**) | 238.0 → 291.0 → **127.0** | 5.4 / 5.5 |
| GET 高空闲连接 (c=16, P=1, idle=2000) | — | **402,605** | — | — → 81.0 → — | 6.9 / — |

**Stage 4.1 修复后线程扩展性（`T=1 / 2 / 4 / 6`）：**

| 模式与负载 | `T=1` QPS (P99) | `T=2` QPS (P99) | `T=4` QPS (P99) | `T=6` QPS (P99) | 峰值 vs `T=1` | `T=4` vs 修复前 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 绑核 `d4096 (c=32, P=64)` | 1,483,057 (2,665 μs) | 1,770,734 (2,144 μs) | 2,003,756 (1,672 μs) | **2,069,097 (1,505 μs)** | **+39.5%** (`T=6`) | **2.91x (+191.4%)** |
| 不绑核 `d4096 (c=32, P=64)` | 1,391,262 (2,872 μs) | 1,698,175 (2,276 μs) | 1,846,959 (2,209 μs) | **1,901,151 (2,087 μs)** | **+36.6%** (`T=6`) | **2.25x (+125.3%)** |
| 绑核 `d1024 (c=32, P=64)` | 4,315,937 (914 μs) | 5,130,852 (804 μs) | 5,749,483 (615 μs) | **5,751,889 (709 μs)** | **+33.3%** (`T=6`) | **+14.5%** |
| 绑核 `d128 (c=64, P=64)` | 9,233,361 (1,147 μs) | 12,543,024 (629 μs) | **13,373,268 (1,004 μs)** | 11,151,419 (1,227 μs) | **+44.8%** (`T=4`) | **+6.4%** |

> 补充：
> - `idle=2000`（`T=1`）吞吐 `402,605 QPS`（RSS `6.9 MB`），与 `idle=0`（`407,538`）和 `idle=500`（`428,385`）几乎持平，验证 `epoll` 在高空闲连接下稳定为 `O(活跃数)`。
> - 绑核指 `taskset` 物理 P-core 隔离（`T=1/2/4` 服务端 `0,2,4,6`、压测端 `8-19`；`T=6` 服务端 `0,2,4,6,8,10`、压测端 `12-19`）。修复前不绑核 `get_c16_p64_d128` 峰值为 `13,604,834 QPS`（`T=4`），Stage 4.1 补充 `2,000,000` 请求稳态复测（不绑核 `c=16, P=64, d=128`）达 `T=1` `9,804,538 QPS`（P99 `241.0 μs`）、`T=4` **`13,982,624 QPS`**（P99 `120.0 μs`）。

### 2. macOS ARM64 同机对比（Apple M4 / Apple Clang 21.0.0 / `kqueue`）

环境：Apple M4（10 核，其中 4 个 P-core）、16.0 GB 内存、macOS `26.7.3 (25G342)`、Apple clang `21.0.0` Release（`-O3 -DNDEBUG -g`）、基线提交 `e1c7489`（下表括号内为 P99 延迟，单位 `μs`）。

| 场景 | Stage 0 QPS (P99) | Stage 1 QPS (P99) | Stage 2 QPS (P99) | Stage 3 QPS (P99) | Stage 4 `T=1` QPS (P99) | Stage 4 `T=4` 修复后 QPS (P99) | S3 vs S0 QPS |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| GET 单连接 (c=1, P=1) | 68,962 (23.0) | 71,790 (33.0) | 71,195 (25.0) | 72,081 (21.0) | 71,886 (23.0) | 73,824 (29.0) | +4.5% |
| SET 并发 (c=16, P=1) | 229,559 (155.0) | 262,112 (108.0) | 249,592 (165.0) | 230,081 (148.0) | 221,697 (213.0) | 161,507 (226.0) | +0.2% |
| GET 并发 (c=16, P=1) | 243,896 (136.0) | 244,550 (118.0) | 231,555 (166.0) | **273,582** (101.0) | 267,472 (115.0) | 168,261 (198.0) | **+12.2%** |
| GET Pipeline (c=16, P=64) | 3,742,174 (550.0) | 6,853,595 (301.0) | 6,309,085 (314.0) | **10,934,419** (**177.0**) | 10,282,521 (190.0) | 5,774,508 (379.0) | **+192.2%** |
| GET 高空闲连接 (c=16, P=1, idle=500) | 132,424 (236.0) | 125,294 (324.0) | 239,776 (144.0) | **263,247** (**110.0**) | 251,004 (135.0) | 161,843 (215.0) | **+98.8%** |
| ZQUERY (c=16, P=16) | 1,169,763 (789.0) | 2,120,475 (222.0) | 2,114,899 (223.0) | **2,174,338** (**217.0**) | 2,017,402 (234.0) | 1,685,975 (305.0) | **+85.9%** |

> 补充（均在同机 macOS M4 测得）：
> - Stage 2 补充验证 `idle=2000` 为 **`233,071 QPS`**（P99 `135.0 μs`，RSS `4.8 MB`），与 `idle=0`（`231,555`）、`idle=500`（`239,776`）基本持平；仅 16 连接时 `kqueue` 相对 `poll` 略重约 5%–8%。
> - Stage 3 哈希表负载因子对照（50,000 键，`c=16, P=64`）：`LF` 从 `8` 降至 `1`，`GET Pipeline` 从 `8,167,388` 升至 **`11,187,142 QPS`（`+37.0%`）**，P99 从 `249.0 μs` 降至 `188.0 μs`（`-24.5%`），RSS 仅增 `0.5 MB`（`9.5 → 10.0 MB`，`+5.3%`）。
> - Stage 4 在 M4 上因仅 4 个 P-core 且同机压测端争抢 CPU，`T=4` 在小包标准场景出现回落；但在大载荷下 **`T=2` 全面优于 `T=1`**：`get_c32_p64_d1024` 从 `6,069,714` 升至 `6,770,244 QPS`（`+11.5%`，P99 `691 → 589 μs`，`-14.8%`），`get_c32_p64_d4096` 从 `2,206,981` 升至 `2,467,807 QPS`（`+11.8%`，P99 `1,810 → 1,588 μs`，`-12.3%`）。

### 3. 与原生 `Valkey 9.2.2` 同口径对标（Linux RESP2）

在 `y7000`（i7-13650HX，`taskset` 物理大核隔离，关闭持久化，`-r 50000`，`GET` 前预填充 300k `SET`）上使用原生 `valkey-cli` / `valkey-benchmark 9.2.2` 实测（`valkey-cli` 20 条命令一次全通）：

| 场景（均 `-r 50000`） | 线程 | `myredis` QPS | `Valkey` QPS | `myredis / Valkey` | `avg` (ms) `my`/`vk` | `P99` (ms) `my`/`vk` | `RSS` (MB) `my`/`vk` |
| :--- | :---: | ---: | ---: | :---: | :---: | :---: | :---: |
| `GET` (`c=50, P=1, d=128, n=1M`) | `T=1` | 332,557 | 332,557 | **1.00x** | 0.124 / 0.130 | 0.255 / 0.255 | **20.0** / 27.4 (-26.9%) |
| `GET` (`c=50, P=1, d=128, n=2M`) | `T=4` | **798,085** | 725,426 | **1.10x** | 0.045 / 0.055 | 0.071 / 0.143 | **20.2** / 28.8 (-29.9%) |
| `SET` (`c=50, P=64, d=128, n=8M`) | `T=1` | **4,555,809** | 1,877,053 | **2.43x** | 0.524 / 1.517 | 1.031 / 2.111 | **20.1** / 27.4 (-26.8%) |
| `SET` (`c=50, P=64, d=128, n=12M`) | `T=4` | **5,982,054** | 2,394,254 | **2.50x** | 0.391 / 1.211 | 0.463 / 1.599 | **20.1** / 44.5 (-54.8%) |
| `GET` (`c=50, P=64, d=128, n=10M`) | `T=1` | **4,985,045** | 2,346,316 | **2.12x** | 0.490 / 1.197 | 0.975 / 1.991 | **20.1** / 28.0 (-28.3%) |
| `GET` (`c=50, P=64, d=128, n=12M`) | `T=4` | **5,979,074** | 3,193,188 | **1.87x** | 0.379 / 0.902 | 0.439 / 1.207 | **20.5** / 29.7 (-30.8%) |
| `GET` (`c=32, P=64, d=1024, n=5M`) | `T=1` | **2,213,369** | 1,533,742 | **1.44x** | 0.794 / 1.194 | 1.559 / 2.143 | **62.0** / 83.4 (-25.7%) |
| `GET` (`c=32, P=64, d=1024, n=6M`) | `T=4` | **2,657,219** | 1,993,356 | **1.33x** | 0.618 / 0.861 | 0.687 / 1.143 | **62.5** / 85.0 (-26.5%) |
| `GET` (`c=32, P=64, d=4096, n=3M`)\* | `T=1` | **996,347** | 797,872 | **1.25x** | 1.709 / 0.848 | 3.343 / 1.215 | **208.3** / 271.1 (-23.2%) |
| `GET` (`c=32, P=64, d=4096, n=3M`)\* | `T=4` | **1,197,605** | 1,088,534 | **1.10x** | 1.202 / 0.813 | 1.511 / 1.191 | **209.3** / 479.7 (-56.4%) |
| `ZADD` (`c=50, P=16, n=3M`) | `T=1` | **1,196,172** | 920,528 | **1.30x** | 0.578 / 0.758 | 0.615 / 1.127 | **10.5** / 19.9 (-47.1%) |
| `ZADD` (`c=50, P=16, n=3M`) | `T=4` | **1,328,610** | 1,088,139 | **1.22x** | 0.492 / 0.599 | 0.543 / 1.007 | **10.5** / 21.4 (-50.8%) |

\* 上述两行 `d=4096` 为 **Stage 5.1 整批直发**数据。**Stage 5.2 加上 `64KB` 单次写上限后**（详见 [docs/benchmarks.md](docs/benchmarks.md) 同参数 A/B 与 Python 9,600 样本 `TTFB`/`TTLB` 探针）：
- **`T=1`**：`TTLB P99` **`3.373 → 2.151 ms`（`-36.2%`）**（`Valkey T=1` 为 `2.469 ms`），探针 `wall` `0.518 → 0.564 s`（`+8.9%`），`valkey-benchmark` 吞吐仍为 `Valkey` 的 `1.08x`（`830,851` vs `767,352` RPS）；
- **`T=4`**：`TTLB P99` **`2.352 → 1.531 ms`（`-34.9%`）**，探针 `wall` **`0.421 → 0.409 s`（`-3.0%`）**，`valkey-benchmark` 吞吐 `1,195,219 → 1,196,172` RPS（`+0.1%`）；小包 `d=128` 零回退（`4,980,080 → 4,980,080` RPS）。

> **诚实口径说明**：
> - `myredis` 在小包 `P=64, d=128` 下吞吐约为 `Valkey` 的 `1.87x–2.50x`、RSS 低 `23%–56%`，核心原因是极简教学内核没有 ACL 鉴权、慢查询/延迟统计、多 DB、LRU/LFU 淘汰、AOF/主从复制与 Cluster 槽位钩子，并非全方位超越工业级数据库。
> - `valkey-benchmark --threads 8` 默认按 `250 ms` 周期分档刷新汇总，短跑易出现台阶量化；上表采用长跑 CSV，并在 [docs/benchmarks.md](docs/benchmarks.md) 中补充了非 CSV 稳态抽检值。

### 4. 四个真实工程排障案例

1. **macOS `sample` 定位 `swtch_pri` 陷阱（Stage 4）**
   - **定位**：初版 `IoThreadPool` 在自旋中使用 `std::this_thread::yield()`（且 `kWorkerSpinLimit = 4000` 过短），`--io-threads 4` 在 `GET c=64/P=64/d=128` 下虽将主线程 `write` 采样从 `444` 降至 `155`，却触发 macOS `swtch_pri` 内核陷阱高达 **`1,739` 采样**，拖垮整批同步屏障。
   - **修复**：改用 CPU 级 `yield` / `pause` 指令（`cpu_relax()`）替代高频 `std::this_thread::yield()`，将 `kWorkerSpinLimit` 放宽至 `100000`（约 `0.25–0.5 ms`），并行阈值调至 `max(8, 2 * T)`。
   - **收益**：`swtch_pri` 采样降至 **`176`（`1,739 → 176`，`-89.9%`）**；`T=4` 标准并发场景全面回升（`SET 并发` `+21.7%`、`GET 并发` `+27.2%`、`GET Pipeline` `+6.5%`、`idle=500` `+20.0%`、`ZQUERY` `+31.3%`）。

2. **Linux `perf` 定位 `4KB` 多线程缺页风暴（Stage 4.1）**
   - **定位**：修复前 Linux 下 `d4096 (c=32, P=64)` 在 `T=2/4/6` 均大幅低于 `T=1`。通过 `perf 7.3.9-1` 采样发现，单批 `64 × 4KB` 回包约 `262 KB`，超过原 `Buffer` 的 `kShrinkThreshold = 128 KB`（并踩在 `glibc` 默认 `mmap`/`munmap` 阈值线上）；每次读空立即 `malloc(16 KB) + free(buf_)`，在 `d4096_T2` 触发 `minor-faults` **`625,946` 次/百万条**（`asm_exc_page_fault` `6.68%`、`clear_pages` `6.60%`、`_raw_spin_lock` `3.01%`）。
   - **修复**：保留 `kShrinkThreshold = 128 KB` 与 `kShrinkTarget = 16 KB`，新增迟滞计数 `kShrinkIdleDrains = 64`——仅当连续 64 次读空峰值 `peak_used <= cap_ / 4` 才缩回 `16 KB`，高水位读空或 `compact`/扩容时清零计数。
   - **收益**：`perf` 对照下 `d4096_T2` 的 `minor-faults` 从 **`625,946 → 1,883` 次/百万条（`-99.7%`，降 `332.5` 倍）**，QPS 从 **`725,164 → 1,776,870`（`2.45x`，`+145.0%`）**，P99 从 **`5,475 → 2,141 μs`（`-60.9%`）**；修复后线程扩展性复测中，绑核 `T=4` 达 **`2,003,756 QPS`**（vs 修复前 `2.91x`，`+191.4%`）、`T=6` 达 **`2,069,097 QPS`**（P99 `1,505 μs`），各线程数 RSS 稳定在 `210.5–216.4 MB`。

3. **Linux Clang 23 + `libstdc++` 下 `Entry` 非标准布局告警**
   - **定位**：Stage 3 改用 `std::variant` 与带空删除器的 `std::unique_ptr` 瘦身 `Entry` 后，在 Linux `clang++ 23` + `libstdc++` 下不满足 `std::is_standard_layout`，对 `container_of(offsetof)` 报出 **14 条 `-Winvalid-offsetof` 告警**（同步发现 `poller.cpp` 中 `set_cloexec()` 在 Linux `epoll` 分支的 `-Wunused-function`）。
   - **修复**：将 `Entry::val` 改为手写标准布局 RAII 标记联合体 `EntryValue`，并新增 `static_assert(std::is_standard_layout_v<Entry>)` 与 `static_assert(sizeof(Entry) <= 96)`；`set_cloexec()` 以 `#if defined(__APPLE__) || defined(__FreeBSD__)` 精准包裹。
   - **收益**：三端（Apple Clang / GCC / Linux Clang）均满足 **`std::is_standard_layout_v<Entry> == true`**，体积保持不变（**macOS `80B` / Linux `96B`**），5 套构建全部 **0 错误、0 警告**。

4. **Linux `perf` LBR 与 `TTFB`/`TTLB` 拆解 `4KB` 延迟之谜（Stage 5.2）**
   - **定位**：对标 `Valkey 9.2.2` 时 `d=4096 (c=32, P=64)` 账面延迟偏高（`1.709` vs `0.848 ms`）。先用 `perf` LBR 实测发现：`tlv_buf_` 二次拷贝（`translate_tlv → write_resp_bulk`）合计仅占 **`4.48%`**（热 L1 拷贝 `libc 0x176bc7` 仅 **`2.77%`**），真正大头是冷 200MB 堆内存的首次读取 `out_str`（`28.27%`，其中 `0x176bc7` `26.50%`）与内核发包（`38.27%`）；随后用 `TTFB`/`TTLB` 探针查明，`valkey-benchmark` 按首包回调（`TTFB`）计时，而 `Valkey` 以 `64KB` 分片轮转写回（`TTFB 0.850 ms` vs 整批收齐 `TTLB 2.320 ms`），`myredis` 一口气发整批 `256KB` 导致首包等待与 `P99/P50` 抖动偏大。
   - **决策与修复**：**放弃**收益极低且破坏分层边界的 `KVStore` 直写重构；改为在 [`src/net/event_loop.cpp`](src/net/event_loop.cpp) 的 `do_write_io` 中增加 `kMaxWritePerEvent = 64 * 1024`，单次写满 64KB 即让出本轮事件循环并切至 `EPOLLOUT` 续写。
   - **收益**：`T=1` 下 `TTFB` 从 `1.466 / 3.339 ms` 降至 **`0.371 / 0.785 ms`**，`TTLB P99` 从 `3.373` 降至 **`2.151 ms`（`-36.2%`）**（优于 `Valkey` 的 `2.469 ms`），探针 `wall` `+8.9%`；`T=4` 下 `TTLB P99` 从 `2.352` 降至 **`1.531 ms`（`-34.9%`）**，探针 `wall` 反快 **`-3.0%`**，小包 `d=128` 零回退（`4,980,080` RPS）。

---

## 完成清单与后续方向

### Ch.1–14 核心功能清单

| 章节 | 核心内容 | 主要文件 | 验收方式 | 状态 |
| :--- | :--- | :--- | :--- | :---: |
| **Ch.1–6** | TCP Socket、长度前缀帧、非阻塞 Reactor、半包/粘包与 Pipelining | `src/net/*`、`src/protocol/binary_protocol.cpp` | 旧版 Echo 过渡分支（已切换至 TLV） | ✅ 已完成 |
| **Ch.7** | V1 命令协议解析、`get` / `set` / `del` 基础 KV 引擎 | `src/protocol/binary_protocol.cpp`、`src/storage/kv_store.cpp` | 旧版 V1 过渡分支（已切换至 TLV） | ✅ 已完成 |
| **Ch.8** | 侵入式链地址哈希表、二级指针删除、双表渐进式 Rehash | `src/ds/hashtable.{hpp,cpp}`、`src/storage/kv_store.cpp` | `ctest --test-dir build-release -R test_hashtable` | ✅ 已完成 |
| **Ch.9** | TLV 递归序列化（`NIL/ERR/STR/INT/DBL/ARR`）、长度回填、`keys` | `src/protocol/binary_protocol.cpp`、`src/storage/kv_store.cpp` | `test_redis.py --chapter 9` | ✅ 已完成 |
| **Ch.10** | 侵入式 AVL 平衡树、四类旋转、`parent/height/cnt`、`avl_offset` | `src/ds/avl.{hpp,cpp}` | `ctest --test-dir build-release -R test_avl` | ✅ 已完成 |
| **Ch.11** | 有序集合 `ZSet`（AVL + HMap）、`zadd/zrem/zscore/zquery` | `src/ds/zset.{hpp,cpp}`、`src/storage/kv_store.cpp` | `ctest --test-dir build-release -R test_zset`、`test_redis.py --chapter 11` | ✅ 已完成 |
| **Ch.12** | 侵入式双向循环链表 `DList`、动态超时与空闲连接清理 | `src/ds/dlist.hpp`、`src/net/event_loop.cpp` | `test_redis.py --chapter 12` | ✅ 已完成 |
| **Ch.13** | 侵入式索引回写最小堆、`pexpire` / `pttl`、多定时器合并与到期清理 | `src/ds/heap.{hpp,cpp}`、`src/storage/kv_store.cpp` | `ctest --test-dir build-release -R test_heap`、`test_redis.py --chapter 13` | ✅ 已完成 |
| **Ch.14** | POSIX 线程池、超过 `k_large_container_size` 的大 `ZSet` 异步销毁 | `src/runtime/thread_pool.{hpp,cpp}`、`src/storage/kv_store.cpp` | `ctest --test-dir build-release -R test_thread_pool`、`test_redis.py --chapter 14` | ✅ 已完成 |

### Stage 0–5 工程演进清单

| 阶段 | 核心内容 | 状态 |
| :--- | :--- | :---: |
| **Stage 0** | Release `-O3` 构建、`bench_redis` / `run_bench.py` 隔离基准与热点基线 | ✅ 已完成 |
| **Stage 1** | 游标 `Buffer`、直接 `read()`、`std::string_view` 零拷贝解析、`std::from_chars` | ✅ 已完成 |
| **Stage 2** | 跨平台 `Poller` 抽象（`kqueue` / `epoll` / `poll` 兜底）与增量事件同步 | ✅ 已完成 |
| **Stage 3** | 64 位分块哈希、`LF=1` 与空桶上限、`Entry` 瘦身（后补 `EntryValue` 标准布局）、时钟缓存、零警告 | ✅ 已完成 |
| **Stage 4** | Redis 6.0 风格多线程 I/O、`alignas(128)`、Dekker 唤醒与 `swtch_pri` 修复 | ✅ 已完成 |
| **Stage 4.1** | `Buffer` 迟滞缩容（`kShrinkIdleDrains = 64`），消除 Linux `4KB` 多线程缺页风暴 | ✅ 已完成 |
| **Stage 5** | RESP2 协议适配（`--protocol resp`）、`test_resp` / `tests/test_resp.py` 与 `Valkey 9.2.2` 对标 | ✅ 已完成（已完成 `valkey-cli` 20 条命令联调及 12 组 `valkey-benchmark` 同口径对标） |
| **Stage 5.2** | `perf` LBR + `TTFB`/`TTLB` 排障与 `64KB` 单次写上限（`kMaxWritePerEvent`） | ✅ 已完成（`TTLB P99` 降 `34.9%–36.2%`，小包零回退，`>64KB` 分片回归已入 `tests/test_resp.py`） |

### 后续可选方向

- 在双机有线局域网环境下补测多机压测，进一步验证多线程 I/O 在真实网络带宽打满时的扩展收益；
- `perf` LBR 实测 `RespProtocol` 的 `tlv_buf_` 线性转译仅占 `4.48%`（实际拷贝 `2.77%`），当前刻意保留零侵入 `IProtocol` 适配器；仅在后续极端 CPU 受限场景下再评估 `IReplyWriter` 直写演进；
- 扩展 AOF / RDB 持久化（`appendonly` 与 `fsync` 策略）、更多常用命令（如 `MGET`、`HSET`、`ZRANGE`、`EXPIRE`、`SET ... EX NX`）及主从复制。

---

## 面试高频追问点清单

以下问题均可直接结合本仓库代码与 [docs/benchmarks.md](docs/benchmarks.md) 实测数据展开：

1. **网络事件循环与 `Buffer` 设计**
   - 非阻塞 Socket 下 `read()` / `write()` 返回 `-1` 且 `errno == EAGAIN` 意味着什么？为什么要忽略 `SIGPIPE`？为什么 `SIGTERM` / `SIGINT` 要配合 `self-pipe` 且不设置 `SA_RESTART`？
   - `Buffer` 为何要求所有外部偏移均相对于 `read_pos_`？这如何保证 `compact()` 或扩容不会让 `response_begin` / `out_begin_arr` 保存的回填位置失效？
   - 为什么单纯的“读空即缩容”在 Linux `4KB` 多线程场景会引发 `minor-faults` 缺页风暴？迟滞缩容（`kShrinkIdleDrains = 64`）如何在“防抖动”与“偶发大包内存回收”之间平衡？
   - `kqueue` vs `epoll` 与 `poll` 相比，为什么 16 连接小规模场景 `kqueue` 略慢 5%–8%，而 `idle=500/2000` 却能保持水平吞吐？本架构为何统一采用水平触发（LT）而非边缘触发（ET），以及为何销毁连接前必须先 `poller_.remove()` 再 `close(fd)`？
2. **内存布局与侵入式数据结构**
   - 侵入式数据结构（`HNode` / `AVLNode` / `DList` + `container_of`）相比 `std::unordered_map` / `std::set` 在堆分配次数、缓存局部性与多索引共享上的优势是什么？
   - `ZNode` 为何使用 `char name[1]` 而非 `char name[0]` 或 `char name[]` 内联字符串？在 `-Wpedantic` 下有何意义？
   - 为什么 `std::variant` + `std::unique_ptr` 在 Linux Clang 23 + `libstdc++` 下会破坏 `Entry` 的标准布局并触发 `-Winvalid-offsetof`？手写 `EntryValue` RAII 标记联合体如何保持标准布局与同等体积（macOS `80B` / Linux `96B`）？
3. **渐进式 Rehash 与哈希表调优**
   - `older` 与 `newer` 两张表共存期间，查找、插入、删除、`hm_foreach` 如何保证不丢不重？
   - 结合对照实验说明：将 `k_max_load_factor` 从 `8` 降到 `1` 的内存代价与吞吐/P99 收益如何？为什么还需要 `k_max_empty_visits = 1280` 限制单次空桶扫描？
4. **有序集合与 AVL 树**
   - `ZSet` 为何同时维护 `HMap` 与 `AVL` 双索引？`avl_offset` 如何借助 `cnt` 实现 `O(log N)` 按排名偏移？
   - Redis 生产实现为何选择跳表（Skiplist）而非 AVL 树（从范围遍历局部性、实现复杂度与旋转开销对比）？
5. **定时器、过期策略与后台线程池**
   - 为什么空闲连接超时用双向链表（`O(1)` 续期与摘除），而 Key TTL 用索引回写最小堆（`O(log N)` 更新与删除）？`*a[pos].ref = pos` 解决了 `std::priority_queue` 的什么局限？
   - 为什么必须使用 `CLOCK_MONOTONIC` 而非墙上时钟？每轮 `poller_.wait()` 后缓存 `now_ms_` 有什么收益与精度边界？
   - 后台线程池异步销毁大 `ZSet` 前，主线程必须先完成哪些摘除动作以避免数据竞争？`thread_pool_destroy` 如何避免丢任务与虚假唤醒死锁？
6. **多线程 I/O 与 RESP2 协议演进**
   - Redis 6.0 风格三阶段并行（并行读 → 主线程无锁执行 → 并行写）如何保证存储层完全无需加锁？`ready_events` 去重如何确保每个 `Conn*` 每轮只归属唯一线程？
   - `IoThreadPool::WorkerSlot` 为何按 `alignas(128)` 而非 `64` 对齐？Dekker `seq_cst` 握手协议如何同时保证“零丢唤醒”与“空闲 0% CPU”？
   - 为什么 `std::this_thread::yield()` 在 macOS 上会触发 `swtch_pri` 陷阱，而改用 `cpu_relax()` 后骤降？为什么服务端仍默认 `--io-threads 1`，以及 `T=4` 在 Linux 收益显著却在 Mac M4 小包同机回环回落的根本原因是什么？
   - `RespProtocol` 采用“复用 `tlv_buf_` 线性转译”与“重构 `KVStore` 为 `IReplyWriter` 直写”两种方案各有何优劣？为什么 `perf` LBR 实测出 `out_str`（`28.27%`）远高于 `translate_tlv → write_resp_bulk`（`4.48%` / `0x176bc7` `2.77%`）后，我们决定不做直写重构？
   - 为什么 `valkey-benchmark` 在 `P=64, d=4096` 下会呈现 `myredis` 账面延迟高于 `Valkey` 一倍的假象（`TTFB` 首包 vs `TTLB` 整批收齐）？引入 `kMaxWritePerEvent = 64 * 1024` 后，吞吐与尾延迟公平性之间呈现怎样的权衡，为何 `T=4` 几乎零吞吐代价（`wall -3.0%`）而 `T=1` 有小幅代价（`wall +8.9%`）？
