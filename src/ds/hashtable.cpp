#include "ds/hashtable.hpp"

#include <cassert> // assert
#include <cstdlib> // calloc, free

// ============================================================================
// Ch.8 渐进式 Rehash 哈希表实现区（手写 TODO 骨架）
//
// 推荐先在文件内自行编写静态辅助函数（static），再组装下方 6 个对外接口：
//   1. h_init(HTab *htab, size_t n)
//      - 断言 n 必须为 2 的幂次：n > 0 && ((n - 1) & n) == 0
//      - 使用 calloc(n, sizeof(HNode *)) 分配桶数组：
//        原理：calloc 借助操作系统的零页按需分页机制延迟分配物理内存，
//        即使分配超大数组也不会瞬间清零阻塞单线程事件循环。
//      - 初始化 htab->mask = n - 1, htab->size = 0。
//
//   2. h_insert(HTab *htab, HNode *node)
//      - 计算桶下标 pos = node->hcode & htab->mask，采用头插法插入链表，size++。
//
//   3. h_lookup(HTab *htab, HNode *key, bool (*eq)(HNode *, HNode *)) -> HNode **
//      - 经典二级指针技巧：返回指向目标节点“前驱指针字段”的地址（&htab->tab[pos] 或 &cur->next）。
//      - 好处：查找与删除共用同一个函数，删除时直接 *from = node->next，无需特殊处理头节点！
//      - 比较优化：先比 cur->hcode == key->hcode，相等后再调用 eq(cur, key)，减少字符串比较开销。
//      - 边界提醒：当 htab->tab == nullptr 时直接返回 nullptr。
//
//   4. h_detach(HTab *htab, HNode **from) -> HNode *
//      - 将 *from 指向的节点从单链表中摘下，htab->size--，并返回该节点指针。
//
//   5. hm_help_rehashing(HMap *hmap)
//      - 每次操作最多搬迁 k_rehashing_work = 128 个节点，避免单次调用耗时过长。
//      - 从 hmap->migrate_pos 开始扫描 older.tab：跳过空桶，将非空桶头节点摘下并插入 newer。
//      - 关键收尾：当 older.size == 0 && older.tab != nullptr 时，free(older.tab) 并重置 older = HTab{}。
//
//   6. hm_trigger_rehashing(HMap *hmap)
//      - 断言 hmap->older.tab == nullptr（同一时刻只允许进行一轮 rehash）。
//      - 将 newer 整体移交给 older，以 2 倍原容量 (newer.mask + 1) * 2 重新 h_init(&hmap->newer)，
//        并将 migrate_pos 归零。
//
// 建议阈值常量（自行定义）：
//   - k_max_load_factor = 8    （当 newer.size >= (newer.mask + 1) * 8 时触发扩容）
//   - k_rehashing_work  = 128  （单次操作搬迁节点上限）
//
// 验收命令：
//   cmake --build build && ./build/test_hashtable
//   python3 tests/test_redis.py --chapter 8
// ============================================================================
namespace {

#ifndef MYREDIS_MAX_LOAD_FACTOR
#define MYREDIS_MAX_LOAD_FACTOR 1
#endif
constexpr size_t k_max_load_factor = MYREDIS_MAX_LOAD_FACTOR; // Stage 3：默认负载因子 1（对齐真 Redis dict），支持编译期对照实验
constexpr size_t k_rehashing_work = 128;                      // 每次操作最多搬迁的节点数
constexpr size_t k_max_empty_visits = k_rehashing_work * 10;  // 参考 Redis dictRehash，限制单次空桶扫描上限以平稳 P99

// ---------------------------------------------------------------------------
// 单表操作（h_*）
// ---------------------------------------------------------------------------

void h_init(HTab *htab, size_t size) {
    assert(size > 0 && ((size-1)&size) == 0);
    htab->tab = static_cast<HNode **>(calloc(size, sizeof(HNode *)));
    htab->mask = size - 1;
    htab->size = 0;
}

void h_insert(HTab *htab, HNode *node) {
    // TODO: 头插法插入 tab[node->hcode & mask]，size++
    size_t pos = node->hcode & htab->mask;
    HNode *next = htab->tab[pos];
    node->next = next;
    htab->tab[pos] = node;
    htab->size++;
}

HNode **h_lookup(HTab *htab, HNode *key, bool (*eq)(HNode *, HNode *)) {
    // TODO: 返回指向目标节点的“前驱指针字段”的地址；tab 为空或未找到返回 nullptr
    if (!htab->tab) {
        return nullptr;
    }
    size_t pos = key->hcode & htab->mask;
    HNode **from = &htab->tab[pos];
    for (HNode *cur; (cur = *from) != nullptr; from = &cur->next) {
        if (cur->hcode == key->hcode && eq(cur, key)) {
            return from;
        }
    }
    return nullptr;
}

HNode *h_detach(HTab *htab, HNode **from) {
    // TODO: 把 *from 指向的节点从链表摘下，size--，返回该节点
    HNode *node = *from;
    *from = node->next;
    htab->size--;
    return node;
}

// ---------------------------------------------------------------------------
// 双表协调（渐进式 rehash）
// ---------------------------------------------------------------------------

void hm_trigger_rehashing(HMap *hmap) {
    // TODO: assert(older.tab == nullptr)；older = newer；newer 以 2 倍容量 h_init；migrate_pos = 0
    assert(hmap->older.tab == nullptr);
    hmap->older = hmap->newer;
    h_init(&hmap->newer, (hmap->newer.mask + 1) * 2);
    hmap->migrate_pos = 0;
}

void hm_help_rehashing(HMap *hmap) {
    // 快路径：无正在进行中的迁移时立刻返回
    if (!hmap->older.tab) {
        return;
    }
    // 从 older 的 migrate_pos 开始，最多搬 k_rehashing_work 个节点、最多跳过 k_max_empty_visits 个空桶
    size_t nwork = 0;
    size_t empty_visits = 0;
    while (nwork < k_rehashing_work && hmap->older.size > 0) {
        assert(hmap->migrate_pos <= hmap->older.mask);
        HNode **from = &hmap->older.tab[hmap->migrate_pos];
        if (!*from) {
            hmap->migrate_pos++;
            if (++empty_visits >= k_max_empty_visits) {
                break;
            }
            continue;
        }
        h_insert(&hmap->newer, h_detach(&hmap->older, from));
        nwork++;
    }
    if (hmap->older.size == 0) {
        free(hmap->older.tab);
        hmap->older = HTab{};
    }
}
bool h_foreach(HTab *htab, bool (*f)(HNode *, void *), void *arg) {
    for (size_t i = 0; htab->tab && i <= htab->mask; i++) {
        for (HNode *node = htab->tab[i]; node; node = node->next) {
            if (!f(node,arg)) {
                return false;
            }
        }
    }
    return true;
}
} // namespace

HNode *hm_lookup(HMap *hmap, HNode *key, bool (*eq)(HNode *, HNode *)) {
    // [Ch.8 TODO]
    // 1. 先调用 hm_help_rehashing(hmap) 推进渐进式迁移；
    // 2. 先在 hmap->newer 中查找（h_lookup）；
    // 3. 若未命中，再去 hmap->older 中查找；
    // 4. 若二级指针 from 非空，返回 *from，否则返回 nullptr。
    hm_help_rehashing(hmap);
    HNode **from = h_lookup(&hmap->newer, key, eq);
    if (!from) {
        from = h_lookup(&hmap->older, key, eq);
    }
    return from ? *from : nullptr;
}

void hm_insert(HMap *hmap, HNode *node) {
    // [Ch.8 TODO]
    // 1. 若 hmap->newer.tab == nullptr，先以初始容量（如 4）初始化 hmap->newer；
    // 2. 将 node 插入 hmap->newer；
    // 3. 若当前未在迁移（hmap->older.tab == nullptr），检查负载因子是否达到阈值
    //    （newer.size >= (newer.mask + 1) * k_max_load_factor），达到则触发 hm_trigger_rehashing；
    // 4. 调用 hm_help_rehashing(hmap) 推进迁移。
    // 踩坑提醒：注意不要在已有 older 未迁完时再次触发扩容，否则会丢失 older 的数据！
    if (!hmap->newer.tab) {
        h_init(&hmap->newer, 4);
    }
    h_insert(&hmap->newer, node);
    if (!hmap->older.tab) {
        const size_t threshold = (hmap->newer.mask + 1) * k_max_load_factor;
        if (hmap->newer.size >= threshold) {
            hm_trigger_rehashing(hmap);
        }
    }
    hm_help_rehashing(hmap);
}

HNode *hm_delete(HMap *hmap, HNode *key, bool (*eq)(HNode *, HNode *)) {
    // [Ch.8 TODO]
    // 1. 先调用 hm_help_rehashing(hmap)；
    // 2. 先在 newer 中查找，若命中则调用 h_detach(&hmap->newer, from) 并返回被摘除节点；
    // 3. 否则在 older 中查找，若命中则调用 h_detach(&hmap->older, from) 并返回被摘除节点；
    // 4. 两张表均未找到则返回 nullptr。
    // 注意：仅摘除链表节点，不要在此处 free/delete 宿主对象！
    hm_help_rehashing(hmap);
    if (HNode **from = h_lookup(&hmap->newer, key, eq)) {
        return h_detach(&hmap->newer, from);
    }
    if (HNode **from = h_lookup(&hmap->older, key, eq)) {
        return h_detach(&hmap->older, from);
    }
    return nullptr;
}

void hm_clear(HMap *hmap) {
    // [Ch.8 TODO]
    // 1. 分别 free(hmap->newer.tab) 与 free(hmap->older.tab)（free(nullptr) 是安全的）；
    // 2. 重置 *hmap = HMap{}，避免悬空指针与重复释放。
    free(hmap->newer.tab);
    free(hmap->older.tab);
    *hmap = HMap{};
}

size_t hm_size(const HMap *hmap) {
    // [Ch.8 TODO]
    // 返回 newer 与 older 两张表的总元素个数：hmap->newer.size + hmap->older.size。
    return hmap->newer.size + hmap->older.size;
}

void hm_foreach(HMap *hmap, bool (*f)(HNode *, void *), void *arg) {
    // [Ch.8 TODO]
    // 1. 依次遍历 hmap->newer 和 hmap->older 两张表（可抽一个静态辅助函数 h_foreach）；
    // 2. 对每个桶链表中的每个节点调用 f(node, arg)；
    // 3. 若回调返回 false，立即中止全部遍历（注意：newer 中提前停止时不要再遍历 older）；
    // 4. 边界提醒：当某张表的 tab == nullptr 或 size == 0 时直接跳过，避免空指针解引用。
    h_foreach(&hmap->newer, f, arg) && h_foreach(&hmap->older, f, arg);
}
