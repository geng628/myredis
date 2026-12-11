#pragma once

#include <cstddef>
#include <cstdint>

// ============================================================================
// Ch.10 - Ch.11 侵入式 AVL 平衡二叉搜索树（含子树大小 cnt 增强）
//
// 教程对应：https://docs.hanzel.top/redis/ 第 10 章 & 第 11 章
//
// 核心设计理念：
//   1. 侵入式结构：AVLNode 不存放键值也不关心比较逻辑，查找与插入位置定位由宿主
//      （例如 ZSet）完成，AVL 模块只负责旋转、失衡修复（avl_fix）、摘除（avl_del）
//      与按排名偏移（avl_offset）。
//   2. 维护三项核心不变式：
//      - parent 指针双向一致（若 c = p->left/right 且 c != nullptr，必有 c->parent == p）
//      - height == 1 + max(avl_height(left), avl_height(right))，且 |h(L) - h(R)| <= 1
//      - cnt == 1 + avl_cnt(left) + avl_cnt(right)（用于 Ch.11 O(log N) 排名偏移查询）
//
// 面试高频考点：
//   - 为什么节点保留 parent 指针？支持非递归自底向上失衡修复（avl_fix），且能让 avl_offset
//     从任意已知节点出发向上爬升实现 O(log N) 双向排名偏移，无需每次从根重新遍历。
//   - AVL 树 vs 红黑树 vs 跳表：AVL 严格平衡（|Δh|<=1），读查树高更低，写删可能向上多轮旋转；
//     真实 Redis ZSet 选用跳表（实现简洁、范围扫描局部性好），本项目选用增强 AVL 树以深入掌握树旋转与子树统计。
// ============================================================================

struct AVLNode {
    AVLNode *parent = nullptr; // 父节点指针（树根为 nullptr），用于向上回溯修复与排名偏移爬升
    AVLNode *left = nullptr;   // 左孩子指针（存放更小的键）
    AVLNode *right = nullptr;  // 右孩子指针（存放更大的键）
    uint32_t height = 0;       // 当前子树高度（单节点叶子为 1，空指针视为 0）
    uint32_t cnt = 0;          // 当前子树节点总数（含自身，叶子为 1，空指针视为 0）
};

// 初始化孤立 AVL 节点（单节点高度与子树计数均为 1，插入树前必须调用）
inline void avl_init(AVLNode *node) {
    node->parent = nullptr;
    node->left = nullptr;
    node->right = nullptr;
    node->height = 1;
    node->cnt = 1;
}

// 空指针安全地获取子树高度（空子树高度约定为 0，简化旋转与平衡因子计算）
inline uint32_t avl_height(const AVLNode *node) {
    return node ? node->height : 0;
}

// 空指针安全地获取子树节点数（空子树计数约定为 0，简化排名偏移计算）
inline uint32_t avl_cnt(const AVLNode *node) {
    return node ? node->cnt : 0;
}

// 从发生结构变化的节点开始一路向上修复高度、计数与平衡性，返回修复后的整棵树新根
AVLNode *avl_fix(AVLNode *node);

// 从 AVL 树中摘除指定节点并恢复平衡，返回删除后的整棵树新根（树变空时返回 nullptr）
AVLNode *avl_del(AVLNode *node);

// [Ch.11] 从任意节点按中序排名偏移 offset 步（可正可负，0 返回自身，越界返回 nullptr）
AVLNode *avl_offset(AVLNode *node, int64_t offset);
