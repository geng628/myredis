#pragma once

#include <cstddef>
#include <cstdint>

#include "ds/avl.hpp"
#include "ds/hashtable.hpp"

// ============================================================================
// Ch.11 有序集合（Sorted Set / ZSet = AVL 树 + 哈希表 双索引结构）
//
// 教程对应：https://docs.hanzel.top/redis/ 第 11 章
//
// 核心设计理念：
//   同一个 ZNode 同时嵌入 AVLNode 和 HNode 两个侵入式节点（零额外指针开销）：
//   - 通过 HMap 按 name 实现 O(1) 精确查找、去重与分数更新；
//   - 通过 AVL 树按二元组 (score, name) 升序组织，实现 O(log N) 范围定位与排名偏移。
//
// 面试高频考点：
//   - 为什么 ZSet 要同时维护哈希表与有序树两套索引？单一结构无法同时做到按 member O(1) 查分数
//     （ZSCORE）和按 (score, member) O(log N) 范围分页（ZQUERY）；双索引共享同一份 ZNode 内存。
//   - 为什么用尾部变长数组把 name 直接内联在 ZNode 末尾？合并结构体与字符串的两次堆分配为一次，
//     既减少内存碎片与额外指针开销，又显著提高 CPU Cache 局部性。
// ============================================================================

struct ZSet {
    AVLNode *root = nullptr; // 按 (score, name) 排序的 AVL 树根
    HMap hmap;               // 按 name 建立的哈希表索引
};

struct ZNode {
    AVLNode tree;       // 嵌入 AVL 树的侵入式节点，用于按 (score, name) 排序与排名偏移
    HNode hmap;         // 嵌入 HMap 的侵入式节点，用于按 name 实现 O(1) 点查与去重
    double score = 0.0; // 成员分值（第一排序键）
    size_t len = 0;     // 成员名 name 的实际字节长度（支持含 '\0' 的二进制安全字符串）
    // 说明：为在 C++17 -Wpedantic 下实现零编译警告，这里使用 char name[1] 替代
    // GCC 扩展 char name[0]（或 C99 柔性数组 char name[]）。
    // 分配内存时使用 malloc(offsetof(ZNode, name) + len) 或 sizeof(ZNode) + len，
    // 原理与教程中的柔性数组变长节点完全一致：name 紧随结构体末尾连续存放，避免二次分配。
    char name[1];
};

// 插入或更新成员：若为新增成员返回 true；若成员已存在并更新了分数返回 false
bool zset_insert(ZSet *zset, const char *name, size_t len, double score);

// 按成员名精确查找节点；不存在时返回 nullptr
ZNode *zset_lookup(ZSet *zset, const char *name, size_t len);

// 从 ZSet 的双索引（哈希表 + AVL 树）中删除节点并释放其内存
void zset_delete(ZSet *zset, ZNode *node);

// 查找首个满足 (node->score, node->name) >= (score, name) 的节点（范围查询起点）
ZNode *zset_seekge(ZSet *zset, double score, const char *name, size_t len);

// 从指定 ZNode 按有序排名偏移 offset 步（内部复用 avl_offset），越界返回 nullptr
ZNode *znode_offset(ZNode *node, int64_t offset);

// 清空整个有序集合，释放所有 ZNode 节点内存及哈希表内部桶数组
void zset_clear(ZSet *zset);
