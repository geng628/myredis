// ============================================================================
// Ch.10 单元测试：侵入式 AVL 平衡二叉树与子树计数增强（src/ds/avl.cpp）
//
// 本测试仅验证公开接口与数学不变式（绝不依赖内部实现细节）：
//   1. 全树递归不变式：BST 有序性、parent 反向指针、精确 height、
//      平衡因子 |h(L) - h(R)| <= 1、精确子树节点数 cnt
//   2. 顺序插入 / 逆序插入 / 锯齿双旋 / 各类删除（0、1、2 子节点与删根）
//   3. 500 次随机增删压测 + 每步全树不变式校验
//   4. avl_offset 正负偏移、零偏移与越界返回 nullptr 全量校验
// ============================================================================

#include "common/common.hpp"
#include "ds/avl.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace {

constexpr const char *kHint =
    "提示：请先完成 src/ds/avl.cpp [Ch.10] 的手写实现，或检查旋转时的 parent/height/cnt 维护与 avl_offset 逻辑。";

struct TestFailure {
    std::string message;
};

void fail_test(const char *case_name, int line, const std::string &detail) {
    std::ostringstream oss;
    oss << "[FAIL] test_avl :: " << case_name << " (line " << line << ")\n"
        << "  原因: " << detail << "\n"
        << "  " << kHint;
    throw TestFailure{oss.str()};
}

#define CHECK_TRUE(case_name, cond, detail_expr)          \
    do {                                                  \
        if (!(cond)) {                                    \
            std::ostringstream _oss;                      \
            _oss << detail_expr;                          \
            fail_test((case_name), __LINE__, _oss.str()); \
        }                                                 \
    } while (0)

// 侵入式 AVL 宿主节点：业务值 val 与 AVLNode 同处一块内存，通过 container_of 互相定位
struct DataNode {
    AVLNode node;     // 侵入式树节点（parent/left/right/height/cnt）
    uint32_t val = 0; // 测试用排序键
};

// 编译期保证标准布局，确保 container_of 安全无警告
static_assert(std::is_standard_layout<DataNode>::value,
              "DataNode 必须满足标准布局以安全使用 container_of");

// 测试容器：管理存活节点所有权，删除时立即释放以便 ASan 捕获悬空指针访问，
// 测试失败提早退出时由析构函数统一清理避免产生泄漏噪音。
struct TreeContainer {
    AVLNode *root = nullptr;
    std::unordered_map<DataNode *, std::unique_ptr<DataNode>> alive;

    // 按标准 BST 路径挂载新叶子节点，再调用公开接口 avl_fix() 向上修复高度、计数与平衡性
    void insert(const char *case_name, uint32_t val) {
        auto ptr = std::make_unique<DataNode>();
        avl_init(&ptr->node);
        ptr->val = val;
        DataNode *raw = ptr.get();
        alive.emplace(raw, std::move(ptr));

        // 定位待挂载的空子指针槽位，记录父节点指针 cur
        AVLNode *cur = nullptr;
        AVLNode **from = &root;
        while (*from != nullptr) {
            cur = *from;
            uint32_t node_val = container_of(cur, DataNode, node)->val;
            from = (val < node_val) ? &cur->left : &cur->right;
        }
        *from = &raw->node;
        raw->node.parent = cur;

        // 交由待测的 avl_fix 维护平衡并返回新的树根（先做非空保护避免空 TODO 桩触发解引用崩溃）
        root = avl_fix(&raw->node);
        CHECK_TRUE(case_name, root != nullptr,
                   "插入 val=" << val << " 后 avl_fix 返回 nullptr（若尚未实现 avl_fix 会触发此错误）");
    }

    // 查找目标值对应的节点，调用公开接口 avl_del() 摘除并立即释放宿主内存
    bool erase(const char *case_name, uint32_t val) {
        AVLNode *cur = root;
        while (cur != nullptr) {
            uint32_t node_val = container_of(cur, DataNode, node)->val;
            if (val == node_val) {
                break;
            }
            cur = (val < node_val) ? cur->left : cur->right;
        }
        if (cur == nullptr) {
            return false;
        }

        const size_t remaining_after = alive.size() - 1;
        root = avl_del(cur);
        // 区分删空整棵树与仍有剩余节点两种期望，防止空桩返回 nullptr 时被误放行
        if (remaining_after == 0) {
            CHECK_TRUE(case_name, root == nullptr,
                       "删除最后一个节点后 avl_del 预期返回 nullptr");
        } else {
            CHECK_TRUE(case_name, root != nullptr,
                       "树中仍有 " << remaining_after << " 个节点，但 avl_del 返回了 nullptr");
        }

        // 立即释放被删除节点，若 avl_del 遗留悬空指针则由 ASan 第一时间捕获
        DataNode *victim = container_of(cur, DataNode, node);
        alive.erase(victim);
        return true;
    }
};

// 递归自底向上统计的真实子树高度与节点总数，用于与节点自身缓存的 height / cnt 交叉校验
struct SubtreeStats {
    uint32_t height = 0;
    uint32_t cnt = 0;
};

// 核心递归不变式校验器：对整棵树每个节点一次性验证 5 大数学不变式：
//   1. 递归深度上限保护（depth <= 128），防止旋转指针出错成环导致栈溢出 SIGSEGV
//   2. 反向父指针严格准确（node->parent == expected_parent，根节点为 nullptr）
//   3. 高度精确维护（avl_height(node) == 1 + max(hL, hR)）
//   4. 子树计数精确维护（avl_cnt(node) == 1 + cntL + cntR）
//   5. AVL 平衡因子合法（|hL - hR| <= 1）
// 同时按中序遍历收集有序值序列与节点指针数组，供上层检验 BST 有序性与 avl_offset。
SubtreeStats verify_node_recursive(const char *case_name,
                                   AVLNode *node,
                                   AVLNode *expected_parent,
                                   int depth,
                                   std::vector<uint32_t> &inorder_vals,
                                   std::vector<AVLNode *> &inorder_nodes) {
    if (node == nullptr) {
        return {0, 0};
    }
    // 防止错误旋转形成环路导致栈溢出
    CHECK_TRUE(case_name, depth <= 128,
               "树递归深度超过 128，疑似旋转破坏指针形成环路或严重失衡");

    CHECK_TRUE(case_name, node->parent == expected_parent,
               "节点 val=" << container_of(node, DataNode, node)->val
                           << " 的 parent 指针不匹配");

    SubtreeStats left = verify_node_recursive(
        case_name, node->left, node, depth + 1, inorder_vals, inorder_nodes);

    uint32_t cur_val = container_of(node, DataNode, node)->val;
    inorder_vals.push_back(cur_val);
    inorder_nodes.push_back(node);

    SubtreeStats right = verify_node_recursive(
        case_name, node->right, node, depth + 1, inorder_vals, inorder_nodes);

    uint32_t expected_height = 1 + std::max(left.height, right.height);
    uint32_t expected_cnt = 1 + left.cnt + right.cnt;

    CHECK_TRUE(case_name, avl_height(node) == expected_height,
               "节点 val=" << cur_val << " 的 height 不准确，预期 "
                           << expected_height << "，实际 " << avl_height(node));
    CHECK_TRUE(case_name, avl_cnt(node) == expected_cnt,
               "节点 val=" << cur_val << " 的 cnt 不准确，预期 "
                           << expected_cnt << "，实际 " << avl_cnt(node));

    int diff = static_cast<int>(left.height) - static_cast<int>(right.height);
    CHECK_TRUE(case_name, diff >= -1 && diff <= 1,
               "节点 val=" << cur_val << " 破坏 AVL 平衡性，左高=" << left.height
                           << "，右高=" << right.height);

    return {expected_height, expected_cnt};
}

// 整树核验入口：结合递归结构校验与中序序列对比 std::multiset 参考模型，验证 BST 有序性
void verify_tree(const char *case_name,
                 AVLNode *root,
                 const std::multiset<uint32_t> &ref,
                 std::vector<AVLNode *> *out_inorder = nullptr) {
    std::vector<uint32_t> inorder_vals;
    std::vector<AVLNode *> inorder_nodes;
    inorder_vals.reserve(ref.size());
    inorder_nodes.reserve(ref.size());

    SubtreeStats total = verify_node_recursive(
        case_name, root, nullptr, 0, inorder_vals, inorder_nodes);

    CHECK_TRUE(case_name, total.cnt == ref.size(),
               "整树节点数不匹配，预期 " << ref.size() << "，实际 " << total.cnt);

    std::vector<uint32_t> expected_vals(ref.begin(), ref.end());
    CHECK_TRUE(case_name, inorder_vals == expected_vals,
               "BST 中序遍历序列与参考有序集合不一致");

    if (out_inorder != nullptr) {
        *out_inorder = std::move(inorder_nodes);
    }
}

// 按排名偏移校验器：利用中序有序节点数组 inorder[0..N-1] 验证 avl_offset 的正确性。
//   - offset == 0 必须返回当前节点自身
//   - 左右越界偏移（-i-1 与 N-i）必须返回 nullptr
//   - 小树（N <= 80）对所有 (i, j) 组合做全量 O(N^2) 校验；大树对每个节点抽验首/前驱/后继/中位/尾/跨树跳
void verify_offsets(const char *case_name, const std::vector<AVLNode *> &inorder) {
    const int64_t n = static_cast<int64_t>(inorder.size());
    if (n == 0) {
        return;
    }

    // 小树全量 O(N^2) 校验；较大树对每个起点校验关键偏移（首、尾、步进、越界）
    const bool full_matrix = (n <= 80);
    for (int64_t i = 0; i < n; ++i) {
        AVLNode *start = inorder[static_cast<size_t>(i)];

        // offset = 0 应返回自身
        CHECK_TRUE(case_name, avl_offset(start, 0) == start,
                   "avl_offset(node[" << i << "], 0) 未返回自身");

        // 左右越界应返回 nullptr
        CHECK_TRUE(case_name, avl_offset(start, -i - 1) == nullptr,
                   "avl_offset 左越界（i=" << i << ", offset=" << (-i - 1)
                                           << "）预期返回 nullptr");
        CHECK_TRUE(case_name, avl_offset(start, n - i) == nullptr,
                   "avl_offset 右越界（i=" << i << ", offset=" << (n - i)
                                           << "）预期返回 nullptr");

        if (full_matrix) {
            for (int64_t j = 0; j < n; ++j) {
                int64_t delta = j - i;
                AVLNode *got = avl_offset(start, delta);
                CHECK_TRUE(case_name, got == inorder[static_cast<size_t>(j)],
                           "avl_offset(index=" << i << ", delta=" << delta
                                               << ") 未命中目标排名 index=" << j);
            }
        } else {
            const int64_t targets[] = {0, i > 0 ? i - 1 : 0, i + 1 < n ? i + 1 : n - 1,
                                       n / 2, n - 1, (i * 37) % n};
            for (int64_t j : targets) {
                int64_t delta = j - i;
                AVLNode *got = avl_offset(start, delta);
                CHECK_TRUE(case_name, got == inorder[static_cast<size_t>(j)],
                           "avl_offset(index=" << i << ", delta=" << delta
                                               << ") 未命中目标排名 index=" << j);
            }
        }
    }
}

// 用例 1：最小构造序列定向覆盖单节点及 LL / RR / LR / RL 四种失衡旋转，并循环删除根节点验证 2 子节点后继替换
void test_single_and_basic_rotations() {
    const char *kCase = "单节点与四种基础旋转（LL/RR/LR/RL）";
    // 测试触发 LL、RR、LR、RL 的小序列
    const std::vector<std::vector<uint32_t>> patterns = {
        {10},
        {10, 20, 30},        // RR
        {30, 20, 10},        // LL
        {30, 10, 20},        // LR
        {10, 30, 20},        // RL
        {50, 20, 70, 10, 30, 60, 80, 25, 35}
    };

    for (const auto &seq : patterns) {
        TreeContainer tc;
        std::multiset<uint32_t> ref;
        for (uint32_t v : seq) {
            tc.insert(kCase, v);
            ref.insert(v);
            std::vector<AVLNode *> inorder;
            verify_tree(kCase, tc.root, ref, &inorder);
            verify_offsets(kCase, inorder);
        }
        // 删除根节点直到删空（重点覆盖 2 子节点删除）
        while (tc.root != nullptr) {
            uint32_t root_val = container_of(tc.root, DataNode, node)->val;
            CHECK_TRUE(kCase, tc.erase(kCase, root_val),
                       "删除当前根节点 val=" << root_val << " 失败");
            auto it = ref.find(root_val);
            ref.erase(it);
            std::vector<AVLNode *> inorder;
            verify_tree(kCase, tc.root, ref, &inorder);
            verify_offsets(kCase, inorder);
        }
    }
    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 2：纯递增（持续触发左旋）与纯递减（持续触发右旋）序列插入与删除，每步校验全树不变式与全量排名偏移
void test_ascending_and_descending() {
    const char *kCase = "顺序插入与逆序插入及全量偏移校验";
    constexpr uint32_t kN = 75;

    // 1. 顺序插入 1..75 + 全量偏移 + 顺序删除
    {
        TreeContainer tc;
        std::multiset<uint32_t> ref;
        for (uint32_t i = 1; i <= kN; ++i) {
            tc.insert(kCase, i);
            ref.insert(i);
            verify_tree(kCase, tc.root, ref);
        }
        std::vector<AVLNode *> inorder;
        verify_tree(kCase, tc.root, ref, &inorder);
        verify_offsets(kCase, inorder);

        for (uint32_t i = 1; i <= kN; ++i) {
            CHECK_TRUE(kCase, tc.erase(kCase, i), "顺序删除 val=" << i << " 失败");
            ref.erase(ref.find(i));
            verify_tree(kCase, tc.root, ref);
        }
    }

    // 2. 逆序插入 75..1 + 全量偏移 + 逆序删除
    {
        TreeContainer tc;
        std::multiset<uint32_t> ref;
        for (uint32_t i = kN; i >= 1; --i) {
            tc.insert(kCase, i);
            ref.insert(i);
            verify_tree(kCase, tc.root, ref);
        }
        std::vector<AVLNode *> inorder;
        verify_tree(kCase, tc.root, ref, &inorder);
        verify_offsets(kCase, inorder);

        for (uint32_t i = kN; i >= 1; --i) {
            CHECK_TRUE(kCase, tc.erase(kCase, i), "逆序删除 val=" << i << " 失败");
            ref.erase(ref.find(i));
            verify_tree(kCase, tc.root, ref);
        }
    }

    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 3：固定种子 500 步随机增删压测，每步校验全树不变式，定期抽验 avl_offset，最后完全删空收尾
void test_random_stress_500() {
    const char *kCase = "500 次随机增删压测与 avl_offset 校验";
    TreeContainer tc;
    std::multiset<uint32_t> ref;
    std::mt19937 rng(20240501u);
    std::uniform_int_distribution<uint32_t> val_dist(0, 149);

    for (int step = 1; step <= 500; ++step) {
        uint32_t v = val_dist(rng);
        auto it = ref.find(v);
        if (it == ref.end()) {
            tc.insert(kCase, v);
            ref.insert(v);
        } else {
            CHECK_TRUE(kCase, tc.erase(kCase, v),
                       "第 " << step << " 步删除已存在值 val=" << v << " 失败");
            ref.erase(it);
        }

        std::vector<AVLNode *> inorder;
        verify_tree(kCase, tc.root, ref, &inorder);
        if (step % 25 == 0 || step == 500) {
            verify_offsets(kCase, inorder);
        }
    }

    // 最终全部删空并每步检查
    while (!ref.empty()) {
        uint32_t v = *ref.begin();
        CHECK_TRUE(kCase, tc.erase(kCase, v), "收尾删除 val=" << v << " 失败");
        ref.erase(ref.begin());
        verify_tree(kCase, tc.root, ref);
    }

    std::cout << "[PASS] " << kCase << "\n";
}

}  // namespace

int main() {
    std::cout << "=== 运行单元测试：test_avl (Ch.10 侵入式 AVL 树) ===\n";
    try {
        test_single_and_basic_rotations();
        test_ascending_and_descending();
        test_random_stress_500();
    } catch (const TestFailure &ex) {
        std::cerr << ex.message << "\n";
        return 1;
    }
    std::cout << "=== test_avl 全部通过！ ===\n";
    return 0;
}
