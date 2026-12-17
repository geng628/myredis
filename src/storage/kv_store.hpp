#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "common/buffer.hpp"
#include "ds/hashtable.hpp"
#include "ds/heap.hpp"
#include "ds/zset.hpp"
#include "protocol/binary_protocol.hpp"
#include "runtime/thread_pool.hpp"

// ============================================================================
// Ch.7 - Ch.14 键值存储引擎与命令路由器（KVStore）
//
// 演进路线：
//   - Ch.7 ：先用 legacy_map_（std::map）跑通 get/set/del（do_request_v1）
//   - Ch.8 ：替换为自研渐进式 rehash 哈希表 db_（HMap + 侵入式 Entry）
//   - Ch.9 ：切至 TLV 序列化协议（do_request），新增 keys 命令
//   - Ch.11：支持多数据类型（T_STR / T_ZSET），新增 zadd/zrem/zscore/zquery
//   - Ch.13：引入最小堆 heap_，新增 pexpire/pttl 及主动过期清理
//   - Ch.14：引入线程池 thread_pool_，对大型 ZSet 执行后台异步销毁
//
// 架构与面试要点：
//   - 所有读写命令均在单线程事件循环中顺序执行，因此 db_、heap_ 等数据结构天然无锁；
//   - 仅在 Ch.14 销毁大 Key 时，主线程先将 Entry 从 db_ 与 heap_ 彻底摘除，再把独占所有权
//     移交给后台线程池释放，兼顾了单线程简洁性与长尾延迟平滑。
// ============================================================================

// Entry 内部存储的值类型标识
enum EntryType : uint32_t {
    T_INIT = 0, // 刚分配尚未赋予具体类型的初始占位状态
    T_STR = 1,  // 字符串类型（std::string）
    T_ZSET = 2, // 有序集合类型（ZSet*）
};

// ZSet 自定义删除器：自动清空双索引并释放堆上的 ZSet
struct ZSetDeleter {
    void operator()(ZSet *z) const noexcept {
        if (z) {
            zset_clear(z);
            delete z;
        }
    }
};

// 标准布局标记联合体（Tagged Union）：
// 在 Linux Clang 23 + libstdc++ 下，std::unique_ptr（空删除器）与 std::variant 不满足
// std::is_standard_layout，会对 container_of(offsetof) 触发 -Winvalid-offsetof 告警；
// 手写轻量 RAII 标记联合体可在 Apple Clang / GCC / Linux Clang 三端同时保持标准布局与同等体积。
struct EntryValue {
    EntryType tag = T_INIT;
    union {
        std::string str;
        ZSet *zset;
    };

    EntryValue() noexcept : tag(T_INIT), zset(nullptr) {}
    ~EntryValue() noexcept {
        reset();
    }

    EntryValue(const EntryValue &) = delete;
    EntryValue &operator=(const EntryValue &) = delete;

    void reset() noexcept {
        if (tag == T_STR) {
            str.~basic_string();
        } else if (tag == T_ZSET) {
            ZSetDeleter{}(zset);
        }
        tag = T_INIT;
        zset = nullptr;
    }

    std::string &emplace_str() {
        reset();
        ::new (static_cast<void *>(&str)) std::string();
        tag = T_STR;
        return str;
    }

    ZSet *emplace_zset(ZSet *z) noexcept {
        reset();
        zset = z;
        tag = T_ZSET;
        return zset;
    }

    std::string *as_str() noexcept {
        return tag == T_STR ? &str : nullptr;
    }
    const std::string *as_str() const noexcept {
        return tag == T_STR ? &str : nullptr;
    }
    ZSet *as_zset() noexcept {
        return tag == T_ZSET ? zset : nullptr;
    }
    const ZSet *as_zset() const noexcept {
        return tag == T_ZSET ? zset : nullptr;
    }
};

// 主哈希表 db_ 中存放的单个键值宿主对象（macOS 80B / Linux 96B）
// 说明：
//   - HNode 置于首成员，且保持标准布局，满足侵入式 container_of 安全反推宿主指针；
//   - 使用标准布局标记联合体 EntryValue 按需存放 std::string 或 ZSet*，避免白占空 ZSet。
struct Entry {
    HNode node;                                // 16B：侵入式哈希表节点（Ch.8）
    std::string key;                           // 24B（libc++）/ 32B（libstdc++）：键名
    size_t heap_idx = static_cast<size_t>(-1); // 8B：在 TTL 最小堆中的下标；-1 表示永不过期（Ch.13）
    EntryValue val;                            // 32B（libc++）/ 40B（libstdc++）：按需存字符串或 ZSet 指针

    uint32_t type() const noexcept {
        return static_cast<uint32_t>(val.tag);
    }
};
static_assert(sizeof(Entry) <= 96, "Entry 体积应控制在 96 字节以内（单条 128B 缓存行）");
static_assert(std::is_standard_layout_v<Entry>, "Entry 必须满足标准布局以安全使用 container_of");

class KVStore {
public:
    // 构造存储引擎（Ch.14 起在此初始化后台异步销毁线程池）
    KVStore();

    // 析构存储引擎（Ch.8/13/14 起负责等待线程池退出并回收所有 Entry 与哈希表桶数组，保证 ASan 零泄漏）
    ~KVStore();

    // 禁止拷贝：底层持有侵入式指针、堆反向引用与线程池句柄
    KVStore(const KVStore &) = delete;
    KVStore &operator=(const KVStore &) = delete;

    // [Ch.7 - Ch.8 / Stage 1] 过渡版命令分发接口（零拷贝视图，输出固定 [status][data] 响应）
    void do_request_v1(const std::vector<std::string_view> &cmd, Response &out);

    // [Ch.9 - Ch.14 / Stage 1] 正式版命令分发接口（零拷贝视图，输出 TLV 编码响应到 out 缓冲区）
    void do_request(const std::vector<std::string_view> &cmd, Buffer &out);

    // [Ch.13] 计算距离最近一个待过期键到期的剩余毫秒数；无 TTL 键时返回 -1
    int32_t next_ttl_ms(uint64_t now_ms) const;

    // [Ch.13] 清理所有在 now_ms 之前（含）已过期的键
    void process_expired_keys(uint64_t now_ms);

private:
    // Ch.8 主键值索引（渐进式 rehash 哈希表）
    HMap db_;

    // Ch.13 键级 TTL 最小堆（堆顶为最早到期键）
    std::vector<HeapItem> heap_;

    // Ch.14 后台异步销毁线程池
    ThreadPool thread_pool_;
};
