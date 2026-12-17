#include "storage/kv_store.hpp"

#include <cassert>  // assert
#include <cctype>   // std::isdigit
#include <charconv> // std::from_chars
#include <climits>  // INT32_MAX
#include <cmath>    // std::isnan

#include "common/common.hpp"

// ============================================================================
// Ch.7 - Ch.14 键值存储引擎与命令处理实现区（手写 TODO 骨架）
//
// 全书主线演进地图（建议严格按章节顺序迭代，每写完一章即运行对应测试验收）：
//
//   [阶段 1 - Ch.7] 基础 KV 服务（do_request_v1）
//     - 先用 legacy_map_ 实现 get / set / del 三个命令，配合 BinaryProtocol 的 V1 路径跑通端到端。
//     - 验收：python3 tests/test_redis.py --chapter 7
//
//   [阶段 2 - Ch.8] 切换到自研哈希表（HMap db_）
//     - 废弃 legacy_map_，引入 Entry 节点、LookupKey 临时查找结构与 entry_eq 回调；
//     - 使用 str_hash + hm_lookup / hm_insert / hm_delete 重写 get / set / del。
//     - 验收：./build/test_hashtable && python3 tests/test_redis.py --chapter 8
//
//   [阶段 3 - Ch.9] TLV 序列化协议与 keys 命令（do_request）
//     - 切换 BinaryProtocol 到 Ch.9–14 TLV 路径，在 do_request 中使用 out_nil / out_str /
//       out_int / out_err / out_arr 实现 get / set / del / keys。
//     - 验收：python3 tests/test_redis.py --chapter 9
//
//   [阶段 4 - Ch.11] 有序集合命令（zadd / zrem / zscore / zquery）
//     - 区分 Entry::type（T_STR vs T_ZSET），类型不匹配时返回 ERR_BAD_TYP；
//     - 编写严格的字符串转 double（str2dbl，拒绝 NaN/尾部垃圾字符）和转 int64（str2int）；
//     - 使用 out_begin_arr / out_end_arr 实现 zquery 的动态长度数组输出。
//     - 验收：./build/test_avl && ./build/test_zset && python3 tests/test_redis.py --chapter 11
//
//   [阶段 5 - Ch.13] 键级 TTL 与最小堆过期清理（pexpire / pttl / next_ttl_ms / process_expired_keys）
//     - 实现 entry_set_ttl(Entry *ent, int64_t ttl_ms)：
//       * ttl_ms < 0 表示取消 TTL（若 ent->heap_idx != -1 则从 heap_ 中 heap_delete 并重置为 -1）；
//       * ttl_ms >= 0 表示设置/更新到期时间 now_ms + ttl_ms（调用 heap_upsert 传入 &ent->heap_idx）；
//     - 关键不变式：销毁任何 Entry 前必须先摘除其 TTL，防止堆内留下悬空 ref 指针导致 UAF！
//     - 验收：./build/test_heap && python3 tests/test_redis.py --chapter 13
//
//   [阶段 6 - Ch.14] 大容器后台异步销毁（entry_del + thread_pool_）
//     - 构造函数启动线程池（如 4 线程），析构函数优雅停止线程池并释放全部 Entry；
//     - 封装统一销毁入口 entry_del(Entry *ent)：
//       1. 同步摘除 TTL：entry_set_ttl(ent, -1)；
//       2. 判断是否为大容器：ent->type == T_ZSET && hm_size(&ent->zset.hmap) > k_large_container_size；
//       3. 大容器投递 thread_pool_queue(&thread_pool_, &entry_del_func, ent) 后台释放，
//          小对象直接在主线程同步销毁（entry_del_sync）。
//     - 并发安全要点：在投递给线程池之前，Entry 必须已经从 db_ 和 heap_ 彻底摘除，
//       确保工作线程独占该对象，与主线程完全无数据竞争！
//     - 验收：./build/test_thread_pool && python3 tests/test_redis.py --chapter 14
// ============================================================================

namespace {

// 查找用的临时键（Stage 1 零拷贝视图）：只带 HNode 与 string_view，查表不再堆分配或拷贝 key
struct LookupKey {
    HNode node;
    std::string_view key;
};

uint64_t key_hash(std::string_view s) {
    return str_hash(reinterpret_cast<const uint8_t *>(s.data()), s.size());
}

LookupKey make_lookup_key(std::string_view key) {
    LookupKey lk;
    lk.key = key;
    lk.node.hcode = key_hash(key);
    return lk;
}

// 安全将 string_view 写入 std::string（复用 dst 已有 capacity，且避开空指针传给 assign）
void assign_sv(std::string &dst, std::string_view src) {
    if (src.empty()) {
        dst.clear();
    } else {
        dst.assign(src.data(), src.size());
    }
}

// 哈希表比较回调：node 是表中的 Entry，key 是调用方传入的 LookupKey
bool entry_eq(HNode *node, HNode *key) {
    const Entry *ent = container_of(node, Entry, node);
    const LookupKey *lk = container_of(key, LookupKey, node);
    return ent->key == lk->key;
}

// hm_foreach 回调：把所有 Entry* 收集到 vector 中
bool collect_entry(HNode *node, void *arg) {
    auto *entries = static_cast<std::vector<Entry *> *>(arg);
    entries->push_back(container_of(node, Entry, node));
    return true;
}

// hm_foreach 回调上下文：用于 keys 命令在载荷超过 k_max_msg 时提前止损，避免内存飙峰
struct KeysCtx {
    Buffer &out;
    size_t start_size = 0;
};

bool cb_keys(HNode *node, void *arg) {
    auto *ctx = static_cast<KeysCtx *>(arg);
    const std::string &key = container_of(node, Entry, node)->key;
    out_str(ctx->out, key);
    return (ctx->out.size() - ctx->start_size) <= k_max_msg;
}

// 按节点指针自身判等（供 TTL 过期清理直接按已知 Entry::node 摘除，免去重新比较字符串）
bool hnode_same(HNode *lhs, HNode *rhs) {
    return lhs == rhs;
}

// 同步释放单个 Entry（若持有 ZSetPtr，自定义删除器会自动清空双索引并释放内存）
void entry_del_sync(Entry *ent) {
    delete ent;
}

// 设置或取消单个键的 TTL（ttl_ms < 0 表示取消；>= 0 表示更新为 now_ms + ttl_ms）
void entry_set_ttl(std::vector<HeapItem> &heap, Entry *ent, int64_t ttl_ms) {
    if (ttl_ms < 0 && ent->heap_idx != static_cast<size_t>(-1)) {
        heap_delete(heap, ent->heap_idx);
        ent->heap_idx = static_cast<size_t>(-1);
    } else if (ttl_ms >= 0) {
        const uint64_t expire_at = get_monotonic_msec() + static_cast<uint64_t>(ttl_ms);
        const HeapItem item{expire_at, &ent->heap_idx};
        heap_upsert(heap, ent->heap_idx, item);
    }
}

// 后台工作线程回调：在锁外同步释放独占所有权的大容器 Entry
void entry_del_func(void *arg) {
    entry_del_sync(static_cast<Entry *>(arg));
}

// 统一销毁入口（Ch.13 + Ch.14）：
//   1. 先同步摘除 TTL 最小堆节点（配合调用方先从 db_ 摘除，彻底切断主线程共享引用）；
//   2. 超过 k_large_container_size 的大 ZSet 投递给后台线程池异步释放，避免阻塞事件循环；
//   3. 其余小对象直接在主线程同步销毁。
void entry_del(std::vector<HeapItem> &heap, ThreadPool &tp, Entry *ent) {
    entry_set_ttl(heap, ent, -1);
    const auto *zp = std::get_if<ZSetPtr>(&ent->val);
    const bool is_large = zp && *zp && hm_size(&(*zp)->hmap) > k_large_container_size;
    if (is_large) {
        thread_pool_queue(&tp, &entry_del_func, ent);
    } else {
        entry_del_sync(ent);
    }
}

// 严格解析浮点数（Stage 1：使用 C++17 std::from_chars，零 locale 开销、无需 '\0' 结尾）
bool str2dbl(std::string_view s, double &out) {
    if (s.empty()) {
        return false;
    }
    // std::from_chars 不接受前导 '+'，按原 strtod 语义仅放行单个 '+' 后接数字或小数点
    if (s.size() >= 2 && s[0] == '+' &&
        (std::isdigit(static_cast<unsigned char>(s[1])) || s[1] == '.')) {
        s.remove_prefix(1);
    }
    const char *begin = s.data();
    const char *end = begin + s.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end && !std::isnan(out);
}

// 严格解析十进制 int64（Stage 1：使用 C++17 std::from_chars，拒绝空串、尾部垃圾与溢出）
bool str2int(std::string_view s, int64_t &out) {
    if (s.empty()) {
        return false;
    }
    if (s.size() >= 2 && s[0] == '+' && std::isdigit(static_cast<unsigned char>(s[1]))) {
        s.remove_prefix(1);
    }
    const char *begin = s.data();
    const char *end = begin + s.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out, 10);
    return ec == std::errc{} && ptr == end;
}

// 查找已有 ZSet：不存在时将 out_zset 置为 nullptr 并返回 true；类型冲突写入 ERR_BAD_TYP 返回 false
bool expect_zset(HMap &db, std::string_view key, Buffer &out, ZSet *&out_zset) {
    LookupKey lk = make_lookup_key(key);
    HNode *node = hm_lookup(&db, &lk.node, &entry_eq);
    if (!node) {
        out_zset = nullptr;
        return true;
    }
    Entry *ent = container_of(node, Entry, node);
    auto *zp = std::get_if<ZSetPtr>(&ent->val);
    if (!zp || !*zp) {
        out_err(out, ERR_BAD_TYP, "expect zset.");
        return false;
    }
    out_zset = zp->get();
    return true;
}

// ---- TLV 命令处理函数（按命令拆分，保持 KVStore::do_request 路由简洁） ----

void do_get(HMap &db, const std::vector<std::string_view> &cmd, Buffer &out) {
    LookupKey lk = make_lookup_key(cmd[1]);
    HNode *node = hm_lookup(&db, &lk.node, &entry_eq);
    if (!node) {
        out_nil(out);
        return;
    }
    const Entry *ent = container_of(node, Entry, node);
    const auto *sp = std::get_if<std::string>(&ent->val);
    if (!sp) {
        out_err(out, ERR_BAD_TYP, "not a string value.");
        return;
    }
    out_str(out, *sp);
}

void do_set(HMap &db, const std::vector<std::string_view> &cmd, Buffer &out) {
    LookupKey lk = make_lookup_key(cmd[1]);
    if (HNode *node = hm_lookup(&db, &lk.node, &entry_eq)) {
        Entry *ent = container_of(node, Entry, node);
        auto *sp = std::get_if<std::string>(&ent->val);
        if (!sp) {
            out_err(out, ERR_BAD_TYP, "a non-string value exists.");
            return;
        }
        assign_sv(*sp, cmd[2]);
    } else {
        Entry *ent = new Entry();
        assign_sv(ent->key, cmd[1]);
        ent->node.hcode = lk.node.hcode;
        auto &s = ent->val.emplace<std::string>();
        assign_sv(s, cmd[2]);
        hm_insert(&db, &ent->node);
    }
    out_nil(out);
}

void do_del(HMap &db,
            std::vector<HeapItem> &heap,
            ThreadPool &tp,
            const std::vector<std::string_view> &cmd,
            Buffer &out) {
    LookupKey lk = make_lookup_key(cmd[1]);
    if (HNode *node = hm_delete(&db, &lk.node, &entry_eq)) {
        entry_del(heap, tp, container_of(node, Entry, node));
        out_int(out, 1);
    } else {
        out_int(out, 0);
    }
}

void do_keys(HMap &db, Buffer &out) {
    KeysCtx ctx{out, out.size()};
    out_arr(out, static_cast<uint32_t>(hm_size(&db)));
    hm_foreach(&db, &cb_keys, &ctx);
}

// zadd <key> <score> <name>
void do_zadd(HMap &db, const std::vector<std::string_view> &cmd, Buffer &out) {
    double score = 0.0;
    if (!str2dbl(cmd[2], score)) {
        out_err(out, ERR_BAD_ARG, "expect float.");
        return;
    }
    LookupKey lk = make_lookup_key(cmd[1]);
    HNode *node = hm_lookup(&db, &lk.node, &entry_eq);
    ZSet *zset = nullptr;
    if (!node) {
        Entry *ent = new Entry();
        assign_sv(ent->key, cmd[1]);
        ent->node.hcode = lk.node.hcode;
        auto &zp = ent->val.emplace<ZSetPtr>(new ZSet());
        hm_insert(&db, &ent->node);
        zset = zp.get();
    } else {
        Entry *ent = container_of(node, Entry, node);
        auto *zp = std::get_if<ZSetPtr>(&ent->val);
        if (!zp || !*zp) {
            out_err(out, ERR_BAD_TYP, "expect zset.");
            return;
        }
        zset = zp->get();
    }
    const std::string_view name = cmd[3];
    const bool added = zset_insert(zset, name.data(), name.size(), score);
    out_int(out, added ? 1 : 0);
}

// zrem <key> <name>
void do_zrem(HMap &db, const std::vector<std::string_view> &cmd, Buffer &out) {
    ZSet *zset = nullptr;
    if (!expect_zset(db, cmd[1], out, zset)) {
        return;
    }
    if (!zset) {
        out_int(out, 0);
        return;
    }
    const std::string_view name = cmd[2];
    ZNode *znode = zset_lookup(zset, name.data(), name.size());
    if (znode) {
        zset_delete(zset, znode);
    }
    out_int(out, znode ? 1 : 0);
}

// zscore <key> <name>
void do_zscore(HMap &db, const std::vector<std::string_view> &cmd, Buffer &out) {
    ZSet *zset = nullptr;
    if (!expect_zset(db, cmd[1], out, zset)) {
        return;
    }
    if (!zset) {
        out_nil(out);
        return;
    }
    const std::string_view name = cmd[2];
    ZNode *znode = zset_lookup(zset, name.data(), name.size());
    if (!znode) {
        out_nil(out);
        return;
    }
    out_dbl(out, znode->score);
}

// zquery <key> <score> <name> <offset> <limit>
void do_zquery(HMap &db, const std::vector<std::string_view> &cmd, Buffer &out) {
    double score = 0.0;
    if (!str2dbl(cmd[2], score)) {
        out_err(out, ERR_BAD_ARG, "expect fp number.");
        return;
    }
    const std::string_view name = cmd[3];
    int64_t offset = 0;
    int64_t limit = 0;
    if (!str2int(cmd[4], offset) || !str2int(cmd[5], limit)) {
        out_err(out, ERR_BAD_ARG, "expect int.");
        return;
    }
    ZSet *zset = nullptr;
    if (!expect_zset(db, cmd[1], out, zset)) {
        return;
    }
    if (!zset || limit <= 0) {
        out_arr(out, 0);
        return;
    }
    ZNode *znode = zset_seekge(zset, score, name.data(), name.size());
    znode = znode_offset(znode, offset);

    const size_t ctx = out_begin_arr(out);
    uint32_t n = 0;
    for (int64_t count = 0; znode && count < limit; ++count) {
        out_str(out, znode->name, znode->len);
        out_dbl(out, znode->score);
        znode = znode_offset(znode, +1);
        n += 2;
    }
    out_end_arr(out, ctx, n);
}

// pexpire <key> <ttl_ms>
void do_expire(HMap &db,
               std::vector<HeapItem> &heap,
               const std::vector<std::string_view> &cmd,
               Buffer &out) {
    int64_t ttl_ms = 0;
    if (!str2int(cmd[2], ttl_ms)) {
        out_err(out, ERR_BAD_ARG, "expect int64.");
        return;
    }
    LookupKey lk = make_lookup_key(cmd[1]);
    HNode *node = hm_lookup(&db, &lk.node, &entry_eq);
    if (node) {
        Entry *ent = container_of(node, Entry, node);
        entry_set_ttl(heap, ent, ttl_ms);
    }
    out_int(out, node ? 1 : 0);
}

// pttl <key>
void do_ttl(HMap &db,
            const std::vector<HeapItem> &heap,
            const std::vector<std::string_view> &cmd,
            Buffer &out) {
    LookupKey lk = make_lookup_key(cmd[1]);
    HNode *node = hm_lookup(&db, &lk.node, &entry_eq);
    if (!node) {
        out_int(out, -2); // 键不存在
        return;
    }
    const Entry *ent = container_of(node, Entry, node);
    if (ent->heap_idx == static_cast<size_t>(-1)) {
        out_int(out, -1); // 存在但未设置过期时间
        return;
    }
    const uint64_t expire_at = heap[ent->heap_idx].val;
    const uint64_t now_ms = get_monotonic_msec();
    out_int(out, expire_at > now_ms ? static_cast<int64_t>(expire_at - now_ms) : 0);
}

} // namespace

KVStore::KVStore() {
    thread_pool_init(&thread_pool_, 4);
}

KVStore::~KVStore() {
    // 1. [Ch.14] 先优雅停止线程池，等待所有在途的大容器异步释放任务执行完毕
    thread_pool_destroy(&thread_pool_);

    // 2. [Ch.13] 清空最小堆，确保释放剩余 Entry 期间不会残留悬空 ref
    heap_.clear();

    // 3. [Ch.8] 先收集再统一释放，避免边遍历边 delete 导致 UAF
    std::vector<Entry *> entries;
    entries.reserve(hm_size(&db_));
    hm_foreach(&db_, &collect_entry, &entries);
    for (Entry *ent : entries) {
        entry_del_sync(ent);
    }
    hm_clear(&db_);
}

void KVStore::do_request_v1(const std::vector<std::string_view> &cmd, Response &out) {
    // [Ch.7 TODO] 使用 legacy_map_ 实现 V1 协议命令：
    //   - cmd.size() == 2 && cmd[0] == "get"：
    //     查找 legacy_map_，不存在置 out.status = RES_NX；存在则写入 out.data 并置 RES_OK。
    //   - cmd.size() == 3 && cmd[0] == "set"：
    //     写入/覆盖 legacy_map_[cmd[1]] = cmd[2]，置 out.status = RES_OK。
    //   - cmd.size() == 2 && cmd[0] == "del"：
    //     从 legacy_map_ 删除 cmd[1]，置 out.status = RES_OK。
    //   - 其他命令：置 out.status = RES_ERR（未知命令或参数错误）。
    //
    // [Ch.8 TODO] 替换为自研渐进式 rehash 哈希表 db_：
    //   - 定义临时查找键 struct LookupKey { HNode node; std::string key; }; 与回调 entry_eq；
    //   - 使用 str_hash 计算 hcode，调用 hm_lookup / hm_insert / hm_delete 替代 legacy_map_；
    //   - 注意：hm_delete 仅将节点从哈希表摘除，摘除后别忘了用 container_of 还原 Entry* 并 delete！
    if (cmd.size() == 2 && cmd[0] == "get") {
        LookupKey lk = make_lookup_key(cmd[1]);
        HNode *node = hm_lookup(&db_, &lk.node, &entry_eq);
        if (!node) {
            out.status = RES_NX;
            return;
        }
        const auto *sp = std::get_if<std::string>(&container_of(node, Entry, node)->val);
        if (!sp) {
            out.status = RES_ERR;
            return;
        }
        out.data.assign(sp->begin(), sp->end());
        out.status = RES_OK;
    } else if (cmd.size() == 3 && cmd[0] == "set") {
        LookupKey lk = make_lookup_key(cmd[1]);
        if (HNode *node = hm_lookup(&db_, &lk.node, &entry_eq)) {
            Entry *ent = container_of(node, Entry, node);
            auto *sp = std::get_if<std::string>(&ent->val);
            if (!sp) {
                out.status = RES_ERR;
                return;
            }
            assign_sv(*sp, cmd[2]); // 已存在：复用容量覆盖 value
        } else {
            Entry *ent = new Entry(); // 不存在：新建 Entry 并插入
            assign_sv(ent->key, cmd[1]);
            ent->node.hcode = lk.node.hcode;
            auto &s = ent->val.emplace<std::string>();
            assign_sv(s, cmd[2]);
            hm_insert(&db_, &ent->node);
        }
        out.status = RES_OK;
    } else if (cmd.size() == 2 && cmd[0] == "del") {
        LookupKey lk = make_lookup_key(cmd[1]);
        if (HNode *node = hm_delete(&db_, &lk.node, &entry_eq)) {
            entry_del(heap_, thread_pool_, container_of(node, Entry, node));
        }
        out.status = RES_OK;
    } else {
        out.status = RES_ERR;
    }
}

void KVStore::do_request(const std::vector<std::string_view> &cmd, Buffer &out) {
    // [Ch.9 TODO] TLV 协议基础命令路由（输出通过 protocol/binary_protocol.hpp 的 out_* 系列函数完成）：
    //   - get <key>     -> 存在返回 out_str；不存在返回 out_nil；（Ch.11 起非 T_STR 返回 ERR_BAD_TYP）
    //   - set <key> <v> -> 新增或覆盖字符串值，返回 out_nil；（Ch.11 起若原为非 T_STR 返回 ERR_BAD_TYP）
    //   - del <key>     -> 删除成功返回 out_int(1)，键不存在返回 out_int(0)
    //   - keys          -> 先 out_arr(out, hm_size(&db_))，再通过 hm_foreach 遍历输出所有 key（out_str）
    //   - 其他未知命令   -> out_err(out, ERR_UNKNOWN, "unknown command.")
    //
    // [Ch.11 TODO] 有序集合（ZSet）命令路由：
    //   - zadd <key> <score> <name>
    //     校验浮点 score 合法性（非法返回 ERR_BAD_ARG）；键不存在时自动创建 T_ZSET；
    //     若键存在但类型不是 T_ZSET 返回 ERR_BAD_TYP；返回 out_int(added ? 1 : 0)。
    //   - zrem <key> <name>
    //     键不存在返回 out_int(0)；类型冲突返回 ERR_BAD_TYP；查到成员则 zset_delete 并返回 out_int(1)。
    //   - zscore <key> <name>
    //     键或成员不存在返回 out_nil；类型冲突返回 ERR_BAD_TYP；命中返回 out_dbl(out, znode->score)。
    //   - zquery <key> <score> <name> <offset> <limit>
    //     解析 score(double)、offset(int64)、limit(int64)；键不存在返回空数组 out_arr(out, 0)；
    //     类型冲突返回 ERR_BAD_TYP；先 zset_seekge 再 znode_offset 定位起点，
    //     使用 out_begin_arr / out_end_arr 循环输出至多 limit 对 [STR(name), DBL(score)]
    //     （注意：out_end_arr 传入的 n 是数组中 TLV 元素总数，即成员数的 2 倍！）。
    //
    // [Ch.13 TODO] 键级 TTL 命令路由：
    //   - pexpire <key> <ttl_ms>
    //     校验 int64 ttl_ms；键不存在返回 out_int(0)；存在则更新 TTL（entry_set_ttl）并返回 out_int(1)。
    //   - pttl <key>
    //     键不存在返回 out_int(-2)；存在但无 TTL（heap_idx == -1）返回 out_int(-1)；
    //     有 TTL 则计算剩余毫秒数（若已到期返回 0，不要返回负数）并 out_int 输出。
    //
    // [Ch.14 TODO] 大容器异步销毁联动：
    //   - 将 del 与 TTL 过期删除统一收敛到 entry_del(Entry *ent)，超过 k_large_container_size 的
    //     ZSet 自动投递给 thread_pool_ 后台释放。
    // Stage 3：按命令长度与首字符快速分流，避免逐条线性字符串比较
    if (cmd.empty()) {
        out_err(out, ERR_UNKNOWN, "unknown command.");
        return;
    }
    const std::string_view op = cmd[0];
    const size_t argc = cmd.size();
    switch (op.size()) {
    case 3:
        if (argc == 2 && op == "get") {
            do_get(db_, cmd, out);
            return;
        }
        if (argc == 3 && op == "set") {
            do_set(db_, cmd, out);
            return;
        }
        if (argc == 2 && op == "del") {
            do_del(db_, heap_, thread_pool_, cmd, out);
            return;
        }
        break;
    case 4:
        if (argc == 1 && op == "keys") {
            do_keys(db_, out);
            return;
        }
        if (argc == 4 && op == "zadd") {
            do_zadd(db_, cmd, out);
            return;
        }
        if (argc == 3 && op == "zrem") {
            do_zrem(db_, cmd, out);
            return;
        }
        if (argc == 2 && op == "pttl") {
            do_ttl(db_, heap_, cmd, out);
            return;
        }
        break;
    case 6:
        if (argc == 3 && op == "zscore") {
            do_zscore(db_, cmd, out);
            return;
        }
        if (argc == 6 && op == "zquery") {
            do_zquery(db_, cmd, out);
            return;
        }
        break;
    case 7:
        if (argc == 3 && op == "pexpire") {
            do_expire(db_, heap_, cmd, out);
            return;
        }
        break;
    default:
        break;
    }
    out_err(out, ERR_UNKNOWN, "unknown command.");
}

int32_t KVStore::next_ttl_ms(uint64_t now_ms) const {
    if (heap_.empty()) {
        return -1;
    }
    const uint64_t next_ms = heap_[0].val;
    if (next_ms <= now_ms) {
        return 0;
    }
    const uint64_t diff = next_ms - now_ms;
    return diff > static_cast<uint64_t>(INT32_MAX)
               ? INT32_MAX
               : static_cast<int32_t>(diff);
}

void KVStore::process_expired_keys(uint64_t now_ms) {
    // 单轮工作量上限：防止海量键同时到期时长时间阻塞单线程事件循环
    constexpr size_t k_max_works = 2000;
    size_t nworks = 0;
    while (!heap_.empty() && heap_[0].val <= now_ms && nworks < k_max_works) {
        Entry *ent = container_of(heap_[0].ref, Entry, heap_idx);
        HNode *node = hm_delete(&db_, &ent->node, &hnode_same);
        assert(node == &ent->node);
        (void)node;
        entry_del(heap_, thread_pool_, ent);
        ++nworks;
    }
}
