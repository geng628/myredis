#include "ds/avl.hpp"

#include <algorithm> // std::max
#include <cassert>   // assert

// ============================================================================
// Ch.10 - Ch.11 侵入式 AVL 树实现区（手写 TODO 骨架）
//
// 推荐先在文件内自行编写以下静态辅助函数（static），再实现 3 个对外接口：
//   1. avl_update(AVLNode *node)
//      - 根据左右孩子重新计算 node->height 与 node->cnt：
//        height = 1 + max(avl_height(left), avl_height(right))
//        cnt    = 1 + avl_cnt(left) + avl_cnt(right)
//
//   2. rot_left(AVLNode *node) / rot_right(AVLNode *node) -> AVLNode *
//      - 单旋转操作，返回旋转后该子树的新根（new_node）。
//      - 最容易踩的 3 个坑：
//        (a) 过继子树（例如左旋时 new_node->left 变为 node->right）：
//            必须判断过继子树非空后再修改其 parent 指针！
//        (b) parent 反向链：别忘了更新 new_node->parent = old_parent 和 node->parent = new_node。
//        (c) 自底向上更新元信息：必须先 avl_update(node)（旧根在下），再 avl_update(new_node)（新根在上）！
//      - 注意：旋转函数通常只返回 new_node，由外层 avl_fix 负责把 new_node 挂回 old_parent 的左/右槽位。
//
//   3. avl_fix_left(AVLNode *node) / avl_fix_right(AVLNode *node) -> AVLNode *
//      - 处理 4 种经典失衡（LL / LR / RL / RR）：
//        * 左子树比右子树高 2 时（avl_fix_left）：
//          - 若左孩子的左子树高度 < 左孩子的右子树高度（LR 型双失衡），先对 node->left 做左旋；
//          - 再对 node 做右旋（LL 型直接单右旋）。
//        * 右子树比左子树高 2 时（avl_fix_right）：与上述完全镜像对称（RL 先右旋右孩子，再左旋）。
//
//   4. avl_del_easy(AVLNode *node) -> AVLNode *
//      - 辅助删除最多只有 1 个子节点的节点（node->left == nullptr || node->right == nullptr）。
//
// 验收命令：
//   cmake --build build && ./build/test_avl
// ============================================================================

namespace {

void avl_update(AVLNode *node) {
    node->height = 1 + std::max(avl_height(node->left), avl_height(node->right));
    node->cnt = 1 + avl_cnt(node->left) + avl_cnt(node->right);
}

AVLNode *rot_left(AVLNode *node) {
    AVLNode *parent = node->parent;
    AVLNode *new_node = node->right;
    AVLNode *inner = new_node->left;
    // node <-> inner
    node->right = inner;
    if (inner) {
        inner->parent = node;
    }
    // parent <- new_node
    new_node->parent = parent;
    // new_node <-> node
    new_node->left = node;
    node->parent = new_node;
    // 自底向上刷新元信息（旧根在下，新根在上）
    avl_update(node);
    avl_update(new_node);
    return new_node;
}

AVLNode *rot_right(AVLNode *node) {
    AVLNode *parent = node->parent;
    AVLNode *new_node = node->left;
    AVLNode *inner = new_node->right;
    // node <-> inner
    node->left = inner;
    if (inner) {
        inner->parent = node;
    }
    // parent <- new_node
    new_node->parent = parent;
    // new_node <-> node
    new_node->right = node;
    node->parent = new_node;
    // 自底向上刷新元信息（旧根在下，新根在上）
    avl_update(node);
    avl_update(new_node);
    return new_node;
}

// 左子树比右子树高 2：处理 LL / LR 失衡
AVLNode *avl_fix_left(AVLNode *node) {
    if (avl_height(node->left->left) < avl_height(node->left->right)) {
        node->left = rot_left(node->left);
    }
    return rot_right(node);
}

// 右子树比左子树高 2：处理 RR / RL 失衡
AVLNode *avl_fix_right(AVLNode *node) {
    if (avl_height(node->right->right) < avl_height(node->right->left)) {
        node->right = rot_right(node->right);
    }
    return rot_left(node);
}

// 辅助删除最多只有 1 个子节点的节点
AVLNode *avl_del_easy(AVLNode *node) {
    assert(!node->left || !node->right);
    AVLNode *child = node->left ? node->left : node->right;
    AVLNode *parent = node->parent;
    if (child) {
        child->parent = parent;
    }
    if (!parent) {
        return child; // 删掉的是根节点
    }
    AVLNode **from = (parent->left == node) ? &parent->left : &parent->right;
    *from = child;
    return avl_fix(parent);
}

} // namespace

AVLNode *avl_fix(AVLNode *node) {
    while (true) {
        AVLNode **from = &node; // 若无父节点，旋转结果写回局部变量 node 作为新根
        AVLNode *parent = node->parent;
        if (parent) {
            from = (parent->left == node) ? &parent->left : &parent->right;
        }
        avl_update(node);
        const uint32_t l = avl_height(node->left);
        const uint32_t r = avl_height(node->right);
        if (l == r + 2) {
            *from = avl_fix_left(node);
        } else if (l + 2 == r) {
            *from = avl_fix_right(node);
        }
        if (!parent) {
            return *from;
        }
        node = parent;
    }
}

AVLNode *avl_del(AVLNode *node) {
    // 情况 1：最多只有 1 个子节点
    if (!node->left || !node->right) {
        return avl_del_easy(node);
    }
    // 情况 2：双子节点 —— 找到右子树最左节点（中序后继）顶替 node
    AVLNode *victim = node->right;
    while (victim->left) {
        victim = victim->left;
    }
    // 先摘除 victim 并恢复平衡（可能同时更新/旋转了 node）
    AVLNode *root = avl_del_easy(victim);
    // 用 victim 接管 node 的位置与元信息
    *victim = *node;
    if (victim->left) {
        victim->left->parent = victim;
    }
    if (victim->right) {
        victim->right->parent = victim;
    }
    // 修正父节点（或整棵树根）指向 victim
    AVLNode **from = &root;
    AVLNode *parent = node->parent;
    if (parent) {
        from = (parent->left == node) ? &parent->left : &parent->right;
    }
    *from = victim;
    return root;
}

AVLNode *avl_offset(AVLNode *node, int64_t offset) {
    if (!node) {
        return nullptr;
    }
    int64_t pos = 0; // 当前节点相对于起点的排名偏移
    while (offset != pos) {
        if (pos < offset && pos + static_cast<int64_t>(avl_cnt(node->right)) >= offset) {
            // 目标在右子树内
            node = node->right;
            pos += static_cast<int64_t>(avl_cnt(node->left)) + 1;
        } else if (pos > offset && pos - static_cast<int64_t>(avl_cnt(node->left)) <= offset) {
            // 目标在左子树内
            node = node->left;
            pos -= static_cast<int64_t>(avl_cnt(node->right)) + 1;
        } else {
            // 目标不在当前子树内，向上爬升至父节点
            AVLNode *parent = node->parent;
            if (!parent) {
                return nullptr; // 越界
            }
            if (parent->right == node) {
                pos -= static_cast<int64_t>(avl_cnt(node->left)) + 1;
            } else {
                pos += static_cast<int64_t>(avl_cnt(node->right)) + 1;
            }
            node = parent;
        }
    }
    return node;
}
