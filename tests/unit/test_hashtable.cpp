// ============================================================================
// Ch.8 单元测试：渐进式 Rehash 侵入式哈希表（src/ds/hashtable.cpp）
//
// 本测试仅通过公开 API 校验黑盒行为与数据结构不变式：
//   1. 空表边界行为
//   2. 插入 / 查找 / 同哈希值冲突链 / 删除（头、中、尾节点）
//   3. 2000 键规模触发多轮扩容与渐进式 rehash，交错增删查零丢失
//   4. hm_foreach 全量遍历一致性与提前中止语义
//   5. hm_clear 清空复用与内存安全（配合 ASan 验证零泄漏）
// ============================================================================

#include "common/common.hpp"
#include "ds/hashtable.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr const char *kHint =
    "提示：请先完成 src/ds/hashtable.cpp [Ch.8] 的手写实现，或检查扩容迁移/二级指针删除逻辑。";

struct TestFailure {
    std::string message;
};

void fail_test(const char *case_name, int line, const std::string &detail) {
    std::ostringstream oss;
    oss << "[FAIL] test_hashtable :: " << case_name << " (line " << line << ")\n"
        << "  原因: " << detail << "\n"
        << "  " << kHint;
    throw TestFailure{oss.str()};
}

#define CHECK_TRUE(case_name, cond, detail_expr)        \
    do {                                                \
        if (!(cond)) {                                  \
            std::ostringstream _oss;                    \
            _oss << detail_expr;                        \
            fail_test((case_name), __LINE__, _oss.str()); \
        }                                               \
    } while (0)

// 测试专用侵入式宿主节点：将 HNode 嵌入结构体头部，通过 container_of 反推宿主地址
struct KVNode {
    HNode node;       // 侵入式哈希表链节点（保存 next 指针与预计算哈希值 hcode）
    uint64_t key = 0; // 业务键
    uint64_t val = 0; // 业务值
};

// 编译期保证 KVNode 满足标准布局，防止 offsetof/container_of 触发未定义行为或编译警告
static_assert(std::is_standard_layout<KVNode>::value,
              "KVNode 必须满足标准布局以安全使用 container_of");

// 复用全局 FNV-1a 哈希函数计算 64 位整数键的哈希码
uint64_t hash_u64(uint64_t k) {
    return str_hash(reinterpret_cast<const uint8_t *>(&k), sizeof(k));
}

// 传给 hm_lookup / hm_delete 的键等值比较回调：
// 哈希表本身不感知业务键类型，通过 container_of 把 HNode* 还原为 KVNode* 后再比较 key
bool kv_eq(HNode *lhs, HNode *rhs) {
    KVNode *a = container_of(lhs, KVNode, node);
    KVNode *b = container_of(rhs, KVNode, node);
    return a->key == b->key;
}

// RAII 守护：无论测试通过还是异常提前退出，析构时自动调用 hm_clear 释放内部桶数组。
// 注意：在测试函数中必须先声明节点池 pool、再声明 HMapGuard，利用 C++ 逆序析构保证
// 先清理哈希表桶数组再释放节点内存，避免任何悬空指针风险。
struct HMapGuard {
    HMap map;
    ~HMapGuard() { hm_clear(&map); }
};

// 在节点池中分配一个 KVNode 并初始化其侵入式节点字段（支持自定义 hcode 构造哈希冲突）
KVNode *make_node(std::vector<std::unique_ptr<KVNode>> &pool,
                  uint64_t key,
                  uint64_t val,
                  uint64_t hcode) {
    auto ptr = std::make_unique<KVNode>();
    ptr->key = key;
    ptr->val = val;
    ptr->node.next = nullptr;
    ptr->node.hcode = hcode;
    KVNode *raw = ptr.get();
    pool.push_back(std::move(ptr));
    return raw;
}

// 构造临时栈上探测节点 probe，按指定 key 与 hcode 在 HMap 中查找匹配节点
HNode *lookup_key(HMap &hmap, uint64_t key, uint64_t hcode) {
    KVNode probe;
    probe.key = key;
    probe.node.hcode = hcode;
    return hm_lookup(&hmap, &probe.node, &kv_eq);
}

// 构造临时栈上探测节点 probe，按指定 key 与 hcode 从 HMap 摘除并返回原节点指针
HNode *delete_key(HMap &hmap, uint64_t key, uint64_t hcode) {
    KVNode probe;
    probe.key = key;
    probe.node.hcode = hcode;
    return hm_delete(&hmap, &probe.node, &kv_eq);
}

// hm_foreach 遍历上下文：收集访问到的所有 key，并支持通过 limit 验证提前中止语义
struct ForeachCollector {
    std::vector<uint64_t> keys; // 已遍历收集到的 key 列表
    size_t limit = 0;           // 非 0 表示达到该数量后返回 false 提前终止遍历
    bool saw_null = false;      // 防御标记：若回调意外收到 nullptr 则置 true
};

// hm_foreach 回调函数：返回 true 表示继续遍历，返回 false 表示立即停止
bool collect_cb(HNode *node, void *arg) {
    auto *ctx = static_cast<ForeachCollector *>(arg);
    if (node == nullptr) {
        ctx->saw_null = true;
        return false;
    }
    KVNode *kv = container_of(node, KVNode, node);
    ctx->keys.push_back(kv->key);
    if (ctx->limit > 0 && ctx->keys.size() >= ctx->limit) {
        return false;
    }
    return true;
}

// 用例 1：验证未插入任何元素的新 HMap 上大小、查找、删除、遍历与清空均安全且符合预期
void test_empty_map() {
    const char *kCase = "空表边界行为";
    HMapGuard guard;

    CHECK_TRUE(kCase, hm_size(&guard.map) == 0,
               "空表 hm_size 预期为 0，实际为 " << hm_size(&guard.map));
    CHECK_TRUE(kCase, lookup_key(guard.map, 42, hash_u64(42)) == nullptr,
               "空表 hm_lookup 预期返回 nullptr");
    CHECK_TRUE(kCase, delete_key(guard.map, 42, hash_u64(42)) == nullptr,
               "空表 hm_delete 预期返回 nullptr");

    ForeachCollector ctx;
    hm_foreach(&guard.map, &collect_cb, &ctx);
    CHECK_TRUE(kCase, !ctx.saw_null && ctx.keys.empty(),
               "空表 hm_foreach 不应触发任何节点回调");

    hm_clear(&guard.map);
    CHECK_TRUE(kCase, hm_size(&guard.map) == 0, "空表 hm_clear 后大小仍应为 0");
    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 2：验证常规插入/查找，以及多个 key 强制哈希碰撞落在同一桶链表时的头/中/尾删除
void test_basic_and_collisions() {
    const char *kCase = "基础增删查与哈希冲突链";
    std::vector<std::unique_ptr<KVNode>> pool;
    HMapGuard guard;

    // 1. 常规插入与查找
    for (uint64_t i = 1; i <= 10; ++i) {
        KVNode *n = make_node(pool, i, i * 100, hash_u64(i));
        hm_insert(&guard.map, &n->node);
        CHECK_TRUE(kCase, hm_size(&guard.map) == i,
                   "插入第 " << i << " 个节点后，预期 hm_size=" << i
                             << "，实际=" << hm_size(&guard.map));
    }

    for (uint64_t i = 1; i <= 10; ++i) {
        HNode *found = lookup_key(guard.map, i, hash_u64(i));
        CHECK_TRUE(kCase, found != nullptr,
                   "查找已插入 key=" << i << " 返回 nullptr");
        KVNode *kv = container_of(found, KVNode, node);
        CHECK_TRUE(kCase, kv->key == i && kv->val == i * 100,
                   "查找到的节点数据不匹配，预期 (" << i << ", " << i * 100
                                                    << ")，实际 (" << kv->key << ", " << kv->val << ")");
    }

    // 2. 强制哈希冲突：5 个不同 key 共用同一个 hcode，验证拉链头/中/尾删除
    constexpr uint64_t kSameHash = 0x12345678ULL;
    const uint64_t base_key = 1000;
    for (uint64_t i = 0; i < 5; ++i) {
        KVNode *n = make_node(pool, base_key + i, (base_key + i) * 3, kSameHash);
        hm_insert(&guard.map, &n->node);
    }
    CHECK_TRUE(kCase, hm_size(&guard.map) == 15,
               "插入 5 个同哈希冲突节点后，预期 hm_size=15，实际=" << hm_size(&guard.map));

    // 删除不存在的同哈希 key 不应影响链表
    CHECK_TRUE(kCase, delete_key(guard.map, base_key + 99, kSameHash) == nullptr,
               "删除不存在的冲突 key 预期返回 nullptr");
    CHECK_TRUE(kCase, hm_size(&guard.map) == 15, "误删后 hm_size 发生了变化");

    // 按中间、头、尾顺序逐个删除冲突链节点，确保剩余节点完整可达
    const uint64_t del_order[5] = {2, 4, 0, 3, 1};
    std::unordered_set<uint64_t> alive_collision = {1000, 1001, 1002, 1003, 1004};
    size_t expected_size = 15;
    for (uint64_t offset : del_order) {
        uint64_t target = base_key + offset;
        HNode *removed = delete_key(guard.map, target, kSameHash);
        CHECK_TRUE(kCase, removed != nullptr,
                   "删除冲突链节点 key=" << target << " 返回 nullptr");
        KVNode *kv = container_of(removed, KVNode, node);
        CHECK_TRUE(kCase, kv->key == target,
                   "删除冲突链返回了错误节点，预期 key=" << target << "，实际=" << kv->key);

        alive_collision.erase(target);
        --expected_size;
        CHECK_TRUE(kCase, hm_size(&guard.map) == expected_size,
                   "删除冲突链节点后预期 hm_size=" << expected_size
                                                   << "，实际=" << hm_size(&guard.map));
        CHECK_TRUE(kCase, lookup_key(guard.map, target, kSameHash) == nullptr,
                   "已删除节点 key=" << target << " 仍能被查到");

        for (uint64_t remain : alive_collision) {
            HNode *hit = lookup_key(guard.map, remain, kSameHash);
            CHECK_TRUE(kCase, hit != nullptr,
                       "删除 key=" << target << " 后导致同链存活节点 key=" << remain << " 丢失");
        }
    }

    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 3：2000 键规模触发多轮扩容与渐进式迁移，对照 std::unordered_map 校验零丢失与 hm_foreach 一致性
void test_progressive_rehash_and_foreach() {
    const char *kCase = "2000 键渐进式 rehash 与 hm_foreach 一致性";
    std::vector<std::unique_ptr<KVNode>> pool;
    HMapGuard guard;
    std::unordered_map<uint64_t, uint64_t> ref;

    // 1. 连续写入 2000 个键，跨越多次扩容与渐进式迁移
    constexpr uint64_t kCount = 2000;
    for (uint64_t i = 0; i < kCount; ++i) {
        uint64_t val = i * 17 + 7;
        KVNode *n = make_node(pool, i, val, hash_u64(i));
        hm_insert(&guard.map, &n->node);
        ref[i] = val;

        CHECK_TRUE(kCase, hm_size(&guard.map) == ref.size(),
                   "插入第 " << (i + 1) << " 个键后，预期 hm_size=" << ref.size()
                             << "，实际=" << hm_size(&guard.map));

        // 写入过程中穿插抽查早期写入的键，覆盖 older + newer 双表共存态
        if (i > 0 && (i % 97 == 0)) {
            uint64_t probe_k = i / 3;
            HNode *hit = lookup_key(guard.map, probe_k, hash_u64(probe_k));
            CHECK_TRUE(kCase, hit != nullptr,
                       "写入至 " << i << " 键期间，抽查旧键 key=" << probe_k << " 丢失");
            KVNode *kv = container_of(hit, KVNode, node);
            CHECK_TRUE(kCase, kv->val == ref[probe_k],
                       "抽查旧键 key=" << probe_k << " 的值被破坏");
        }
    }

    // 2. 全量读取校验 2000 键零丢失
    for (const auto &item : ref) {
        HNode *hit = lookup_key(guard.map, item.first, hash_u64(item.first));
        CHECK_TRUE(kCase, hit != nullptr,
                   "2000 键写入完毕后，key=" << item.first << " 查找失败");
        KVNode *kv = container_of(hit, KVNode, node);
        CHECK_TRUE(kCase, kv->val == item.second,
                   "key=" << item.first << " 值不匹配，预期 " << item.second
                          << "，实际 " << kv->val);
    }

    // 3. 交错删除偶数键（1000 个）并插入 500 个新键（2000..2499）
    for (uint64_t i = 0; i < kCount; i += 2) {
        HNode *removed = delete_key(guard.map, i, hash_u64(i));
        CHECK_TRUE(kCase, removed != nullptr,
                   "交错删除偶数 key=" << i << " 返回 nullptr");
        ref.erase(i);

        // 每删 2 个偶数键，顺手插入 1 个新键制造负载波动
        uint64_t new_k = kCount + (i / 2);
        if (new_k < kCount + 500) {
            uint64_t new_v = new_k * 31 + 1;
            KVNode *n = make_node(pool, new_k, new_v, hash_u64(new_k));
            hm_insert(&guard.map, &n->node);
            ref[new_k] = new_v;
        }
    }

    CHECK_TRUE(kCase, hm_size(&guard.map) == ref.size(),
               "交错增删后预期 hm_size=" << ref.size()
                                         << "，实际=" << hm_size(&guard.map));

    // 校验所有已删偶数键确实不存在，所有存活键均准确存在
    for (uint64_t i = 0; i < kCount + 500; ++i) {
        HNode *hit = lookup_key(guard.map, i, hash_u64(i));
        auto it = ref.find(i);
        if (it == ref.end()) {
            CHECK_TRUE(kCase, hit == nullptr,
                       "已删除键 key=" << i << " 仍被查到");
        } else {
            CHECK_TRUE(kCase, hit != nullptr,
                       "存活键 key=" << i << " 查找失败");
            KVNode *kv = container_of(hit, KVNode, node);
            CHECK_TRUE(kCase, kv->val == it->second,
                       "存活键 key=" << i << " 的值异常");
        }
    }

    // 4. hm_foreach 全量遍历一致性检查（无漏访、无重复）
    ForeachCollector full_ctx;
    hm_foreach(&guard.map, &collect_cb, &full_ctx);
    CHECK_TRUE(kCase, !full_ctx.saw_null, "hm_foreach 回调收到了空指针节点");
    CHECK_TRUE(kCase, full_ctx.keys.size() == ref.size(),
               "hm_foreach 遍历数量不匹配，预期 " << ref.size()
                                                  << "，实际 " << full_ctx.keys.size());
    std::unordered_set<uint64_t> seen;
    for (uint64_t k : full_ctx.keys) {
        CHECK_TRUE(kCase, ref.count(k) == 1, "hm_foreach 返回了不在表中的 key=" << k);
        CHECK_TRUE(kCase, seen.insert(k).second, "hm_foreach 重复遍历了 key=" << k);
    }

    // 5. hm_foreach 回调返回 false 提前中止
    ForeachCollector early_ctx;
    early_ctx.limit = 10;
    hm_foreach(&guard.map, &collect_cb, &early_ctx);
    CHECK_TRUE(kCase, early_ctx.keys.size() == 10,
               "hm_foreach 在回调返回 false 后应立即停止，预期访问 10 个节点，实际访问 "
                   << early_ctx.keys.size());

    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 4：验证 hm_clear 彻底释放桶数组并归零计数，且清空后的 HMap 可正常再次写入复用
void test_clear_and_reuse() {
    const char *kCase = "hm_clear 清空与复用无泄漏";
    std::vector<std::unique_ptr<KVNode>> pool;
    HMapGuard guard;

    for (uint64_t i = 0; i < 300; ++i) {
        KVNode *n = make_node(pool, i, i, hash_u64(i));
        hm_insert(&guard.map, &n->node);
    }
    CHECK_TRUE(kCase, hm_size(&guard.map) == 300,
               "清空前预期 hm_size=300，实际=" << hm_size(&guard.map));

    hm_clear(&guard.map);
    CHECK_TRUE(kCase, hm_size(&guard.map) == 0,
               "hm_clear 后预期 hm_size=0，实际=" << hm_size(&guard.map));
    CHECK_TRUE(kCase, lookup_key(guard.map, 10, hash_u64(10)) == nullptr,
               "hm_clear 后旧键 key=10 仍能被查到");

    // 清空后复用
    for (uint64_t i = 500; i < 550; ++i) {
        KVNode *n = make_node(pool, i, i * 2, hash_u64(i));
        hm_insert(&guard.map, &n->node);
    }
    CHECK_TRUE(kCase, hm_size(&guard.map) == 50,
               "清空后重新插入 50 键，预期 hm_size=50，实际=" << hm_size(&guard.map));
    HNode *hit = lookup_key(guard.map, 525, hash_u64(525));
    CHECK_TRUE(kCase, hit != nullptr, "清空复用后查找 key=525 返回 nullptr");
    CHECK_TRUE(kCase, container_of(hit, KVNode, node)->val == 1050,
               "清空复用后 key=525 的值不正确");

    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 5：验证极度稀疏的哈希表在触发 rehash 空桶上限后仍不丢键、无死循环
void test_sparse_rehash_empty_visits() {
    const char *kCase = "极度稀疏表渐进式 rehash 与空桶扫描上限";
    std::vector<std::unique_ptr<KVNode>> pool;
    HMapGuard guard;

    constexpr uint64_t kTotal = 4096;
    constexpr uint64_t kKeep = 16;
    for (uint64_t i = 0; i < kTotal; ++i) {
        KVNode *n = make_node(pool, i, i + 100, hash_u64(i));
        hm_insert(&guard.map, &n->node);
    }
    // 删掉绝大部分节点，仅留 16 个旧键制造极度稀疏桶分布
    for (uint64_t i = kKeep; i < kTotal; ++i) {
        HNode *removed = delete_key(guard.map, i, hash_u64(i));
        CHECK_TRUE(kCase, removed != nullptr, "删除旧键失败 key=" << i);
    }
    CHECK_TRUE(kCase, hm_size(&guard.map) == kKeep,
               "删除后预期 hm_size=" << kKeep << "，实际=" << hm_size(&guard.map));

    // 插入一批新键并反复查删，推进可能存在的稀疏迁移
    for (uint64_t i = 10000; i < 12048; ++i) {
        KVNode *n = make_node(pool, i, i + 1, hash_u64(i));
        hm_insert(&guard.map, &n->node);
    }
    for (uint64_t i = 10000; i < 12048; i += 2) {
        HNode *removed = delete_key(guard.map, i, hash_u64(i));
        CHECK_TRUE(kCase, removed != nullptr, "删除新键失败 key=" << i);
    }

    // 校验 16 个旧键与 1024 个奇数新键全部完好
    for (uint64_t i = 0; i < kKeep; ++i) {
        HNode *hit = lookup_key(guard.map, i, hash_u64(i));
        CHECK_TRUE(kCase, hit != nullptr && container_of(hit, KVNode, node)->val == i + 100,
                   "稀疏迁移后旧键丢失或值错误 key=" << i);
    }
    for (uint64_t i = 10001; i < 12048; i += 2) {
        HNode *hit = lookup_key(guard.map, i, hash_u64(i));
        CHECK_TRUE(kCase, hit != nullptr && container_of(hit, KVNode, node)->val == i + 1,
                   "稀疏迁移后新键丢失或值错误 key=" << i);
    }
    CHECK_TRUE(kCase, hm_size(&guard.map) == kKeep + 1024,
               "最终元素总数不匹配，预期=" << (kKeep + 1024) << "，实际=" << hm_size(&guard.map));
    std::cout << "[PASS] " << kCase << "\n";
}

}  // namespace

int main() {
    std::cout << "=== 运行单元测试：test_hashtable (Ch.8 渐进式 Rehash 哈希表) ===\n";
    try {
        test_empty_map();
        test_basic_and_collisions();
        test_progressive_rehash_and_foreach();
        test_clear_and_reuse();
        test_sparse_rehash_empty_visits();
    } catch (const TestFailure &ex) {
        std::cerr << ex.message << "\n";
        return 1;
    }
    std::cout << "=== test_hashtable 全部 5 组用例通过！ ===\n";
    return 0;
}
