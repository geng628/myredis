#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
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

// Entry 内部存储的值类型标识（Ch.11 引入多数据类型后用于防止对字符串执行 ZSet 命令等类型误用）
enum EntryType : uint32_t {
    T_INIT = 0, // 刚分配尚未赋予具体类型的初始占位状态
    T_STR = 1,  // 字符串类型（使用 Entry::str 字段）
    T_ZSET = 2, // 有序集合类型（使用 Entry::zset 字段）
};

// 主哈希表 db_ 中存放的单个键值宿主对象
// 说明：嵌入侵入式 HNode，同时自带 heap_idx 供 TTL 最小堆通过 HeapItem::ref 反向回写与 container_of 定位
struct Entry {
    HNode node;                                // 侵入式哈希表节点（Ch.8）
    std::string key;                           // 键名
    uint32_t type = T_INIT;                    // 值类型：T_STR 或 T_ZSET（Ch.11）
    std::string str;                           // 字符串值（Ch.8）
    ZSet zset;                                 // 有序集合值（Ch.11）
    size_t heap_idx = static_cast<size_t>(-1); // 在 TTL 最小堆中的下标；-1 表示永不过期（Ch.13）
};

class KVStore {
public:
    // 构造存储引擎（Ch.14 起在此初始化后台异步销毁线程池）
    KVStore();

    // 析构存储引擎（Ch.8/13/14 起负责等待线程池退出并回收所有 Entry 与哈希表桶数组，保证 ASan 零泄漏）
    ~KVStore();

    // 禁止拷贝：底层持有侵入式指针、堆反向引用与线程池句柄
    KVStore(const KVStore &) = delete;
    KVStore &operator=(const KVStore &) = delete;

    // [Ch.7 - Ch.8] 过渡版命令分发接口（输出固定 [status][data] 响应）
    void do_request_v1(std::vector<std::string> &cmd, Response &out);

    // [Ch.9 - Ch.14] 正式版命令分发接口（输出 TLV 编码响应到 out 缓冲区）
    void do_request(std::vector<std::string> &cmd, Buffer &out);

    // [Ch.13] 计算距离最近一个待过期键到期的剩余毫秒数；无 TTL 键时返回 -1
    int32_t next_ttl_ms(uint64_t now_ms) const;

    // [Ch.13] 清理所有在 now_ms 之前（含）已过期的键
    void process_expired_keys(uint64_t now_ms);

private:
    // Ch.7 临时过渡占位容器（完成 Ch.8 哈希表后可完全迁移至 db_）
    std::map<std::string, std::string> legacy_map_;

    // Ch.8 主键值索引（渐进式 rehash 哈希表）
    HMap db_;

    // Ch.13 键级 TTL 最小堆（堆顶为最早到期键）
    std::vector<HeapItem> heap_;

    // Ch.14 后台异步销毁线程池
    ThreadPool thread_pool_;
};
