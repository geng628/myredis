#pragma once

#include <cstddef>
#include <cstdint>

// ============================================================================
// Ch.8 侵入式渐进式 Rehash 哈希表（Intrusive Hash Table with Progressive Rehashing）
//
// 教程对应：https://docs.hanzel.top/redis/ 第 8 章
//
// 核心设计理念：
//   1. 侵入式节点（HNode）：节点本身不持有 Key/Value 数据，而是作为成员嵌入宿主结构体
//      （例如 Entry、ZNode），通过 container_of(ptr, HostType, member) 反推宿主指针，
//      避免额外堆分配并实现与业务类型的完全解耦。
//   2. 渐进式 Rehash（HMap 维护 newer + older 两张 HTab）：
//      Redis 是单线程事件循环，如果一次性把百万级 Key 搬迁到新表会造成严重延迟毛刺。
//      通过每次读写操作只搬迁常数个节点，将 O(N) 扩容开销平摊到后续操作中。
//
// 面试高频考点：
//   - 为什么选拉链法而不是开放寻址？拉链法可支持更高负载因子（如 8）、删除更简单，且与侵入式节点天然契合。
//   - 为什么桶数组长度必须是 2 的幂次？可用位运算 (hcode & mask) 替代昂贵的取模运算 (%)。
//   - 为什么用 calloc 分配新桶数组？利用 OS 零页按需分页延迟分配物理页，避免大表初始化瞬间卡顿主线程。
// ============================================================================

struct HNode {
    HNode *next = nullptr; // 拉链法单链表后继指针，指向同一哈希桶中的下一个节点
    uint64_t hcode = 0;    // 缓存键的哈希值，查找与渐进迁移时避免重复计算哈希
};

struct HTab {
    HNode **tab = nullptr; // 哈希桶数组指针（长度必须为 2 的幂次）
    size_t mask = 0;       // 掩码 = 桶数量 - 1，用 (hcode & mask) 替代取模
    size_t size = 0;       // 当前哈希表中的节点总数
};

struct HMap {
    HTab newer;             // 活跃新表（所有新插入都写入此处）
    HTab older;             // 迁移中的旧表（无迁移任务时 older.tab == nullptr）
    size_t migrate_pos = 0; // 旧表中下一次待扫描迁移的桶索引
};

// 查找与 key 匹配的节点；若存在返回匹配节点指针，否则返回 nullptr
HNode *hm_lookup(HMap *hmap, HNode *key, bool (*eq)(HNode *, HNode *));

// 将新节点插入哈希表（调用方负责保证节点尚未在表中，且已设置好 node->hcode）
void hm_insert(HMap *hmap, HNode *node);

// 查找并从哈希表中摘除匹配节点，返回被摘除的节点指针（不释放宿主内存）；未找到返回 nullptr
HNode *hm_delete(HMap *hmap, HNode *key, bool (*eq)(HNode *, HNode *));

// 释放哈希表内部桶数组并重置状态（注意：不释放侵入式节点所在的宿主对象）
void hm_clear(HMap *hmap);

// 返回哈希表当前元素总数（newer.size + older.size）
size_t hm_size(const HMap *hmap);

// 遍历哈希表中的所有节点；回调 f(node, arg) 返回 false 时提前中止遍历
void hm_foreach(HMap *hmap, bool (*f)(HNode *, void *), void *arg);
