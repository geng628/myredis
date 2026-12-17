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

## 后续阶段记录（待执行）

- **Stage 1**：游标 Buffer（`read_pos` / `write_pos` + 按需紧缩 + 空闲缩容）+ `std::string_view` 零拷贝解析（`parse_req`、`LookupKey`、`std::from_chars`）
- **Stage 2**：跨平台 `Poller` 抽象（macOS `kqueue` / Linux `epoll`），重点消灭 `poll` 热点并验证 `idle=500` 场景恢复
- **Stage 3**：`Entry` 内存瘦身（`tagged union` / `variant`）+ 哈希表空桶扫描上限与负载因子对照实验（`1/2/4/8`）+ 时钟缓存 + 顺手修复 `zset.cpp:165` Release 告警
- **Stage 4**：RESP2 协议适配与 `redis-benchmark` 对标
- **Stage 5**：Redis 6.0 风格多线程 I/O 扩展
