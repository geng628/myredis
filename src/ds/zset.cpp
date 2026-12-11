#include "ds/zset.hpp"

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

bool zset_insert(ZSet *zset, const char *name, size_t len, double score) {
    // [Ch.11 TODO]
    // 1. 先调用 zset_lookup(zset, name, len) 判断成员是否已存在；
    // 2. 若已存在：调用 zset_update 更新分数，返回 false（表示更新而非新增）；
    // 3. 若不存在：分配新 ZNode，同时插入 zset->hmap（hm_insert）与 AVL 树（tree_insert），
    //    返回 true（表示新增成功）。
    (void)zset;
    (void)name;
    (void)len;
    (void)score;
    return false;
}

ZNode *zset_lookup(ZSet *zset, const char *name, size_t len) {
    // [Ch.11 TODO]
    // 1. 若 zset->root == nullptr，直接返回 nullptr；
    // 2. 在栈上构造临时查找键 HKey（计算 str_hash），调用 hm_lookup(&zset->hmap, &key.node, &hcmp)；
    // 3. 命中后使用 container_of(found, ZNode, hmap) 返回对应 ZNode *，未命中返回 nullptr。
    (void)zset;
    (void)name;
    (void)len;
    return nullptr;
}

void zset_delete(ZSet *zset, ZNode *node) {
    // [Ch.11 TODO]
    // 双索引必须严格保持一致：
    // 1. 从 zset->hmap 中摘除该节点（hm_delete）；
    // 2. 从 AVL 树中摘除该节点：zset->root = avl_del(&node->tree)；
    // 3. 释放 node 内存（znode_del / free）。
    // 踩坑提醒：先完成两个索引的摘除再释放 node，切勿在 free(node) 后再读取 node->name 或 node->tree！
    (void)zset;
    (void)node;
}

ZNode *zset_seekge(ZSet *zset, double score, const char *name, size_t len) {
    // [Ch.11 TODO]
    // 在 AVL 树中二分查找首个 >= (score, name) 的最小节点（lower_bound 语义）：
    // 1. 从 cur = zset->root 出发，维护候选答案 found = nullptr；
    // 2. 若 cur < (score, name)（利用 zless 判断），则当前节点及其左子树均太小，走右子树 cur = cur->right；
    // 3. 否则 cur >= (score, name)，记录候选 found = cur，再向左子树 cur = cur->left 尝试寻找更小的合格节点；
    // 4. 遍历结束后，若 found != nullptr 则用 container_of(found, ZNode, tree) 返回，否则返回 nullptr。
    (void)zset;
    (void)score;
    (void)name;
    (void)len;
    return nullptr;
}

ZNode *znode_offset(ZNode *node, int64_t offset) {
    // [Ch.11 TODO]
    // 1. 若 node == nullptr 直接返回 nullptr；
    // 2. 调用 AVLNode *tnode = avl_offset(&node->tree, offset)；
    // 3. 若 tnode != nullptr 则通过 container_of(tnode, ZNode, tree) 返回 ZNode *，否则返回 nullptr。
    (void)node;
    (void)offset;
    return nullptr;
}

void zset_clear(ZSet *zset) {
    // [Ch.11 TODO]
    // 1. 调用 hm_clear(&zset->hmap) 释放哈希表桶数组；
    // 2. 后序遍历整棵 AVL 树（tree_dispose），释放每一个 ZNode（先递归清理左右子树，最后释放自身，防止 UAF）；
    // 3. 将 zset->root 置为 nullptr。
    (void)zset;
}
