// ============================================================================
// Ch.11 单元测试：有序集合 ZSet = AVL 树 + HMap 双索引（src/ds/zset.cpp）
//
// 本测试仅通过公开 API 校验黑盒行为与顺序一致性：
//   1. 空集合边界与安全清理
//   2. zset_insert 新增 / 更新分数 / zset_lookup / zset_delete
//   3. 同分按 name 字典序与不同长度前缀排序
//   4. zset_seekge 与 znode_offset 正负偏移及越界校验
//   5. 200 成员对照 std::set 差分随机增删改查压测
// ============================================================================

#include "common/common.hpp"
#include "ds/zset.hpp"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr const char *kHint =
    "提示：请先完成 src/ds/zset.cpp [Ch.11]（并确保 Ch.8 哈希表与 Ch.10 AVL 树已通过单测）。";

struct TestFailure {
    std::string message;
};

void fail_test(const char *case_name, int line, const std::string &detail) {
    std::ostringstream oss;
    oss << "[FAIL] test_zset :: " << case_name << " (line " << line << ")\n"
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

// RAII 守护：测试正常结束或断言失败抛异常时自动调用 zset_clear，避免 ASan 报告误导性泄漏
struct ZSetGuard {
    ZSet zset;
    ~ZSetGuard() { zset_clear(&zset); }
};

// 安全提取 ZNode 成员名：柔性数组 name[1] 并非以 '\0' 结尾，必须严格按 node->len 构造 std::string
std::string node_name(const ZNode *node) {
    return std::string(node->name, node->len);
}

// 浮点数分数近似相等比较（容忍双精度浮点表示误差）
bool score_equal(double a, double b) {
    return std::fabs(a - b) <= 1e-12;
}

// 参考模型条目：std::pair 默认先按 score 升序、同分再按 name 字典序比较，与 ZSet 排序规则完全一致
using RefEntry = std::pair<double, std::string>;

// 全集顺序校验器：从极小哨兵 (-1e18, "") 发起 zset_seekge 并持续 znode_offset(cur, +1) 遍历，
// 逐项核对成员数量、分数与名字顺序是否与参考 std::set 100% 一致（内置步数上限防止指针成环死循环）。
void verify_full_order(const char *case_name,
                       ZSet &zset,
                       const std::set<RefEntry> &ref) {
    ZNode *cur = zset_seekge(&zset, -1e18, "", 0);
    if (ref.empty()) {
        CHECK_TRUE(case_name, cur == nullptr,
                   "空 ZSet 上 zset_seekge(-1e18, \"\") 预期返回 nullptr");
        return;
    }
    CHECK_TRUE(case_name, cur != nullptr,
               "非空 ZSet（预期 " << ref.size() << " 成员）上 zset_seekge 返回 nullptr");

    std::vector<RefEntry> actual;
    actual.reserve(ref.size());
    const size_t max_steps = ref.size() + 16;
    size_t steps = 0;
    while (cur != nullptr) {
        CHECK_TRUE(case_name, steps < max_steps,
                   "通过 znode_offset(cur, 1) 遍历步数超过上限，疑似形成环路");
        actual.emplace_back(cur->score, node_name(cur));
        cur = znode_offset(cur, 1);
        ++steps;
    }

    CHECK_TRUE(case_name, actual.size() == ref.size(),
               "ZSet 顺序遍历成员数不匹配，预期 " << ref.size()
                                                  << "，实际 " << actual.size());

    size_t idx = 0;
    for (const auto &expected : ref) {
        const auto &got = actual[idx];
        CHECK_TRUE(case_name,
                   score_equal(got.first, expected.first) && got.second == expected.second,
                   "第 " << idx << " 个有序成员不匹配：预期 (" << expected.first
                         << ", \"" << expected.second << "\")，实际 ("
                         << got.first << ", \"" << got.second << "\")");
        ++idx;
    }
}

// 用例 1：验证空 ZSet 上 lookup / seekge 返回 nullptr 且 zset_clear 安全
void test_empty_zset() {
    const char *kCase = "空 ZSet 边界";
    ZSetGuard guard;

    CHECK_TRUE(kCase, zset_lookup(&guard.zset, "abc", 3) == nullptr,
               "空 ZSet 上 zset_lookup 预期返回 nullptr");
    CHECK_TRUE(kCase, zset_seekge(&guard.zset, 0.0, "", 0) == nullptr,
               "空 ZSet 上 zset_seekge 预期返回 nullptr");
    zset_clear(&guard.zset);
    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 2：验证首次插入返回 true、同名更新分数返回 false、删除后查无此项及删后重新插入返回 true
void test_basic_insert_update_delete() {
    const char *kCase = "基础插入、分数更新与删除";
    ZSetGuard guard;

    // 1. 新增成员返回 true
    CHECK_TRUE(kCase, zset_insert(&guard.zset, "alice", 5, 10.5),
               "首次插入 alice 预期返回 true");
    CHECK_TRUE(kCase, zset_insert(&guard.zset, "bob", 3, 20.0),
               "首次插入 bob 预期返回 true");

    ZNode *alice = zset_lookup(&guard.zset, "alice", 5);
    CHECK_TRUE(kCase, alice != nullptr, "zset_lookup(\"alice\") 返回 nullptr");
    CHECK_TRUE(kCase, score_equal(alice->score, 10.5) && node_name(alice) == "alice",
               "查找到的 alice 数据不正确");

    // 2. 更新已有成员分数应返回 false，且不产生重复条目
    CHECK_TRUE(kCase, !zset_insert(&guard.zset, "alice", 5, 35.25),
               "更新已有成员 alice 分数预期返回 false");
    alice = zset_lookup(&guard.zset, "alice", 5);
    CHECK_TRUE(kCase, alice != nullptr, "更新分数后查找 alice 返回 nullptr");
    CHECK_TRUE(kCase, score_equal(alice->score, 35.25),
               "更新后 alice 分数预期 35.25，实际 " << alice->score);

    std::set<RefEntry> ref = {{20.0, "bob"}, {35.25, "alice"}};
    verify_full_order(kCase, guard.zset, ref);

    // 3. 删除成员
    zset_delete(&guard.zset, alice);
    CHECK_TRUE(kCase, zset_lookup(&guard.zset, "alice", 5) == nullptr,
               "zset_delete 后仍能查到 alice");
    ref.erase({35.25, "alice"});
    verify_full_order(kCase, guard.zset, ref);

    // 4. 删除后重新插入应返回 true
    CHECK_TRUE(kCase, zset_insert(&guard.zset, "alice", 5, 5.0),
               "删除后重新插入 alice 预期返回 true");
    ref.insert({5.0, "alice"});
    verify_full_order(kCase, guard.zset, ref);

    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 3：验证同分按 name 字典序与不同长度前缀比较（a < a1 < aa < ab < b），以及 seekge 与正负 offset 边界
void test_tie_breaking_and_seekge_offset() {
    const char *kCase = "同分字典序、前缀比较、zset_seekge 与 znode_offset";
    ZSetGuard guard;
    std::set<RefEntry> ref;

    // 刻意制造同分 + 不同长度前缀（a < a1 < aa < ab < b）
    const std::vector<RefEntry> items = {
        {10.0, "b"},
        {10.0, "aa"},
        {10.0, "a"},
        {10.0, "ab"},
        {10.0, "a1"},
        {5.0, "z"},
        {15.0, "m"},
    };
    for (const auto &it : items) {
        CHECK_TRUE(kCase, zset_insert(&guard.zset, it.second.data(), it.second.size(), it.first),
                   "插入成员 (" << it.first << ", \"" << it.second << "\") 失败");
        ref.insert(it);
    }

    verify_full_order(kCase, guard.zset, ref);

    // 精确命中 seekge
    ZNode *hit = zset_seekge(&guard.zset, 10.0, "aa", 2);
    CHECK_TRUE(kCase, hit != nullptr, "zset_seekge(10.0, \"aa\") 返回 nullptr");
    CHECK_TRUE(kCase, score_equal(hit->score, 10.0) && node_name(hit) == "aa",
               "zset_seekge(10.0, \"aa\") 命中错误，实际 (" << hit->score << ", \""
                                                            << node_name(hit) << "\")");

    // 区间间隙命中：落在 (10.0, "a1") 与 (10.0, "aa") 之间，应命中 (10.0, "aa")
    ZNode *gap = zset_seekge(&guard.zset, 10.0, "a2", 2);
    CHECK_TRUE(kCase, gap != nullptr, "zset_seekge(10.0, \"a2\") 返回 nullptr");
    CHECK_TRUE(kCase, score_equal(gap->score, 10.0) && node_name(gap) == "aa",
               "zset_seekge(10.0, \"a2\") 预期命中 (10.0, \"aa\")，实际 ("
                   << gap->score << ", \"" << node_name(gap) << "\")");

    // 大于全部元素返回 nullptr
    CHECK_TRUE(kCase, zset_seekge(&guard.zset, 15.0, "n", 1) == nullptr,
               "超出最大元素的 zset_seekge 预期返回 nullptr");

    // 正负偏移验证：从 (10.0, "aa")（排名 3）向前/向后移动
    ZNode *prev2 = znode_offset(hit, -2);
    CHECK_TRUE(kCase, prev2 != nullptr && node_name(prev2) == "a" && score_equal(prev2->score, 10.0),
               "znode_offset(aa, -2) 预期命中 (10.0, \"a\")");

    ZNode *next3 = znode_offset(hit, 3);
    CHECK_TRUE(kCase, next3 != nullptr && node_name(next3) == "m" && score_equal(next3->score, 15.0),
               "znode_offset(aa, +3) 预期命中 (15.0, \"m\")");

    CHECK_TRUE(kCase, znode_offset(hit, -4) == nullptr, "znode_offset 左越界预期返回 nullptr");
    CHECK_TRUE(kCase, znode_offset(hit, 4) == nullptr, "znode_offset 右越界预期返回 nullptr");

    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 4：200 成员铺底 + 400 步随机增删改，与 std::set/unordered_map 做全量顺序、lower_bound 及偏移差分比对
void test_diff_200_members_against_std_set() {
    const char *kCase = "200 成员对照 std::set 差分随机压测";
    ZSetGuard guard;
    std::unordered_map<std::string, double> by_name;
    std::set<RefEntry> ref;

    std::mt19937 rng(20241111u);
    std::uniform_int_distribution<int> id_dist(0, 239);
    std::uniform_int_distribution<int> op_dist(0, 99);
    std::uniform_int_distribution<int> score_bucket(-20, 20);

    auto make_name = [](int id) {
        return "member_" + std::to_string(id);
    };

    // 先铺底 200 个成员（包含大量同分成员）
    for (int i = 0; i < 200; ++i) {
        std::string name = make_name(i);
        double score = static_cast<double>(score_bucket(rng)) * 0.5;
        bool added = zset_insert(&guard.zset, name.data(), name.size(), score);
        CHECK_TRUE(kCase, added, "铺底插入新成员 " << name << " 预期返回 true");
        by_name[name] = score;
        ref.insert({score, name});
    }
    verify_full_order(kCase, guard.zset, ref);

    // 400 步随机插入/更新/删除/查询差分校验
    for (int step = 1; step <= 400; ++step) {
        int id = id_dist(rng);
        std::string name = make_name(id);
        int op = op_dist(rng);

        if (op < 65) {
            // 插入或更新分数
            double new_score = static_cast<double>(score_bucket(rng)) * 0.5;
            bool expected_added = (by_name.find(name) == by_name.end());
            bool actual_added = zset_insert(&guard.zset, name.data(), name.size(), new_score);
            CHECK_TRUE(kCase, actual_added == expected_added,
                       "第 " << step << " 步 zset_insert(" << name << ") 返回值不匹配，预期 "
                             << expected_added << "，实际 " << actual_added);

            if (!expected_added) {
                ref.erase({by_name[name], name});
            }
            by_name[name] = new_score;
            ref.insert({new_score, name});
        } else {
            // 删除
            ZNode *found = zset_lookup(&guard.zset, name.data(), name.size());
            auto it = by_name.find(name);
            if (it == by_name.end()) {
                CHECK_TRUE(kCase, found == nullptr,
                           "第 " << step << " 步查找不存在成员 " << name << " 却返回非空");
            } else {
                CHECK_TRUE(kCase, found != nullptr,
                           "第 " << step << " 步查找存活成员 " << name << " 返回 nullptr");
                CHECK_TRUE(kCase, score_equal(found->score, it->second),
                           "第 " << step << " 步成员 " << name << " 分数不匹配");
                zset_delete(&guard.zset, found);
                ref.erase({it->second, name});
                by_name.erase(it);
            }
        }

        // 每 40 步做一次全量顺序、随机 seekge 与 offset 差分验证
        if (step % 40 == 0 || step == 400) {
            verify_full_order(kCase, guard.zset, ref);
            std::vector<RefEntry> vec(ref.begin(), ref.end());

            // 抽查 10 次随机 seekge 与 offset
            for (int q = 0; q < 10; ++q) {
                double qscore = static_cast<double>(score_bucket(rng)) * 0.5;
                std::string qname = make_name(id_dist(rng));
                auto ref_it = ref.lower_bound({qscore, qname});
                ZNode *got = zset_seekge(&guard.zset, qscore, qname.data(), qname.size());

                if (ref_it == ref.end()) {
                    CHECK_TRUE(kCase, got == nullptr,
                               "随机 seekge(" << qscore << ", " << qname << ") 预期 nullptr");
                } else {
                    CHECK_TRUE(kCase, got != nullptr,
                               "随机 seekge(" << qscore << ", " << qname << ") 返回 nullptr");
                    CHECK_TRUE(kCase,
                               score_equal(got->score, ref_it->first) &&
                                   node_name(got) == ref_it->second,
                               "随机 seekge 命中不匹配");

                    // 以命中点为基准验证正负 offset
                    int64_t pos = static_cast<int64_t>(std::distance(ref.begin(), ref_it));
                    const int64_t deltas[] = {-5, -1, 0, 1, 7};
                    for (int64_t d : deltas) {
                        int64_t target = pos + d;
                        ZNode *shifted = znode_offset(got, d);
                        if (target < 0 || target >= static_cast<int64_t>(vec.size())) {
                            CHECK_TRUE(kCase, shifted == nullptr,
                                       "znode_offset 越界预期返回 nullptr");
                        } else {
                            CHECK_TRUE(kCase, shifted != nullptr,
                                       "znode_offset 合法偏移返回 nullptr");
                            const auto &exp = vec[static_cast<size_t>(target)];
                            CHECK_TRUE(kCase,
                                       score_equal(shifted->score, exp.first) &&
                                           node_name(shifted) == exp.second,
                                       "znode_offset 偏移目标不匹配");
                        }
                    }
                }
            }
        }
    }

    // 显式测试 zset_clear
    zset_clear(&guard.zset);
    CHECK_TRUE(kCase, zset_seekge(&guard.zset, -1e18, "", 0) == nullptr,
               "zset_clear 后仍可 seekge 到残留元素");
    if (!by_name.empty()) {
        const std::string &any_name = by_name.begin()->first;
        CHECK_TRUE(kCase, zset_lookup(&guard.zset, any_name.data(), any_name.size()) == nullptr,
                   "zset_clear 后仍可查到旧成员 " << any_name);
    }

    std::cout << "[PASS] " << kCase << "\n";
}

}  // namespace

int main() {
    std::cout << "=== 运行单元测试：test_zset (Ch.11 有序集合 ZSet) ===\n";
    try {
        test_empty_zset();
        test_basic_insert_update_delete();
        test_tie_breaking_and_seekge_offset();
        test_diff_200_members_against_std_set();
    } catch (const TestFailure &ex) {
        std::cerr << ex.message << "\n";
        return 1;
    }
    std::cout << "=== test_zset 全部通过！ ===\n";
    return 0;
}
