# MyRedis 性能基准测试记录

本文件用于记录每个性能优化阶段（Stage 0–5）的**同机、同参数、隔离实例**实测数据，方便追踪真实收益并直接整理进简历。

## 测试环境

| 项目 | 值 |
| :--- | :--- |
| CPU | Apple M4（10 核） |
| 内存 | 16.0 GB |
| 操作系统 | macOS 26.7.3 (25G342) |
| 编译器 | Apple clang version 21.0.0 (`arm64-apple-darwin25.6.0`) |
| 构建类型 | Release (`-O3 -DNDEBUG -g`)，未开启 `ENABLE_LTO` |
| 基线提交 | `e1c7489`（分支 `v2`） |
| `RLIMIT_NOFILE` | 1048575（`run_bench.py` 自动尝试提升至 4096+） |

## 复现命令

```bash
# 1. 编译 Release 版本（包含 server、client、bench_redis 及 5 个单元测试）
cmake -B build-release -DCMAKE_BUILD_TYPE=Release && cmake --build build-release -j

# 2. 运行 6 场景隔离基准压测
python3 tests/run_bench.py --server ./build-release/server --bench ./build-release/bench_redis --label "Stage 0 (基线)"
```

> 说明：
> - 压测工具 `tests/bench_redis.cpp` 使用独立 `std::vector<uint8_t> + read_pos` 游标缓冲与非阻塞 `poll()` 双向驱动，确保后续改造服务端 `Buffer` 时压测端保持中立且自身不产生 $O(K^2)$ 瓶颈。
> - `P = 1` 时延迟粒度为单请求 RTT（`request`）；`P > 1` 时延迟粒度为整批流水线 RTT（`batch`）。
> - 当前 `build-release` 编译时存在 1 条既有告警：`src/ds/zset.cpp:165` 在 `-DNDEBUG` 下未使用的 `found` 变量，将在后续阶段顺手清理。

---

## Stage 0：优化前基线（Commit `e1c7489`）

| 场景 | QPS | 平均延迟 (μs) | P50 (μs) | P99 (μs) | 延迟粒度 | 服务端 RSS (MB) | 错误数 |
| :--- | ---: | ---: | ---: | ---: | :---: | ---: | ---: |
| GET 单连接 (c=1, P=1) | 68,962 | 13.9 | 13.0 | 23.0 | request | 4.5 | 0 |
| SET 并发 (c=16, P=1) | 229,559 | 61.5 | 56.0 | 155.0 | request | 11.5 | 0 |
| GET 并发 (c=16, P=1) | 243,896 | 58.3 | 56.0 | 136.0 | request | 19.5 | 0 |
| GET Pipeline (c=16, P=64) | 3,742,174 | 256.8 | 249.0 | 550.0 | batch | 19.9 | 0 |
| GET 高空闲连接 (c=16, P=1, idle=500) | 132,424 | 119.4 | 113.0 | 236.0 | request | 4.5 | 0 |
| ZQUERY (c=16, P=16) | 1,169,763 | 195.3 | 141.0 | 789.0 | batch | 2.8 | 0 |

### 回归验证状态

- `ctest --test-dir build-release`：5/5 通过（`test_hashtable` / `test_avl` / `test_zset` / `test_heap` / `test_thread_pool`）
- 集成测试：`Ch.9`（2/2）、`Ch.11`（4/4）、`Ch.12`（3/3）、`Ch.13`（4/4）、`Ch.14`（2/2）全部通过
- ASan/UBSan 压测冒烟（`mixed -c 4 -P 16 -n 2000 --idle-conns 10 -r 500`）：`errors=0`、`exit=0`

### `GET Pipeline (c=16, P=64)` CPU 热点采样（`sample` 2s）

使用 `bench_redis --test get -c 16 -P 64 -n 10000000 --keysize 32 -d 128 -r 50000` 触发持续负载（3,286,959 QPS），剔除 4 个在 `__psynch_cvwait` 上休眠的后台线程池线程（6,748 采样）后，主线程 Top 热点如下：

| 热点函数 | 采样数 | 根因归属 | 对应优化阶段 |
| :--- | ---: | :--- | :--- |
| `hm_lookup` | 328 | 负载因子 8 导致链表较长、指针跳跃 cache miss | Stage 3（哈希表调优） |
| `_platform_memmove` | 239 | `buf_consume` 调用 `vector::erase` 引起 $O(K^2)$ 左移 | **Stage 1（游标 Buffer）** |
| `write` / `read` / `poll` | 202 / 86 / 41 | 系统调用与 `poll()` 线性扫描（`idle=500` QPS 从 243k 跌至 132k） | **Stage 2（`kqueue`/`epoll`）** |
| `_xzm_free` + `_free` + `_platform_memset` + `malloc` / `new` + `__bzero` + `parse_req` + `basic_string::__grow_by_and_replace` | 434+ | 每次 `GET` 构造 `vector<string> cmd`、`string(len, '\0')`、`LookupKey` 深拷贝 | **Stage 1（`string_view` 零拷贝）** |
| `KVStore::do_request` | 81 | 字符串命令分支线性比较 | Stage 3（命令分发优化） |

### 为什么下一步优先做 Stage 1

火焰图清晰表明：**主线程约一半的 CPU 时间消耗在 `_platform_memmove`（`buf_consume` 的 `vector::erase`）和每请求高频 `malloc`/`free`/`memset`（`std::vector<std::string>` 与 `LookupKey` 深拷贝）上**。因此 Stage 1 优先落地「游标 Buffer + `std::string_view` 零拷贝解析」，预计在 `GET Pipeline`、`GET/SET 并发` 和 `ZQUERY` 场景均会带来最显著的收益。

## Stage 1：游标 Buffer + `std::string_view` 零拷贝（基于 `e1c7489`，未提交）

### 改动要点

1. **原始内存游标 `Buffer`**（`src/common/buffer.hpp`）：以 `read_pos_` / `write_pos_` / `cap_` 取代 `std::vector<uint8_t>`，消费降至均摊 $O(1)$，提供 `prepare_write()`/`commit_write()`、`compact()` 按需紧缩及 >128KB 读空自动缩回 16KB；所有外部偏移均相对 `read_pos_`。
2. **零多余拷贝直接 `read()`**（`src/net/event_loop.cpp`、`src/client.cpp`）：去掉 64KB 栈缓冲二次拷贝，直接向 `incoming` 尾部预留空间读取（空缓冲 16KB、半包续读 64KB）。
3. **热路径零拷贝解析与整数/浮点解析加速**（`src/protocol/binary_protocol.{hpp,cpp}`、`src/storage/kv_store.{hpp,cpp}`）：`parse_req` 改用 `std::vector<std::string_view>` 并跨请求复用 `cmd_buf_`；`LookupKey::key` 改为 `std::string_view`；`do_set` 复用原有 `std::string` 容量；`str2dbl`/`str2int` 升级为 C++17 `std::from_chars`。
4. **单元测试**（`tests/unit/test_buffer.cpp`）：覆盖游标复用、紧缩、带死区扩容、前置未读字节回填不变式、`truncate` 与空闲缩容、移动语义；Release 与 ASan/UBSan 双套 `ctest` **6/6 通过**。

### 6 场景实测对比（独享无并发干扰复测）

| 场景 | Stage 0 QPS | Stage 1 QPS | QPS 变化 | Stage 1 平均 (μs) | Stage 1 P50 (μs) | Stage 0 → 1 P99 (μs) | P99 变化 | 延迟粒度 | RSS (MB) | 错误数 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: | ---: | ---: |
| GET 单连接 (c=1, P=1) | 68,962 | 71,790 | **+4.1%** | 13.4 | 13.0 | 23.0 → 33.0 | +43.5% | request | 4.3 | 0 |
| SET 并发 (c=16, P=1) | 229,559 | 262,112 | **+14.2%** | 54.5 | 54.0 | 155.0 → 108.0 | **-30.3%** | request | 11.6 | 0 |
| GET 并发 (c=16, P=1) | 243,896 | 244,550 | +0.3% | 58.5 | 58.0 | 136.0 → 118.0 | **-13.2%** | request | 19.6 | 0 |
| GET Pipeline (c=16, P=64) | 3,742,174 | 6,853,595 | **+83.1%** | 133.5 | 128.0 | 550.0 → 301.0 | **-45.3%** | batch | 20.0 | 0 |
| GET 高空闲连接 (c=16, P=1, idle=500) | 132,424 | 125,294 | -5.4% | 124.3 | 111.0 | 236.0 → 324.0 | +37.3% | request | 4.7 | 0 |
| ZQUERY (c=16, P=16) | 1,169,763 | 2,120,475 | **+81.3%** | 108.2 | 105.0 | 789.0 → 222.0 | **-71.9%** | batch | 2.9 | 0 |

> 注：`P=1` 场景主要受内核 loopback RTT 与 `poll()` 扫描主导（`idle=500` 仍只有 ~125k QPS，单次微秒级尾延迟偶有系统调度抖动）；而 CPU/内存热路径主导的 `GET Pipeline` 与 `ZQUERY` 分别暴涨 **+83.1%** 与 **+81.3%**，P99 分别骤降 **-45.3%** 与 **-71.9%**。另 `Ch.14` 黑盒测试中 `del 2000 成员` 耗时从 `0.19ms` 降至 `0.08ms`，并发 `(set+get)` 最大延迟从 `2.64ms` 降至 `0.34ms`。

### `GET Pipeline (c=16, P=64)` CPU 热点变化（`sample` 2s）

使用 `--test get -c 16 -P 64 -n 15000000 --keysize 32 -d 128 -r 50000` 触发持续负载（6,446,573 QPS），完整报告已保留至 `build-release/stage1_sample.txt`。剔除 4 个休眠的后台线程池线程（`__psynch_cvwait` 6,844 采样）后，对比如下：

| 热点函数 | Stage 0 采样 | Stage 1 采样 | 说明 |
| :--- | ---: | ---: | :--- |
| `malloc` / `free` / `operator new` / `_platform_memset` / `__bzero` | 434+ | **< 5（消失）** | 零拷贝 `string_view` + 复用 `cmd_buf_` + `LookupKey` 彻底消灭每请求堆分配与清零 |
| `_platform_memmove` | 239 | **18 (-92.5%)** | 游标 `Buffer` 消灭 `vector::erase` 的 $O(K^2)$ 左移拷贝 |
| `hm_lookup` | 328 | **458** | 当前**第一大热点**（总吞吐接近翻倍后占比凸显）→ **Stage 3 目标** |
| `poll` | 41 | **287** | 当前**第二大热点**（且 `idle=500` 腰斩）→ **Stage 2 目标** |
| `write` / `read` | 202 / 86 | 277 / 185 | 吞吐近翻倍后的系统调用正常占比上升 |
| `KVStore::do_request` | 81 | **224** | 命令字符串分支线性比较 → **Stage 3 目标** |
| `Buffer::ensure_writable` | — | 64 | 仅在缓冲扩容或紧缩时出现 |

### 回归验证状态

- `build-release` 与 `build-asan` 均成功，Stage 1 修改/新增文件 **0 警告**
- `ctest --test-dir build-release` 与 `ctest --test-dir build-asan`：均 **6/6 通过**
- 集成测试：`Ch.9`（2/2）、`Ch.11`（4/4，Release 与 ASan 双通过）、`Ch.12`（3/3）、`Ch.13`（4/4）、`Ch.14`（2/2）全部通过
- ASan 压测冒烟（`mixed -c 4 -P 64 -n 4000 --keysize 32 -d 128 -r 500`）与 `client set/get/del` 冒烟：`errors=0`、`exit=0`

## Stage 2：跨平台 `Poller`（macOS `kqueue` / Linux `epoll`）（基于 `e1c7489` + Stage 1，未提交）

### 改动要点

1. **跨平台 `Poller` 抽象**（`src/net/poller.{hpp,cpp}`）：以 Pimpl 封装 macOS/BSD `kqueue`、Linux `epoll`（及通用 `poll` 兜底），统一水平触发（LT）语义，事件等待从 $O(\text{总连接数})$ 降至 $O(\text{活跃连接数})$。
2. **增量事件同步与防 fd 复用竞态**（`src/net/conn.hpp`、`src/net/event_loop.{hpp,cpp}`）：`Conn::watched_events` 记录内核已注册事件，仅在读写意愿真正变化时提交 `kevent`/`epoll_ctl`；销毁连接前先调用 `poller_.remove()` 再 `::close(fd)`；同批事件先处理已有连接再延迟 `handle_accept()`。
3. **启动日志与单元测试**（`src/main.cpp`、`tests/unit/test_poller.cpp`）：启动日志新增 `poller=kqueue`；新增 3 组管道单测覆盖读写触发、取消监听、`HUP` 与 fd 复用。

### 6 场景实测对比（独享串行运行）

| 场景 | Stage 1 QPS | Stage 2 QPS | vs S1 QPS | vs S0 QPS | Stage 2 平均 (μs) | Stage 2 P50 (μs) | Stage 1 → 2 P99 (μs) | vs S1 P99 | vs S0 P99 | RSS (MB) | 错误数 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| GET 单连接 (c=1, P=1) | 71,790 | 71,195 | -0.8% | +3.2% | 13.4 | 13.0 | 33.0 → 25.0 | **-24.2%** | +8.7% | 4.4 | 0 |
| SET 并发 (c=16, P=1) | 262,112 | 249,592 | -4.8% | +8.7% | 63.1 | 59.0 | 108.0 → 165.0 | +52.8% | +6.5% | 11.6 | 0 |
| GET 并发 (c=16, P=1) | 244,550 | 231,555 | -5.3% | -5.1% | 67.9 | 63.0 | 118.0 → 166.0 | +40.7% | +22.1% | 19.7 | 0 |
| GET Pipeline (c=16, P=64) | 6,853,595 | 6,309,085 | -7.9% | **+68.6%** | 145.6 | 138.0 | 301.0 → 314.0 | +4.3% | **-42.9%** | 20.0 | 0 |
| GET 高空闲连接 (c=16, P=1, idle=500) | 125,294 | **239,776** | **+91.4%** | **+81.1%** | 66.0 | 62.0 | 324.0 → **144.0** | **-55.6%** | **-39.0%** | 4.7 | 0 |
| ZQUERY (c=16, P=16) | 2,120,475 | 2,114,899 | -0.3% | **+80.8%** | 109.2 | 103.0 | 222.0 → 223.0 | +0.5% | **-71.7%** | 2.9 | 0 |

### 补充验证：`idle=2000` 高空闲长连接

| 场景 | QPS | 平均延迟 (μs) | P50 (μs) | P95 (μs) | P99 (μs) | 服务端 RSS (MB) | 错误数 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| GET 高空闲连接 (c=16, P=1, idle=2000) | **233,071** | 67.2 | 66.0 | 102.0 | 135.0 | 4.8 | 0 |

> 关键洞察（典型的真实工程权衡）：在仅 16 条活跃连接且 `idle=0` 的小规模场景下，`poll()` 数组只有 18 项（每项 8B），而 `kqueue` 的 `struct kevent`（32B）与读/写双 filter 切换略重约 5%–8%；但一旦连接数升至 **500～2000**，`kqueue` 完全免疫空闲连接干扰——`idle=0 / 500 / 2000` 吞吐保持 **231k / 239k / 233k QPS** 的水平直线，RSS 仅 **4.8 MB**（对比 `poll` 在 `idle=500` 时已腰斩至 125k）。

### `GET Pipeline (c=16, P=64)` CPU 热点变化（`sample` 2s）

使用 `--test get -c 16 -P 64 -n 15000000 --keysize 32 -d 128 -r 50000` 触发持续负载（6,113,072 QPS），完整报告已保留至 `build-release/stage2_sample.txt`。剔除 4 个休眠后台线程（`__psynch_cvwait` 6,804 采样）后：

| 热点函数 | Stage 1 采样 | Stage 2 采样 | 说明 |
| :--- | ---: | ---: | :--- |
| `poll` → `kevent` | 287 | **112 (-61.0%)** | 事件等待系统调用采样大幅下降 |
| `hm_lookup` | 458 | **508** | 当前**遥遥领先第一大热点** → **Stage 3 目标** |
| `KVStore::do_request` | 224 | **271** | 字符串命令分支线性比较 → **Stage 3 目标** |
| `write` / `read` | 277 / 185 | 351 / 178 | 系统调用固有开销 |
| `Buffer::ensure_writable` | 64 | 73 | 缓冲扩容/紧缩 |

### 回归验证状态

- `build-release` 与 `build-asan` 均成功，Stage 2 修改/新增文件 **0 警告**
- `ctest --test-dir build-release` 与 `ctest --test-dir build-asan`：均 **7/7 通过**
- 集成测试：`Ch.9`（2/2）、`Ch.11`（4/4）、`Ch.12`（3/3）、`Ch.13`（4/4）、`Ch.14`（2/2）全部通过（`Ch.14` `del 2000 成员` `0.06ms`，并发常规命令 `20,412` 次）
- ASan 冒烟（`mixed -c 4 -P 64 -n 4000 --idle-conns 50 -r 500`）：日志确认 `poller=kqueue`，`errors=0`、`exit=0`

## Stage 3：哈希表调优、64 位分块哈希、`Entry` 瘦身与时钟缓存（基于 `03ddba1`）

### 改动要点

1. **64 位 8 字节分块哈希**（`src/common/common.hpp`）：以 MurmurHash64A 风格分块哈希替代逐字节 32 位哈希，32 字节 key 循环次数从 32 次降至 4 次，碰撞率更低。
2. **哈希表默认负载因子 1 + 空桶扫描上限**（`src/ds/hashtable.cpp`）：`k_max_load_factor` 从 `8` 调优为 `1`（对齐真 Redis `dict`），并增加 `k_max_empty_visits = k_rehashing_work * 10`（1280）防止稀疏表连续空桶扫描引起 P99 毛刺；同时支持 `MYREDIS_MAX_LOAD_FACTOR` 编译期覆写做对照实验。
3. **`Entry` 内存瘦身（`144B → 80B`，-44.4%）**（`src/storage/kv_store.{hpp,cpp}`）：以 `std::variant<std::monostate, std::string, ZSetPtr>` 按需存放字符串或 `ZSet` 指针，消除每个纯字符串键白占 64B 空 `ZSet`，整条 `Entry` 落入 Apple M4 单条 128B 缓存行（实测 `sizeof(Entry)=80`, `sizeof(HNode)=16`, `sizeof(ZSet)=64`, `sizeof(std::string)=24`）。
4. **命令长度 `switch` 快速分发 + 超大 `keys` 提前止损**（`src/storage/kv_store.cpp`）：按命令长度分流避免逐条线性字符串比较；`cb_keys` 累计载荷超过 `k_max_msg` 立即终止遍历。
5. **事件循环时钟缓存 & 零警告收口**（`src/net/event_loop.{hpp,cpp}`、`src/ds/zset.cpp`）：每轮 `poller_.wait()` 返回后仅刷新一次 `now_ms_` 供本轮共用；`zset_delete` 改为按指针直接摘除并消除 `zset.cpp:165` 的 `-DNDEBUG` 告警，实现**全仓 0 错误、0 警告**。

### 6 场景实测对比（独享串行运行）

| 场景 | Stage 2 QPS | Stage 3 QPS | vs S2 QPS | vs S0 QPS | Stage 3 平均 (μs) | Stage 3 P50 (μs) | Stage 2 → 3 P99 (μs) | vs S2 P99 | vs S0 P99 | RSS (MB) | 错误数 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| GET 单连接 (c=1, P=1) | 71,195 | 72,081 | +1.2% | +4.5% | 13.3 | 13.0 | 25.0 → **21.0** | **-16.0%** | -8.7% | **3.8** | 0 |
| SET 并发 (c=16, P=1) | 249,592 | 230,081 | -7.8% | +0.2% | 68.8 | 64.0 | 165.0 → 148.0 | **-10.3%** | -4.5% | **10.0** | 0 |
| GET 并发 (c=16, P=1) | 231,555 | **273,582** | **+18.1%** | **+12.2%** | 57.9 | 57.0 | 166.0 → **101.0** | **-39.2%** | **-25.7%** | **16.7** | 0 |
| **GET Pipeline (c=16, P=64)** | 6,309,085 | **10,934,419** | **+73.3%** | **+192.2%** | 83.6 | 75.0 | 314.0 → **177.0** | **-43.6%** | **-67.8%** | **17.0** | 0 |
| **GET 高空闲连接 (c=16, P=1, idle=500)** | 239,776 | **263,247** | **+9.8%** | **+98.8%** | 60.0 | 59.0 | 144.0 → **110.0** | **-23.6%** | **-53.4%** | **4.2** | 0 |
| ZQUERY (c=16, P=16) | 2,114,899 | **2,174,338** | +2.8% | **+85.9%** | 109.0 | 101.0 | 223.0 → **217.0** | -2.7% | **-72.5%** | 3.2 | 0 |

### 哈希表负载因子对照实验（50,000 键，c=16，P=64，独立构建复测）

| 负载因子 (`LF`) | `SET` Pipeline QPS | `GET` Pipeline QPS | `GET` batch P99 (μs) | 50k 键 RSS (MB) |
| :---: | ---: | ---: | ---: | ---: |
| **1（默认）** | 6,370,923 | **11,187,142** | **188.0** | 10.0 |
| 2 | 5,942,940 | 10,286,249 | 192.0 | 9.8 |
| 4 | 6,135,612 | 9,113,382 | 209.0 | 9.6 |
| 8（原教程值） | 6,024,081 | 8,167,388 | 249.0 | 9.5 |

> 结论：将负载因子从 `8` 降到 `1`，仅多占 **0.5 MB（+5.3%）** 桶数组内存，换来 `GET Pipeline` 从 **8.17M 飙升至 11.19M QPS（+37.0%）**、`P99` 从 **249.0 μs 降至 188.0 μs（-24.5%）**，呈极其平滑的单调收益曲线。

### `GET Pipeline (c=16, P=64)` CPU 热点变化（`sample` 2s）

使用 `--test get -c 16 -P 64 -n 25000000 --keysize 32 -d 128 -r 50000` 触发持续负载（**10,189,051 QPS**），完整报告已保留至 `build-release/stage3_sample.txt`。剔除 4 个休眠后台线程（`__psynch_cvwait` 6,860 采样）后：

| 热点函数 | Stage 2 采样 (6.11M QPS) | Stage 3 采样 (10.19M QPS) | 说明 |
| :--- | ---: | ---: | :--- |
| `hm_lookup` | 508 | **342 (-32.7%)** | 按每百万 QPS 折算开销降幅近 **60%** |
| `KVStore::do_request` | 271 | **75 (-72.3%)** | 按命令长度 `switch` 分流大幅削减比较开销 |
| `write` / `read` / `kevent` | 351 / 178 / 112 | **444 / 266 / 150** | 用户态已基本榨干，**系统调用现已成为第一大瓶颈（合计 860 采样）** |
| `Buffer::ensure_writable` | 73 | 137 | 千万 QPS 下写入频次剧增 |

### 回归验证状态

- `build-release` 与 `build-asan` **全仓 0 错误、0 警告**（既有 `src/ds/zset.cpp:165` 告警已消除）
- `ctest --test-dir build-release` 与 `build-asan`：均 **7/7 通过**（含新增 `test_hashtable` 极度稀疏表 rehash 空桶扫描上限用例）
- 集成测试：`Ch.9`（2/2）、`Ch.11`（4/4）、`Ch.12`（3/3）、`Ch.13`（4/4）、`Ch.14`（2/2）全部通过（`Ch.14` `del 2000 成员` `0.07ms`，并发常规命令 `20,440` 次）
- ASan 冒烟（`Ch.11` + `Ch.13` + `mixed -c 4 -P 64 -n 4000 --idle-conns 20 -r 500`）：`836,981 QPS`、`errors=0`、`exit=0`

## Stage 4：Redis 6.0 风格多线程 I/O（基于 `08b0e68`）

### 改动要点

1. **三阶段并行架构**（`src/net/io_thread_pool.{hpp,cpp}`、`src/net/event_loop.{hpp,cpp}`）：
   - `Phase A`：多个 I/O 线程并行非阻塞 `read()` 到各自独占的 `Conn::incoming`；
   - `Phase B`：主线程独自顺序解析并执行 `KVStore` 命令（**存储层完全无锁**）；
   - `Phase C`：多个 I/O 线程并行非阻塞 `write()` 各自独占的 `Conn::outgoing`。
   - 每个 `Conn*` 每轮经 `ready_events` 去重后最多分配给一个线程；默认 `--io-threads 1` 走纯单线程直通快路径（零额外队列与屏障开销）。
2. **缓存行防伪共享 & 混合唤醒**：辅助线程槽位按 `alignas(128)` 对齐（覆盖 Apple Silicon 128B 缓存行）；采用 Dekker `seq_cst` 握手协议在“短自旋”与“条件变量休眠”之间切换（零丢唤醒、空闲 0% CPU）；低并发（`< max(8, 2 * T)`）直接在主线程内联执行。
3. **CLI 与测试**：`server` 新增 `--io-threads <N>`（1–64，默认 1）并在启动日志打印 `io_threads=N`；`tests/run_bench.py` 支持透传 `--io-threads`；新增 `tests/unit/test_io_threads.cpp`（3 组用例覆盖内联、精确一次并行派发、休眠再唤醒与幂等停机）。

### 真实排障记录：`sample` 抓出 macOS `swtch_pri` 陷阱

初版在 `IoThreadPool` 自旋中调用 `std::this_thread::yield()`（且 `kWorkerSpinLimit=4000` 过短），导致 `--io-threads 4` 在 `GET c=64/P=64/d=128` 下虽然主线程 `write` 采样从 `444` 降至 `155`，但 `std::this_thread::yield()` 触发 macOS `swtch_pri` 内核陷阱高达 **1,739 采样**（远超 `read`+`write` 总和），拖垮整批屏障。

修复：改用 CPU 级 `yield`/`pause` 指令（`cpu_relax()`）替代高频 `std::this_thread::yield()`，将 `kWorkerSpinLimit` 放宽至 `100000`（约 0.25–0.5 ms，覆盖 Phase B 间隙），将并行触发阈值调至 `max(8, 2 * T)` 后：
- `swtch_pri` 采样骤降：**1,739 → 176（-89.9%）**；
- `io-threads=4` 标准场景全面回升：`SET 并发` **+21.7%**、`GET 并发` **+27.2%**、`GET Pipeline` **+6.5%**、`idle=500` **+20.0%**、`ZQUERY` **+31.3%**。

### 标准 6 场景对比（`--io-threads 1` vs `--io-threads 4` 修复后）

| 场景 | `T=1` QPS | `T=4` (修复前) QPS | `T=4` (修复后) QPS | `T=1` P99 (μs) | `T=4` (修复后) P99 (μs) | `T=1` vs S0 QPS | RSS (MB) | 错误数 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| GET 单连接 (c=1, P=1) | 71,886 | 74,940 | 73,824 | 23.0 | 29.0 | +4.2% | 3.9 | 0 |
| SET 并发 (c=16, P=1) | 221,697 | 132,662 | 161,507 | 213.0 | 226.0 | -3.4% | 10.0 | 0 |
| GET 并发 (c=16, P=1) | 267,472 | 132,323 | 168,261 | 115.0 | 198.0 | +9.7% | 16.7 | 0 |
| GET Pipeline (c=16, P=64) | **10,282,521** | 5,424,381 | 5,774,508 | **190.0** | 379.0 | **+174.8%** | 17.0 | 0 |
| GET 高空闲 (c=16, P=1, idle=500) | 251,004 | 134,840 | 161,843 | 135.0 | 215.0 | +89.5% | 4.2 | 0 |
| ZQUERY (c=16, P=16) | 2,017,402 | 1,283,813 | 1,685,975 | 234.0 | 305.0 | +72.5% | 3.2 | 0 |

### 线程数 `1 / 2 / 4 / 8` 扩展性对照（修复后，串行运行）

| 负载场景 | `T=1` QPS (P99) | `T=2` QPS (P99) | `T=4` QPS (P99) | `T=8` QPS (P99) | `T=2` vs `T=1` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `get_c16_p64_d128` | 9,964,104 (193 μs) | 7,627,195 (257 μs) | 5,526,339 (392 μs) | 11,466,696\* (136 μs) | -23.5% |
| `get_c64_p64_d128` | 10,472,648 (768 μs) | **10,528,227 (643 μs)** | 7,233,999 (936 μs) | 5,816,789 (1,156 μs) | **+0.5% / P99 -16.3%** |
| `get_c32_p64_d1024` | 6,069,714 (691 μs) | **6,770,244 (589 μs)** | 4,569,601 (784 μs) | 4,094,864 (861 μs) | **+11.5% / P99 -14.8%** |
| `get_c32_p64_d4096` | 2,206,981 (1,810 μs) | **2,467,807 (1,588 μs)** | 1,979,957 (1,955 μs) | 1,818,529 (1,999 μs) | **+11.8% / P99 -12.3%** |
| `get_c64_p64_d4096` | 2,167,689 (3,633 μs) | — | 1,815,604 (3,931 μs) | — | — |

> \* 注：`get_c16_p64_d128` 下 `T=8` 触发了 `threshold_ = max(8, 2 * 8) = 16` 内联保护（每轮就绪连接不足 16，自动走零同步开销路径）。

### 客观结论（与真 Redis 6.0 官方调优原则完全吻合）

1. **何时赚到收益**：在并发足够高且单次载荷较大（`1KB` / `4KB`）时，**`T=2` 全面优于 `T=1`**（吞吐 **+11.5% / +11.8%**，P99 同步降低 **12.3%–16.3%**）。
2. **为何 `T=4`/`T=8` 在同机 loopback 上回落**：Apple M4 仅 4 个性能大核（P-core），同机 `bench_redis` 自身启动 16–64 个线程争抢 CPU，额外自旋的 I/O 线程溢到能效小核（E-core）后反而拉长同步屏障尾延迟（`stage4_sample.txt` 中 `worker_main` 1,040、`dispatch` 320 采样均为等待彼此对齐的自旋）。
3. **默认策略**：因此本实现与真 Redis 6.0 保持一致——**默认 `--io-threads 1`**，小包/低并发不开启多线程 I/O，只在多机网络带宽打满、大并发大载荷场景下按物理大核数适度开启（如 `2` 线程）。

### 回归验证状态

- `build-release` 与 `build-asan` **全仓 0 错误、0 警告**
- `ctest --test-dir build-release` 与 `build-asan`：均 **8/8 通过**（含 `test_io_threads`）
- `--io-threads 1` 与 `--io-threads 4` 两套 `Ch.9 / 11 / 12 / 13 / 14` 集成测试全部通过（`T=4` 下 `Ch.14` `del 2000 成员` `0.04ms`，并发常规命令 `20,526` 次）
- ASan 多线程冒烟（`--io-threads 4`，`mixed -c 16 -P 64 -n 16000 -d 1024 --idle-conns 20`）：`errors=0`、`exit=0` 零泄漏零 UB

---

## Linux x86_64 实测与跨平台验证（Arch Linux / i7-13650HX）

在另一台原生 Arch Linux 游戏本（`y7000`）的本机回环 `127.0.0.1` 上完成真实 `epoll` 与 x86_64 `pause` 分支的编译、功能验收与严格串行压测（**严格仅在 Linux 同机内对比 Stage 0 与 Stage 4，不与 Mac M4 混算提升百分比**）。

### 测试环境

| 项目 | 值 |
| :--- | :--- |
| CPU | 13th Gen Intel Core i7-13650HX（14 核 20 线程：6 P-core `0-11` / 8 E-core `12-19`，最高 4.9 GHz，L3 24 MiB） |
| 内存 | 23 GiB（可用约 20 GiB） |
| 操作系统 / 内核 | Arch Linux（`7.3.6-zen1-2-zen`，`x86_64`） |
| 编译器 | GCC `16.2.1`（主构建）/ Clang `23.1.5`（跨编译器校验） |
| 电源 / 调频 | `ADP0 online=1`（插电），`intel_pstate` / `powersave` / `balance_performance`，压测前 `load average: 0.07` |
| 构建方式 | 因远端未安装 `cmake`（亦未改动系统包），直接复用 `CMakeLists.txt` 完全相同的源码列表与参数调用 `g++` / `clang++`（Release `-std=c++17 -Wall -Wextra -Wpedantic -g -O3 -DNDEBUG -pthread`） |
| `RLIMIT_NOFILE` | 软 1024 / 硬 524288（`run_bench.py` 自动提升至 4096，`idle=2000` 场景设 `ulimit -n 8192`） |
| 网络说明 | 有线网卡 `enp12s0` 未连接，仅 Wi-Fi 在线，因此全部压测均在 `y7000` 本机 `127.0.0.1` 完成 |

### 跨平台验证与两项告警修复

在 `y7000` 首次编译时捕获并修复了两项隐藏在 macOS 之外的跨平台告警：
1. **`src/net/poller.cpp`**：`set_cloexec()` 与 `#include <fcntl.h>` 仅在 `kqueue` 分支调用，Linux 走 `epoll_create1(EPOLL_CLOEXEC)` 时触发 `-Wunused-function`。已用 `#if defined(__APPLE__) || defined(__FreeBSD__)` 精准包裹。
2. **`src/storage/kv_store.hpp` / `kv_store.cpp`**：在 Linux `clang++ 23` + `libstdc++` 下，`std::unique_ptr`（空删除器）与 `std::variant` 导致 `Entry` 不满足 `std::is_standard_layout`，对 `container_of(offsetof)` 报出 **14 条 `-Winvalid-offsetof` 告警**。已将 `Entry::val` 改为手写标准布局 RAII 标记联合体 `EntryValue`（并新增 `static_assert(std::is_standard_layout_v<Entry>)`），三端体积保持不变（macOS `80B` / Linux `96B`）。

修复后全量验收结果：
- **5 套构建全部 0 错误、0 警告**：Mac Apple Clang Release/ASan、Linux GCC 16 Release/ASan、Linux Clang 23 Release
- **后端确认**：启动日志输出 `poller=epoll`（`io_threads=1` 与 `io_threads=4`）
- **Linux `libstdc++` 类型体积**（GCC 与 Clang 一致）：`Entry=96B`、`EntryValue=40B`、`HNode=16B`、`ZSet=64B`、`std::string=32B`、`std::is_standard_layout_v<Entry>=1`
- **单元测试**：Linux Release 与 ASan 均 **8/8 通过**；Mac Release 与 ASan 均 **8/8 通过**
- **集成测试**：`T=1` 与 `T=4` 下 `Ch.9 / 11 / 12 / 13 / 14` 全部通过（`T=1` 下 `Ch.14` `del 2000 成员` `0.06ms`、并发 `24,656` 次、最大延迟 `0.69ms`；`T=4` 下 `0.07ms`、并发 `25,328` 次、最大延迟 `0.68ms`）
- **ASan/UBSan 多线程冒烟**（`--io-threads 4`，`mixed -c 16 -P 64 -n 16000 -d 1024 --idle-conns 20`）：`668,246 QPS`、`errors=0`、`exit=0`、零泄漏零 UB

### 标准 6 场景同机对比（Linux Stage 0 `802aa0a` vs Stage 4 `T=1` / `T=4`）

| 场景 | Stage 0 QPS | Stage 4 `T=1` QPS (`vs S0`) | Stage 4 `T=4` QPS (`vs S0` / `vs T=1`) | S0 → `T=1` → `T=4` P99 (μs) | RSS `T=1`/`T=4` (MB) | 错误数 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| GET 单连接 (c=1, P=1) | 143,121 | 166,479 (+16.3%) | 162,132 (+13.3%) | 20.0 → 12.0 → 13.0 | 6.6 / 6.6 | 0 |
| SET 并发 (c=16, P=1) | 401,553 | 430,856 (+7.3%) | **590,850** (+47.1% / **+37.1%**) | 78.0 → 71.0 → 94.0 | 12.4 / 12.5 | 0 |
| GET 并发 (c=16, P=1) | 411,005 | 407,538 (-0.8%) | **627,077** (+52.6% / **+53.9%**) | 73.0 → 79.0 → 54.0 | 19.2 / 19.3 | 0 |
| GET Pipeline (c=16, P=64) | 4,999,150 | **10,253,976** (+105.1%) | **12,807,736** (+156.2% / **+24.9%**) | 405.0 → 194.0 → **127.0** | 19.3 / 19.5 | 0 |
| GET 高空闲连接 (c=16, P=1, idle=500) | 184,726 | **428,385** (+131.9%) | **533,204** (+188.6% / **+24.5%**) | 125.0 → 70.0 → 101.0 | 6.7 / 6.8 | 0 |
| ZQUERY (c=16, P=16) | 2,031,604 | 2,158,389 (+6.2%) | **3,029,108** (+49.1% / **+40.3%**) | 238.0 → 291.0 → **127.0** | 5.4 / 5.5 | 0 |

- **`idle=2000` 补充验证（`T=1`）**：`402,605 QPS`，平均延迟 `36.8 μs`，P50 `33.0 μs`，P99 `81.0 μs`，RSS `6.9 MB`（`7,068 KB`），`errors=0`——与 `idle=0`（`407,538`）和 `idle=500`（`428,385`）几乎持平，验证 `epoll` 在高空闲连接下稳定为 $O(\text{活跃数})$。

### 线程扩展性对照（不绑核 vs `taskset` 物理 P-core 隔离）

**A. 不绑核（`T=1 / 2 / 4 / 6`）**

| 负载场景 | `T=1` QPS (P99) | `T=2` QPS (P99) | `T=4` QPS (P99) | `T=6` QPS (P99) | 峰值 vs `T=1` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `get_c16_p64_d128` | 10,328,993 (191 μs) | 12,632,412 (141 μs) | **13,604,834 (133 μs)** | 10,730,059 (221 μs) | **+31.7%** (`T=4`) |
| `get_c64_p64_d128` | 8,754,052 (1,295 μs) | **11,345,776 (873 μs)** | 10,893,692 (1,194 μs) | 8,142,375 (1,433 μs) | **+29.6%** (`T=2`) |
| `get_c32_p64_d1024` | 4,009,009 (1,006 μs) | **4,716,744 (1,002 μs)** | 4,553,920 (913 μs) | 4,592,980 (1,150 μs) | **+17.7%** (`T=2`) |
| `get_c32_p64_d4096` | **1,416,452 (2,782 μs)** | 859,379 (4,660 μs) | 819,903 (4,810 μs) | 615,345 (5,045 μs) | -39.3% (`T=2`) |

**B. `taskset` 物理 P-core 隔离（超线程兄弟为 `0-1,2-3,4-5,6-7,8-9,10-11`；`T=1/2/4` 服务端 `0,2,4,6`、压测端 `8-19`；`T=6` 服务端 `0,2,4,6,8,10`、压测端 `12-19`）**

| 负载场景 | `T=1` QPS (P99) | `T=2` QPS (P99) | `T=4` QPS (P99) | `T=6` QPS (P99) | 峰值 vs `T=1` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `get_c64_p64_d128` | 9,841,075 (804 μs) | 12,308,992 (632 μs) | **12,564,581 (1,204 μs)** | 11,310,551 (1,232 μs) | **+27.7%** (`T=4`) |
| `get_c32_p64_d1024` | 4,267,985 (930 μs) | 5,089,746 (771 μs) | 5,022,225 (651 μs) | **5,681,521 (688 μs)** | **+33.1%** (`T=6`) |
| `get_c32_p64_d4096` | **1,627,149 (2,396 μs)** | 705,242 (5,584 μs) | 687,543 (5,786 μs) | 813,274 (8,167 μs) | -56.7% (`T=2`) |

### 与 Mac M4 的客观对比结论

1. **Linux + `epoll` 下 Stage 4 多线程 I/O 收益显著兑现**：相比仅 4 个 P-core 的 Mac M4，在 6 P-core / 20 线程的 i7-13650HX 上，**`T=4` 在除单连接外的所有标准并发场景均大幅跑赢 `T=1`**（`+24.5%` 到 `+53.9%`），`GET Pipeline (c=16, P=64)` 冲至 **`12,807,736 QPS`**（相比 Linux Stage 0 基线 **+156.2%**），P99 从 `405μs` 降至 `127μs`。
2. **`taskset` 核隔离消除了争抢波动**：隔离后 `get_c64_p64_d128` 在 `T=4` 达 `12.56M`（比不绑核高 `+15.3%`）；`get_c32_p64_d1024` 甚至一路随线程数扩展到 **`T=6` 的 `5.68M`（+33.1%，P99 从 `930μs` 降至 `688μs`）**。
3. **诚实的边界发现（`4KB` 大包回落，已在下方 Stage 4.1 中定位为 `Buffer` 反复缩容引发的缺页风暴并修复）**：在 `d=4096`（单批 256KB）场景下，修复前即使绑核隔离，`T=2/4/6` 仍低于 `T=1`（`1.63M → 0.69M–0.81M`）。

### 根因修复（Stage 4.1）：Buffer 迟滞缩容消除 4KB 多线程缺页风暴

#### 根因与改动要点

使用 `perf 7.3.9-1`（`cpu_core/cycles/`，用户态 + 内核态，`kernel.perf_event_paranoid=1`）定位到 `d4096_T2` 暴跌的真正根因并非跨核搬运大块 `sk_buff`，而是**内存反复缩扩引发的缺页风暴**：
- 单批 `64 × 4KB` 回包约 `262 KB`，超过原 [`src/common/buffer.hpp`](file:///Users/crane/myredis/src/common/buffer.hpp) 的 `kShrinkThreshold = 128 KB`（同时踩在 `glibc` 默认 `mmap`/`munmap` 阈值线上）。
- 每次读空即刻 `malloc(16 KB) + free(buf_)`，导致 `d4096_T2` 疯狂触发 **`minor-faults`（312,973 次 / 500k 请求，即 `625,946 / 百万条`）**、`asm_exc_page_fault`（6.68%）、`clear_pages`（6.60%）与 `_raw_spin_lock`（3.01%）。
- **修复**：保留 `kShrinkThreshold = 128 KB` 与 `kShrinkTarget = 16 KB`，新增迟滞计数 `kShrinkIdleDrains = 64`——仅当缓冲区**连续 64 次**读空时的峰值 `peak_used <= cap_ / 4` 才缩回 `16 KB`；出现高水位读空或触发 `compact`/扩容时清零计数。偶发大包仍会自动回收，持续大包流水线不再抖动。
- **单测与构建**：更新 [`tests/unit/test_buffer.cpp`](file:///Users/crane/myredis/tests/unit/test_buffer.cpp) 覆盖持续大包不缩容、连续低水位后缩容、大包重置计数、`truncate(0)` 迟滞 4 类行为；Mac（Apple Clang Release/ASan）与 Linux（GCC 16 Release/ASan、Clang 23 Release）**全部 5 套 0 错误、0 警告**；双端 8/8 单测、`T=1`/`T=4` 的 `Ch.9/11/12/13/14` 及 Linux ASan 多线程冒烟全部通过（`errors=0`、`exit=0`）。

#### `perf` 修复前后对比（`get -c 32 -P 64 -d 4096`，`taskset` 固定 `0,2,4,6` / `8-19`）

| 指标 | `d4096_T1`（修前） | `d4096_T1`（修后） | `d4096_T2`（修前） | `d4096_T2`（修后） | `T=2` 变化 |
| :--- | ---: | ---: | ---: | ---: | :--- |
| 实测 QPS | 1,544,075 | 1,514,393 | 725,164 | **1,776,870** | **2.45x（+145.0%）**，反超 `T=1` +17.3% |
| P99 延迟 (μs) | 2,576 | 2,642 | 5,475 | **2,141** | **-60.9%** |
| `minor-faults` / 百万条 | 860 | 2,440 | **625,946** | **1,883** | **-99.7%（降 332.5 倍）** |
| `cache-misses/k` / 百万条 | 1.74M | 3.08M | **79.88M** | **8.50M** | **-89.4%** |
| `cycles/k` / 百万条 | 1,546.4M | 1,538.8M | **4,917.5M** | **1,839.7M** | **-62.6%** |
| 主/辅线程 `stime_ms` | 700 / — | 730 / — | 1,290 / 340 | **540 / 500** | 完美 50/50 并行分摊 |
| Top 内核热点 | `clear_pages` 11.54%、`_copy_from_iter` 8.53% | `clear_pages` 13.37%、`_copy_from_iter` 8.76%（`realloc` 消失） | `asm_exc_page_fault` 6.68%、`clear_pages` 6.60%、`_raw_spin_lock` 3.01% | `clear_pages` 10.88%、`_copy_from_iter` 10.02%（缺页与页表锁消失） | 彻底根治 |
| RSS (MB) | — | 209.7 | — | 213.4 | 仅多 3.7 MB |

#### 修复后线程扩展性（`T=1 / 2 / 4 / 6`）

| 模式与负载 | `T=1` QPS (P99) | `T=2` QPS (P99) | `T=4` QPS (P99) | `T=6` QPS (P99) | 峰值 vs `T=1` | `T=4` vs 修复前 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 绑核 `d4096 (c=32, P=64)` | 1,483,057 (2,665 μs) | 1,770,734 (2,144 μs) | 2,003,756 (1,672 μs) | **2,069,097 (1,505 μs)** | **+39.5%** (`T=6`) | **2.91x (+191.4%)** |
| 不绑核 `d4096 (c=32, P=64)` | 1,391,262 (2,872 μs) | 1,698,175 (2,276 μs) | 1,846,959 (2,209 μs) | **1,901,151 (2,087 μs)** | **+36.6%** (`T=6`) | **2.25x (+125.3%)** |
| 绑核 `d1024 (c=32, P=64)` | 4,315,937 (914 μs) | 5,130,852 (804 μs) | 5,749,483 (615 μs) | **5,751,889 (709 μs)** | **+33.3%** (`T=6`) | **+14.5%** |
| 绑核 `d128 (c=64, P=64)` | 9,233,361 (1,147 μs) | 12,543,024 (629 μs) | **13,373,268 (1,004 μs)** | 11,151,419 (1,227 μs) | **+44.8%** (`T=4`) | **+6.4%** |

> 绑核 `d4096` 各线程数 RSS：`T=1` `210.5 MB`、`T=2` `216.4 MB`、`T=4` `212.7 MB`、`T=6` `212.2 MB`（不绑核：`210.8` / `216.2` / `216.3` / `210.8 MB`），基本稳定无膨胀。

#### 标准 6 场景无回退回归（`Linux Stage 4.1`）

| 场景 | `T=1` 首轮 / 复测 QPS | `T=4` 首轮 / 复测 QPS | `T=4` 复测 P99 (μs) | RSS `T=1`/`T=4` (MB) | 错误数 |
| :--- | ---: | ---: | ---: | ---: | ---: |
| GET 单连接 (c=1, P=1) | 156,188 / 158,339 | 159,869 / 161,835 | 13.0 | 6.6 / 6.7 | 0 |
| SET 并发 (c=16, P=1) | 434,067 / 425,701 | 585,227 / 594,056 | 93.0 | 12.4 / 12.6 | 0 |
| GET 并发 (c=16, P=1) | 426,643 / 426,492 | 702,545 / 622,883 | 69.0 | 19.4 / 19.4 | 0 |
| GET Pipeline (c=16, P=64) | 8,044,915 / 8,447,234\* | 9,463,343 / **13,393,612** | **122.0** | 19.3 / 19.7 | 0 |
| GET 高空闲连接 (c=16, P=1, idle=500) | 426,488 / 423,177 | 540,829 / 517,069 | 101.0 | 6.8 / 6.9 | 0 |
| ZQUERY (c=16, P=16) | 2,493,972 / 2,194,704 | 3,032,795 / **3,068,179** | **126.0** | 5.5 / 5.5 | 0 |

> \* 注：`run_bench.py` 的 `GET Pipeline` 仅跑 500k 请求（约 0.04–0.06 秒），短时调度毛刺明显；补充 `2,000,000` 请求稳态复测（不绑核 `c=16, P=64, d=128`）结果为 `T=1` **`9,804,538 QPS`**（P99 `241.0 μs`）、`T=4` **`13,982,624 QPS`**（P99 `120.0 μs`），优于修复前（`13,604,834 QPS`）。

---

## 后续阶段记录（待执行）

- ~~**Stage 1**：游标 Buffer（`read_pos` / `write_pos` + 按需紧缩 + 空闲缩容）+ `std::string_view` 零拷贝解析（`parse_req`、`LookupKey`、`std::from_chars`）~~ ✅ 已完成
- ~~**Stage 2**：跨平台 `Poller` 抽象（macOS `kqueue` / Linux `epoll`），重点消灭 `poll` 热点并验证 `idle=500` 场景恢复~~ ✅ 已完成
- ~~**Stage 3**：`Entry` 内存瘦身（`tagged union` / `variant`）+ 哈希表空桶扫描上限与负载因子对照实验（`1/2/4/8`）+ 时钟缓存 + 顺手修复 `zset.cpp:165` Release 告警~~ ✅ 已完成
- ~~**Stage 4**（原第 5 步）：Redis 6.0 风格多线程 I/O 扩展（并行读写 + 单线程无锁执行）~~ ✅ 已完成
- ~~**Stage 5**（原第 4 步）：RESP2 协议适配与 `redis-cli` / `redis-benchmark` 对标~~ ✅ 协议适配已完成（待后续安装 `redis-cli` / `redis-benchmark` 后补做对标压测）
  - 通过 `RespProtocol`（[`src/protocol/resp_protocol.{hpp,cpp}`](file:///Users/crane/myredis/src/protocol/resp_protocol.hpp)）内部 TLV 线性转译接入 `--protocol resp`（默认仍为 `binary`），**未修改** `KVStore`、`EventLoop` 与 `BinaryProtocol`。
  - 支持 Multi-Bulk 与 Inline 行命令、命令名大小写不敏感、二进制安全、逐字节半包/Pipeline、常用握手命令（`PING`/`ECHO`/`COMMAND`/`HELLO`/`CLIENT`/`SELECT`/`QUIT`）、`KEYS *` 与 `-WRONGTYPE` 错误映射。
  - 验证：Mac（Apple Clang Release/ASan）与 Linux（GCC 16 Release/ASan、Clang 23 Release）**全部 5 套 0 错误、0 警告**；双端 `ctest` **9/9 通过**（新增 `test_resp`）；`tests/test_resp.py` 5/5 组在 Mac 及 Linux（`T=1`/`T=4`/ASan 多线程）全通过；默认 `binary` 协议 `Ch.9/11/12/13/14` 回归全通过。
  - 注：当前两台测试机均未安装 `redis-cli` / `redis-benchmark` / `redis-server`，暂未执行与真 Redis 的同口径对标压测。
