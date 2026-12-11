# myredis — 从零手写高性能 C++17 内存键值数据库

> 对应教程：[Build Your Own Redis with C/C++](https://docs.hanzel.top/redis/)（全书 14 章）
>
> 面向 **macOS (Apple Clang)** 与 **Linux (GCC/Clang)**，基于 **C++17**、`-Wall -Wextra -Wpedantic` 零警告规范与 **ASan/UBSan** 内存安全检测构建。

## 项目定位

本项目并非“成品抄写仓库”，而是一套**可直接用于系统学习与简历深挖的工程化手写脚手架**：

- **Ch.1–6 网络底座已就绪**：包含基于 `poll()` 的单线程非阻塞 Reactor 事件循环、4 字节长度前缀流式拆包、TCP 半包/粘包与 Pipelining 处理、服务端/调试客户端命令行工具，开箱即可编译运行并通过 Ch.6 并发压测。
- **Ch.7–14 核心全部留白手写**：渐进式 Rehash 侵入式哈希表、增强型侵入式 AVL 树、双索引有序集合 ZSet、侵入式双向链表空闲超时管理、索引回写最小堆 TTL 定时器、POSIX 异步线程池及协议编解码，均已提供精确头文件契约与中文引导 `TODO`，绝无算法剧透。
- **全链路闭环验收**：配套 **5 个独立 C++ 数据结构单元测试**（按数学不变式与差分模型校验）与 **1 套分章黑盒测试脚本**（覆盖 Ch.6–14 全边界与压测场景），每完成一章即可一键验收。

---

## 架构分层

项目将网络事件驱动、协议编解码、命令路由与底层数据结构清晰解耦；协议层抽象出 `IProtocol` 接口，默认使用教程二进制协议，并预留 `RespProtocol` 扩展口以便后续对接 `redis-cli` / `redis-benchmark`。

```text
                        TCP Stream (Pipelining / Half-packet)
                                         │
                                         ▼
┌────────────────────────────────────────────────────────────────────────────┐
│  应用入口层 (src/main.cpp, src/client.cpp)                                  │
│  CLI 参数解析 (--host / --port / --idle-timeout-ms) · 信号优雅退出           │
└────────────────────────────────────────┬───────────────────────────────────┘
                                         ▼
┌────────────────────────────────────────────────────────────────────────────┐
│  网络事件层 (src/net/)                                                      │
│  EventLoop (poll 非阻塞 Reactor · 乐观写 · 超时驱动)  ◀──▶  Conn (读/写 Buffer)│
│        │                                                 └─ idle_node (Ch.12)
│        │ 驱动定时器: next_timer_ms() / process_timers()                     │
└────────┼───────────────────────────────┬───────────────────────────────────┘
         │                               │ 调用 try_one_request()
         │                               ▼
         │     ┌─────────────────────────────────────────────────────────────┐
         │     │  协议抽象层 (src/protocol/)                                  │
         │     │  IProtocol (抽象接口，解耦线协议与存储引擎)                    │
         │     │    ├── BinaryProtocol : 教程小端长度前缀帧 (Echo / V1 / TLV)  │
         │     │    └── RespProtocol   : [进阶预留] RESP2 对接 redis-cli       │
         │     └─────────────────────────┬───────────────────────────────────┘
         │                               │ 解析命令参数 & 序列化响应
         ▼                               ▼
┌────────────────────────────────────────────────────────────────────────────┐
│  存储引擎层 (src/storage/kv_store.*)                                        │
│  KVStore: 命令分发 (get/set/del/keys/z*/pexpire/pttl) · 过期清理 · 异步删大Key│
└─────────────────────────┬──────────────────────────────┬───────────────────┘
                          ▼                              ▼
┌─────────────────────────────────────────┐  ┌───────────────────────────────┐
│  侵入式数据结构层 (src/ds/)              │  │  并发运行时层 (src/runtime/)    │
│  ├── hashtable.* : 渐进式 Rehash 哈希表  │  │  └── thread_pool.*            │
│  ├── avl.*       : 平衡二叉树 + cnt 排名 │  │      POSIX 线程池（大 ZSet 异步 │
│  ├── zset.*      : AVL + HMap 双索引    │  │      销毁，防止阻塞主事件循环） │
│  ├── dlist.hpp   : 双向循环链表 (空闲超时)│  └───────────────────────────────┘
│  └── heap.*      : 索引回写最小堆 (TTL)  │
└─────────────────────────────────────────┘
```

### 目录结构

```text
myredis/
├── CMakeLists.txt                  # 构建配置（C++17 / -Wall -Wextra -Wpedantic / ENABLE_ASAN）
├── README.md                       # 项目架构、快速上手、14 章打卡路线与简历进阶指南
├── src/
│   ├── common/
│   │   ├── common.hpp              # 全局常量、container_of、FNV-1a 哈希、单调时钟
│   │   └── buffer.hpp              # 字节缓冲区及小端序追加工具（进阶可优化为游标 Buffer）
│   ├── net/                        # [Ch.1-6 底座] 非阻塞 Reactor 事件循环与连接对象
│   │   ├── conn.hpp
│   │   └── event_loop.{hpp,cpp}    # （含 Ch.12 / Ch.13 定时器挂载点 TODO）
│   ├── protocol/                   # 协议解耦层
│   │   ├── protocol.hpp            # IProtocol 抽象接口
│   │   ├── binary_protocol.{hpp,cpp} # Ch.6 拆包已实现；Ch.7 V1 与 Ch.9 TLV 留 TODO
│   │   └── resp_protocol.hpp       # [简历进阶] RESP2 协议扩展骨架
│   ├── ds/                         # [Ch.8-13 手写区] 侵入式数据结构 TODO 骨架
│   │   ├── hashtable.{hpp,cpp}     # Ch.8 渐进式 Rehash 哈希表
│   │   ├── avl.{hpp,cpp}           # Ch.10 增强型 AVL 树
│   │   ├── zset.{hpp,cpp}          # Ch.11 有序集合（AVL + HMap）
│   │   ├── dlist.hpp               # Ch.12 双向循环链表
│   │   └── heap.{hpp,cpp}          # Ch.13 索引回写最小堆
│   ├── runtime/
│   │   └── thread_pool.{hpp,cpp}   # [Ch.14 手写区] POSIX 线程池
│   ├── storage/
│   │   └── kv_store.{hpp,cpp}      # [Ch.7-14 手写区] KV 存储与命令路由
│   ├── main.cpp                    # 服务端入口
│   └── client.cpp                  # 调试客户端（支持 --echo / --v1 / 默认 TLV）
└── tests/
    ├── test_redis.py               # 分章黑盒验收与压测脚本（Python 3 标准库）
    └── unit/                       # 5 个独立 C++ 单元测试
        ├── test_hashtable.cpp
        ├── test_avl.cpp
        ├── test_zset.cpp
        ├── test_heap.cpp
        └── test_thread_pool.cpp
```

---

## 快速上手

### 1. 环境要求

- C++17 编译器（macOS Apple Clang 或 Linux GCC 9+ / Clang 10+）
- CMake >= 3.16
- Python 3（仅使用标准库，用于运行分章黑盒测试）

### 2. 编译构建

**常规构建（Debug 符号 + 严格告警）：**

```bash
cmake -B build
cmake --build build -j
```

**开启 ASan + UBSan 构建（强烈推荐开发、手写数据结构与排错期间全程使用）：**

```bash
cmake -B build-asan -DENABLE_ASAN=ON
cmake --build build-asan -j
```

### 3. 启动服务端与命令行调试客户端

启动服务端（默认监听 `127.0.0.1:1234`，空闲超时 `5000ms`）：

```bash
./build/server --host 127.0.0.1 --port 1234 --idle-timeout-ms 5000
# 成功启动后 stdout 输出：
# [myredis] listening on 127.0.0.1:1234 (protocol=binary, idle_timeout_ms=5000)
```

在另一个终端使用内置 `client` 调试不同阶段协议：

```bash
# Ch.6：原始长度前缀 Echo 帧
./build/client --echo "hello myredis"

# Ch.7–8：V1 协议调试（[status][data]）
./build/client --v1 set k1 hello
./build/client --v1 get k1
./build/client --v1 del k1

# Ch.9–14：默认 TLV 协议调试（递归打印 NIL / ERR / STR / INT / DBL / ARR）
./build/client set name crane
./build/client get name
./build/client keys
./build/client zadd rank 99.5 alice
./build/client zquery rank 0 "" 0 10
./build/client pexpire name 3000
./build/client pttl name
```

### 4. 运行黑盒测试与 C++ 单元测试

**运行分章黑盒验收（自动选空闲端口并托管 server 启停）：**

```bash
# 立即验证 Ch.1–6 事件循环底座（当前开箱即 100% 通过）
python3 tests/test_redis.py --chapter 6
python3 tests/test_redis.py --chapter 6 --server ./build-asan/server

# 完成对应章节后按章验收（支持 6, 7, 8, 9, 11, 12, 13, 14）
python3 tests/test_redis.py --chapter 7
python3 tests/test_redis.py --chapter 11 --server ./build-asan/server

# 也可以连接你手动启动的 server（例如配合 lldb/gdb 断点调试）
python3 tests/test_redis.py --chapter 7 --no-spawn --host 127.0.0.1 --port 1234
```

**运行 5 个 C++ 数据结构与线程池单元测试：**

```bash
# 通过脚本统一运行（自动从 --server 同目录定位 test_*，可无缝切到 build-asan）
python3 tests/test_redis.py --unit hashtable
python3 tests/test_redis.py --unit avl --server ./build-asan/server
python3 tests/test_redis.py --unit all --server ./build-asan/server

# 或直接运行二进制 / CTest
./build-asan/test_avl
ctest --test-dir build-asan --output-on-failure
```

> **协议阶段切换提示**：当开始写 Ch.7（V1 协议）或 Ch.9（TLV 协议）时，只需在 `src/protocol/binary_protocol.cpp` 的 `BinaryProtocol::try_one_request()` 中取消对应阶段代码块的注释并注释掉旧分支即可，无需改动 `EventLoop`。

---

## 14 章手写路线与打卡清单

建议按顺序逐章推进：**先过 C++ 单元测试（开 `build-asan` 抓内存问题）→ 再接入 `KVStore` / `EventLoop` → 最后跑分章黑盒脚本验收**。

| 章节 | 核心知识点 | 需手写 / 修改的文件 | 验收命令 | 当前状态 |
| :--- | :--- | :--- | :--- | :---: |
| **Ch.1–6** | TCP Socket、长度前缀帧、非阻塞 I/O、`poll` Reactor 事件循环、半包/粘包与 Pipelining | `src/net/*`、`src/protocol/binary_protocol.cpp`（底座已内置） | `python3 tests/test_redis.py --chapter 6 --server ./build-asan/server` | ✅ 已就绪 |
| **Ch.7** | V1 命令协议解析与响应封装、`get` / `set` / `del` 基础 KV 引擎 | `src/protocol/binary_protocol.cpp`、`src/storage/kv_store.cpp` | `python3 tests/test_redis.py --chapter 7 --server ./build-asan/server` | ⬜ 待手写 |
| **Ch.8** | 侵入式链地址哈希表、二级指针删除、双表渐进式 Rehash、替换 `std::map` | `src/ds/hashtable.cpp`、`src/storage/kv_store.cpp` | `python3 tests/test_redis.py --unit hashtable --server ./build-asan/server`<br>`python3 tests/test_redis.py --chapter 8 --server ./build-asan/server` | ⬜ 待手写 |
| **Ch.9** | TLV 递归序列化协议（`NIL/ERR/STR/INT/DBL/ARR`）、`response_begin/end` 长度回填、`keys` | `src/protocol/binary_protocol.cpp`、`src/storage/kv_store.cpp` | `python3 tests/test_redis.py --chapter 9 --server ./build-asan/server` | ⬜ 待手写 |
| **Ch.10** | 侵入式 AVL 平衡树、四类旋转、`parent/height/cnt` 维护、$O(\log N)$ 按排名偏移 `avl_offset` | `src/ds/avl.cpp` | `python3 tests/test_redis.py --unit avl --server ./build-asan/server` | ⬜ 待手写 |
| **Ch.11** | 有序集合 `ZSet`（AVL + HMap 双索引）、柔性数组节点、`zadd/zrem/zscore/zquery`、类型冲突校验 | `src/ds/zset.cpp`、`src/storage/kv_store.cpp` | `python3 tests/test_redis.py --unit zset --server ./build-asan/server`<br>`python3 tests/test_redis.py --chapter 11 --server ./build-asan/server` | ⬜ 待手写 |
| **Ch.12** | 侵入式双向循环链表（`DList`）、`poll` 动态超时计算、空闲连接活跃续期与超时清理 | `src/ds/dlist.hpp`、`src/net/event_loop.cpp` | `python3 tests/test_redis.py --chapter 12 --server ./build-asan/server` | ⬜ 待手写 |
| **Ch.13** | 侵入式索引回写最小堆（`*ref = pos`）、`pexpire` / `pttl`、多定时器合并与到期批量清理 | `src/ds/heap.cpp`、`src/storage/kv_store.cpp`、`src/net/event_loop.cpp` | `python3 tests/test_redis.py --unit heap --server ./build-asan/server`<br>`python3 tests/test_redis.py --chapter 13 --server ./build-asan/server` | ⬜ 待手写 |
| **Ch.14** | POSIX 线程池（互斥锁 + 条件变量 + 优雅退出）、超过 `k_large_container_size` 阈值的大容器异步释放 | `src/runtime/thread_pool.cpp`、`src/storage/kv_store.cpp` | `python3 tests/test_redis.py --unit thread_pool --server ./build-asan/server`<br>`python3 tests/test_redis.py --chapter 14 --server ./build-asan/server` | ⬜ 待手写 |

---

## 简历进阶路线（拉开差距的工程加分项）

完成全书 14 章并通过 `build-asan` 全部测试后，可以沿以下方向继续迭代，形成**有量化指标、有架构权衡、有性能剖面证据**的简历项目亮点：

### 进阶 1：基于 `IProtocol` 实现 RESP2 协议，对接 `redis-cli` 与 `redis-benchmark`

项目已在 `src/protocol/resp_protocol.hpp` 预留了 `RespProtocol : public IProtocol` 骨架：

1. 按 RESP2 规范实现 Array (`*N\r\n`) + Bulk String (`$len\r\n...\r\n`) 流式解析（注意与 `BinaryProtocol` 一样正确处理半包返回 `StepResult::kNeedMore`）以及 Simple String (`+OK\r\n`) / Error (`-ERR ...\r\n`) / Integer (`:1\r\n`) / Bulk String / Array 响应编码。
2. 在 `src/main.cpp` 增加 `--protocol resp` 命令行选项，注入 `RespProtocol` 实例即可复用全部 `EventLoop` 与 `KVStore`，展示良好的开闭原则。
3. 使用官方工具实测并记录可写进简历的基准数据（建议在 Release `-O2` 下测试）：
   ```bash
   # 功能验证
   redis-cli -p 1234 SET hello world
   redis-cli -p 1234 GET hello

   # 吞吐与延迟压测（对比无 Pipeline 与 -P 16 Pipeline）
   redis-benchmark -p 1234 -t set,get -n 100000 -c 50 -q
   redis-benchmark -p 1234 -t set,get -n 100000 -c 50 -P 16 -q
   ```

### 进阶 2：优化 `Buffer` 消除 $O(N)$ `vector::erase` 拷贝开销

当前 `src/common/buffer.hpp` 为贴合教程使用了 `std::vector<uint8_t>`，每次 `buf_consume()` 调用 `erase()` 都会搬移剩余未读字节，在 Pipelining 或大包场景下会产生显著的 $O(N^2)$ 内存拷贝：

- **改造思路**：将 `Buffer` 封装为带 `read_pos` / `write_pos` 游标的连续缓冲区（或环形缓冲区 Ring Buffer），消费数据时仅 $O(1)$ 前移 `read_pos`；仅当尾部剩余容量不足且头部已消费空间较多时按需 `memmove` compact，或全部消费完毕时直接归零游标。
- **量化验证**：在 `redis-benchmark -P 32` 场景下，用 macOS Instruments (Time Profiler) 或 Linux `perf record` 抓取优化前后火焰图，统计 `memmove` 热点占比变化与 QPS / P99 延迟提升幅度。

### 进阶 3：多路复用后端抽象（`kqueue` / `epoll`）与持久化

- 抽象事件轮询后端，在 macOS 上接入 `kqueue`、Linux 上接入 `epoll` 替代 `poll`，解决上万空闲连接时每次 `poll()` 拷贝和扫描全量 `fd` 数组的 $O(N)$ 瓶颈。
- 探索 AOF（Append-Only File）日志持久化与 `fsync` 策略（`always` / `everysec`）。

---

## 面试高频追问点清单

将本项目写入简历前，建议逐一梳理以下高频深挖问题（都能结合你亲手写的代码与测试数据给出具体回答）：

1. **网络与事件循环**
   - 非阻塞 Socket 下 `read()` / `write()` 返回 `-1` 且 `errno == EAGAIN` 意味着什么？为什么要忽略 `SIGPIPE`？
   - TCP 为什么会出现粘包与半包？你的 `try_one_request` 循环是如何同时支持半包缓存与 Pipelining 批量拆包的？
   - 相比 `poll`，`epoll` / `kqueue` 在高并发长连接下的核心优势是什么？水平触发（LT）和边缘触发（ET）在本架构下如何取舍？
2. **内存布局与侵入式数据结构**
   - 为什么 Redis 和本项目偏爱**侵入式数据结构**（`HNode` / `AVLNode` / `DList` 嵌在宿主结构体中配合 `container_of`），而不是直接用 `std::unordered_map` / `std::set`？内存分配次数、缓存局部性（Cache Locality）与跨多索引共享同一对象有何优势？
   - `ZNode` 为什么用柔性数组（`char name[1]`）把字符串内联在结构体末尾？节省了什么开销？
3. **渐进式 Rehash**
   - 单线程事件循环下为什么不能一次性 Rehash 整张大哈希表？渐进式 Rehash 如何把 $O(N)$ 抖动分摊到每次请求的均摊 $O(1)$？
   - 在 `older` 和 `newer` 两张表同时存在期间，查找、插入、删除、`hm_foreach` 各自如何保证不丢数据、不重复？
4. **有序集合与 AVL 树**
   - `ZSet` 为什么需要同时维护 `HMap` 和 `AVL` 两套索引？各自承担什么时间复杂度的操作？
   - 如何在 AVL 树中支持 $O(\log N)$ 的 `avl_offset` 按排名偏移查询？为什么 Redis 生产实现选择了跳表（Skiplist）而不是 AVL / 红黑树（从范围遍历局部性、并发/实现复杂度、旋转开销角度对比）？
5. **定时器与过期策略**
   - 为什么空闲连接超时用**双向链表**（$O(1)$ 续期与摘除），而 Key 的 TTL 过期用**最小堆**（$O(\log N)$ 任意更新与删除）？两者各自利用了什么时间特征？
   - 索引回写最小堆中 `*a[pos].ref = pos` 解决了什么痛点（为什么标准库 `std::priority_queue` 无法满足随机 `pexpire` 更新和 `del` 删除）？
6. **线程池与工程质量**
   - 删除包含数万成员的大 ZSet 为什么会阻塞单线程 Reactor？将释放工作卸载到后台线程池时，主线程必须先完成哪些同步操作（如从 `db_` 摘除、清理 `heap_` 定时器）才能避免数据竞争？
   - `thread_pool_destroy` 如何通过互斥锁、条件变量与 `stop` 标志确保不丢队列中尚未释放的任务、不发生虚假唤醒死锁，且通过 ASan 零内存泄漏检查？
