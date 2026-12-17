#include "ds/zset.hpp"

#include <algorithm> // std::min
#include <cassert>   // assert
#include <cstdlib>   // malloc, free
#include <cstring>   // memcpy, memcmp

#include "common/common.hpp"

// ============================================================================
// Ch.11 有序集合实现区（手写 TODO 骨架）
//
// 推荐先在文件内自行编写以下静态辅助工具（static）：
//   1. znode_new(const char *name, size_t len, double score) / znode_del(ZNode *node)
//      - 使用 malloc(offsetof(ZNode, name) + len)（或 sizeof(ZNode) + len）一次性分配变长节点；
//      - 注意：malloc 不会调用成员默认初始化器，必须手动调用 avl_init(&node->tree)、
//        设置 node->hmap.next = nullptr、node->hmap.hcode = str_hash(...)、
//        node->score = score、node->len = len，并用 memcpy 拷贝 name 字节（支持含 '\0' 二进制数据）；
//      - 释放时对应调用 free(node)，切勿混用 new/free 或 malloc/delete（ASan 会直接报错）。
//
//   2. zless(AVLNode *lhs, double score, const char *name, size_t len) 与
//      zless(AVLNode *lhs, AVLNode *rhs)
//      - 定义全序比较规则：先比较 score 大小；score 相等时再按字节序比较 name：
//        使用 memcmp 比较 min(len1, len2) 字节，前缀相同则长度短者排在前面。
//
//   3. tree_insert(ZSet *zset, ZNode *node)
//      - 从 zset->root 向下按 zless 找到挂载槽位（二级指针或 parent + 左/右指针）；
//      - 挂载后必须正确设置 node->tree.parent = parent，再令 zset->root = avl_fix(&node->tree)。
//
//   4. zset_update(ZSet *zset, ZNode *node, double score)
//      - 若新旧 score 相等直接返回（省去一次树删插）；
//      - 否则：先 zset->root = avl_del(&node->tree) 摘除，重新 avl_init(&node->tree) 并改 score，
//        再 tree_insert(zset, node) 插回 AVL 树；
//      - 注意：哈希表索引键为 name 未变化，因此无需改动 zset->hmap！
//
//   5. 哈希表查找辅助结构 HKey { HNode node; const char *name; size_t len; } 与 hcmp 回调
//      - 构造栈上临时 HKey 配合 hm_lookup / hm_delete 使用，无需堆分配；
//      - hcmp 中通过 container_of 分别还原 ZNode 与 HKey，先比 len 再 memcmp。
//
// 验收命令：
//   cmake --build build && ./build/test_zset
//   python3 tests/test_redis.py --chapter 11
// ============================================================================

namespace {

// 一次性分配变长节点：使用 sizeof(ZNode) + len 确保对象至少满足 sizeof(ZNode) 大小
ZNode *znode_new(const char *name, size_t len, double score) {
    auto *node = static_cast<ZNode *>(std::malloc(sizeof(ZNode) + len));
    assert(node != nullptr);
    avl_init(&node->tree);
    node->hmap.next = nullptr;
    node->hmap.hcode = str_hash(reinterpret_cast<const uint8_t *>(name), len);
    node->score = score;
    node->len = len;
    if (len > 0) {
        std::memcpy(node->name, name, len);
    }
    return node;
}

void znode_del(ZNode *node) {
    std::free(node);
}

// 栈上临时哈希查找键，避免查找/删除时构造完整 ZNode
struct HKey {
    HNode node;
    const char *name = nullptr;
    size_t len = 0;
};

bool hcmp(HNode *node, HNode *key) {
    const ZNode *znode = container_of(node, ZNode, hmap);
    const HKey *hkey = container_of(key, HKey, node);
    if (znode->len != hkey->len) {
        return false;
    }
    return znode->len == 0 || std::memcmp(znode->name, hkey->name, znode->len) == 0;
}

// 按节点指针自身判等（供 zset_delete 直接按已知 ZNode::hmap 摘除，免去 memcmp）
bool hnode_same(HNode *lhs, HNode *rhs) {
    return lhs == rhs;
}

// 全序比较：先比较 score，同分时按字节序比较 name（前缀相同时短者在前）
bool zless(AVLNode *lhs, double score, const char *name, size_t len) {
    const ZNode *zl = container_of(lhs, ZNode, tree);
    if (zl->score != score) {
        return zl->score < score;
    }
    const size_t min_len = std::min(zl->len, len);
    const int rv = (min_len > 0) ? std::memcmp(zl->name, name, min_len) : 0;
    if (rv != 0) {
        return rv < 0;
    }
    return zl->len < len;
}

bool zless(AVLNode *lhs, AVLNode *rhs) {
    const ZNode *zr = container_of(rhs, ZNode, tree);
    return zless(lhs, zr->score, zr->name, zr->len);
}

void tree_insert(ZSet *zset, ZNode *node) {
    AVLNode *parent = nullptr;
    AVLNode **from = &zset->root;
    while (*from) {
        parent = *from;
        from = zless(&node->tree, parent) ? &parent->left : &parent->right;
    }
    *from = &node->tree;
    node->tree.parent = parent;
    zset->root = avl_fix(&node->tree);
}

// 更新已有节点的分数：仅在 AVL 树中摘除重插，HMap 键为 name 无需改动
void zset_update(ZSet *zset, ZNode *node, double score) {
    if (node->score == score) {
        return;
    }
    zset->root = avl_del(&node->tree);
    avl_init(&node->tree);
    node->score = score;
    tree_insert(zset, node);
}

// 后序遍历释放整棵 AVL 树中的所有 ZNode，避免 UAF
void tree_dispose(AVLNode *node) {
    if (!node) {
        return;
    }
    tree_dispose(node->left);
    tree_dispose(node->right);
    znode_del(container_of(node, ZNode, tree));
}

} // namespace

bool zset_insert(ZSet *zset, const char *name, size_t len, double score) {
    if (ZNode *node = zset_lookup(zset, name, len)) {
        zset_update(zset, node, score);
        return false;
    }
    ZNode *node = znode_new(name, len, score);
    hm_insert(&zset->hmap, &node->hmap);
    tree_insert(zset, node);
    return true;
}

ZNode *zset_lookup(ZSet *zset, const char *name, size_t len) {
    if (!zset->root) {
        return nullptr;
    }
    HKey key;
    key.node.hcode = str_hash(reinterpret_cast<const uint8_t *>(name), len);
    key.name = name;
    key.len = len;
    HNode *found = hm_lookup(&zset->hmap, &key.node, &hcmp);
    return found ? container_of(found, ZNode, hmap) : nullptr;
}

void zset_delete(ZSet *zset, ZNode *node) {
    // 先从双索引（HMap + AVL）摘除，再释放内存（直接按指针判等摘除，省去 memcmp）
    HNode *found = hm_delete(&zset->hmap, &node->hmap, &hnode_same);
    assert(found == &node->hmap);
    (void)found; // 消除 Release (-DNDEBUG) 下 -Wunused-variable 告警

    zset->root = avl_del(&node->tree);
    znode_del(node);
}

ZNode *zset_seekge(ZSet *zset, double score, const char *name, size_t len) {
    AVLNode *found = nullptr;
    for (AVLNode *node = zset->root; node;) {
        if (zless(node, score, name, len)) {
            node = node->right;
        } else {
            found = node;
            node = node->left;
        }
    }
    return found ? container_of(found, ZNode, tree) : nullptr;
}

ZNode *znode_offset(ZNode *node, int64_t offset) {
    AVLNode *tnode = node ? avl_offset(&node->tree, offset) : nullptr;
    return tnode ? container_of(tnode, ZNode, tree) : nullptr;
}

void zset_clear(ZSet *zset) {
    hm_clear(&zset->hmap);
    tree_dispose(zset->root);
    zset->root = nullptr;
}
