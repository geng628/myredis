// ============================================================================
// Ch.13 单元测试：侵入式索引回写最小堆（src/ds/heap.cpp）
//
// 本测试仅验证公开接口与堆不变式：
//   1. 严格最小堆性质：任意非根节点满足 heap[(i - 1) / 2].val <= heap[i].val
//   2. 反向引用严格同步：任意位置 i 满足 *heap[i].ref == i
//   3. heap_upsert 插入、原地改小（上浮）、原地改大（下沉）
//   4. heap_update 直接调整与 heap_delete 任意位置删除（堆顶/堆中/堆尾）
//   5. 500 轮随机增删改压测，对照 std::multiset 校验堆顶最小值与完整不变式
// ============================================================================

#include "ds/heap.hpp"

#include <cstdint>
#include <deque>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr const char *kHint =
    "提示：请先完成 src/ds/heap.cpp [Ch.13] 的手写实现，并确保每次交换/移动元素时同步回写 *a[pos].ref = pos。";

struct TestFailure {
    std::string message;
};

void fail_test(const char *case_name, int line, const std::string &detail) {
    std::ostringstream oss;
    oss << "[FAIL] test_heap :: " << case_name << " (line " << line << ")\n"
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

// 模拟真实业务中的定时宿主对象（对应 KVStore 中的 Entry）：
// 宿主保存自身在最小堆数组中的当前下标 heap_idx，供 O(log N) 原地更新 TTL 或主动删除。
struct TimerEntry {
    uint64_t val = 0;                          // 过期时间戳（排序键）
    size_t heap_idx = static_cast<size_t>(-1); // 反向索引：-1 表示当前不在堆中
    bool active = false;                       // 测试参考标记：该宿主当前是否应存活于堆内
};

// 核心堆不变式校验器：在每次增删改后全面验证 4 重性质：
//   1. 堆元素个数与参考多重集 ref_vals 严格一致
//   2. 反向索引严格同步：对任意槽位 i，heap[i].ref 非空且 *heap[i].ref == i
//   3. 最小堆父子序：对任意 i > 0，heap[(i - 1) / 2].val <= heap[i].val
//   4. 堆顶为全局最小值，且每个存活宿主记录的 heap_idx 双向精确对应堆数组中的自身槽位
void verify_heap(const char *case_name,
                 const std::vector<HeapItem> &heap,
                 const std::deque<TimerEntry> &entries,
                 const std::multiset<uint64_t> &ref_vals) {
    CHECK_TRUE(case_name, heap.size() == ref_vals.size(),
               "堆大小不匹配，预期 " << ref_vals.size() << "，实际 " << heap.size());

    for (size_t i = 0; i < heap.size(); ++i) {
        CHECK_TRUE(case_name, heap[i].ref != nullptr,
                   "位置 i=" << i << " 的 HeapItem.ref 为空指针");
        CHECK_TRUE(case_name, *heap[i].ref == i,
                   "索引回写不同步：heap[" << i << "] 对应的 *ref=" << *heap[i].ref
                                           << "，预期为 " << i);
        if (i > 0) {
            size_t parent = (i - 1) / 2;
            CHECK_TRUE(case_name, heap[parent].val <= heap[i].val,
                       "破坏最小堆性质：parent(" << parent << ").val=" << heap[parent].val
                                                 << " > child(" << i << ").val=" << heap[i].val);
        }
    }

    if (!heap.empty()) {
        CHECK_TRUE(case_name, heap[0].val == *ref_vals.begin(),
                   "堆顶元素不是全局最小值，预期 " << *ref_vals.begin()
                                                   << "，实际 " << heap[0].val);
    }

    // 反向校验所有存活宿主的 heap_idx 都指向自身且值一致
    size_t active_count = 0;
    for (const auto &entry : entries) {
        if (!entry.active) {
            continue;
        }
        ++active_count;
        CHECK_TRUE(case_name, entry.heap_idx < heap.size(),
                   "存活宿主的 heap_idx=" << entry.heap_idx
                                          << " 越界（堆大小 " << heap.size() << "）");
        const HeapItem &item = heap[entry.heap_idx];
        CHECK_TRUE(case_name, item.ref == &entry.heap_idx,
                   "heap[" << entry.heap_idx << "].ref 未指向对应宿主");
        CHECK_TRUE(case_name, item.val == entry.val,
                   "heap[" << entry.heap_idx << "].val=" << item.val
                           << " 与宿主记录值 " << entry.val << " 不一致");
    }
    CHECK_TRUE(case_name, active_count == heap.size(),
               "存活宿主数量与堆大小不一致");
}

// 用例 1：依次测试乱序插入、heap_upsert 原地改小（上浮到顶）/改大（下沉）、直接调用 heap_update 及堆顶/中/尾删除
void test_basic_upsert_update_delete() {
    const char *kCase = "基础插入、原地改小/改大、heap_update 与删除";
    std::vector<HeapItem> heap;
    // 使用 std::deque 保证 push_back 不会令已有元素的 &heap_idx 指针失效
    std::deque<TimerEntry> entries;
    std::multiset<uint64_t> ref_vals;

    // 1. 依次插入乱序值
    const uint64_t init_vals[] = {50, 20, 80, 10, 30, 70, 5, 40};
    for (uint64_t v : init_vals) {
        entries.push_back(TimerEntry{v, static_cast<size_t>(-1), true});
        TimerEntry &e = entries.back();
        heap_upsert(heap, e.heap_idx, HeapItem{e.val, &e.heap_idx});
        ref_vals.insert(v);
        verify_heap(kCase, heap, entries, ref_vals);
    }

    // 2. 原地改小（80 -> 1，应上浮至堆顶）
    {
        TimerEntry &e = entries[2];
        ref_vals.erase(ref_vals.find(e.val));
        e.val = 1;
        heap_upsert(heap, e.heap_idx, HeapItem{e.val, &e.heap_idx});
        ref_vals.insert(e.val);
        verify_heap(kCase, heap, entries, ref_vals);
        CHECK_TRUE(kCase, e.heap_idx == 0,
                   "将元素改小为全局最小值 1 后预期位于堆顶 0，实际位于 " << e.heap_idx);
    }

    // 3. 原地改大（1 -> 999，应下沉至叶子区域）
    {
        TimerEntry &e = entries[2];
        ref_vals.erase(ref_vals.find(e.val));
        e.val = 999;
        heap_upsert(heap, e.heap_idx, HeapItem{e.val, &e.heap_idx});
        ref_vals.insert(e.val);
        verify_heap(kCase, heap, entries, ref_vals);
    }

    // 4. 直接调用 heap_update 验证改小与改大
    {
        TimerEntry &e = entries[0];  // 原值 50
        ref_vals.erase(ref_vals.find(e.val));
        e.val = 2;
        heap[e.heap_idx].val = e.val;
        heap_update(heap.data(), e.heap_idx, heap.size());
        ref_vals.insert(e.val);
        verify_heap(kCase, heap, entries, ref_vals);
        CHECK_TRUE(kCase, e.heap_idx == 0,
                   "直接调用 heap_update 改小为全局最小后预期位于堆顶 0，实际位于 " << e.heap_idx);

        ref_vals.erase(ref_vals.find(e.val));
        e.val = 600;
        heap[e.heap_idx].val = e.val;
        heap_update(heap.data(), e.heap_idx, heap.size());
        ref_vals.insert(e.val);
        verify_heap(kCase, heap, entries, ref_vals);
    }

    // 5. 分别删除堆顶、堆中、堆尾，再删空全部元素
    while (!heap.empty()) {
        size_t pos = 0;
        if (heap.size() >= 3) {
            pos = heap.size() / 2;  // 堆中
        } else if (heap.size() == 2) {
            pos = heap.size() - 1;  // 堆尾
        }
        // 反查该位置对应的宿主
        TimerEntry *victim = nullptr;
        for (auto &e : entries) {
            if (e.active && e.heap_idx == pos) {
                victim = &e;
                break;
            }
        }
        CHECK_TRUE(kCase, victim != nullptr, "未能找到堆中 pos=" << pos << " 对应的宿主");

        heap_delete(heap, pos);
        ref_vals.erase(ref_vals.find(victim->val));
        victim->active = false;
        victim->heap_idx = static_cast<size_t>(-1);
        verify_heap(kCase, heap, entries, ref_vals);
    }

    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 2：500 轮随机插入/更新/删除压测，每步校验最小堆性质与 *ref == index，最后连续弹顶验证单调非递减
void test_random_stress_500() {
    const char *kCase = "500 轮随机增删改与索引回写同步压测";
    std::vector<HeapItem> heap;
    std::deque<TimerEntry> entries;
    std::vector<size_t> active_indices;
    std::multiset<uint64_t> ref_vals;

    std::mt19937_64 rng(20241313ULL);
    std::uniform_int_distribution<uint64_t> val_dist(0, 10000);
    std::uniform_int_distribution<int> op_dist(0, 99);

    for (int step = 1; step <= 500; ++step) {
        int op = op_dist(rng);
        if (active_indices.empty() || op < 45) {
            // 新增
            uint64_t v = val_dist(rng);
            entries.push_back(TimerEntry{v, static_cast<size_t>(-1), true});
            size_t idx = entries.size() - 1;
            active_indices.push_back(idx);
            heap_upsert(heap, entries[idx].heap_idx, HeapItem{v, &entries[idx].heap_idx});
            ref_vals.insert(v);
        } else if (op < 75) {
            // 随机更新已有元素（可能变小或变大）
            size_t pick = static_cast<size_t>(rng() % active_indices.size());
            TimerEntry &e = entries[active_indices[pick]];
            uint64_t new_v = val_dist(rng);
            ref_vals.erase(ref_vals.find(e.val));
            e.val = new_v;
            heap_upsert(heap, e.heap_idx, HeapItem{new_v, &e.heap_idx});
            ref_vals.insert(new_v);
        } else {
            // 随机删除（堆顶、堆尾或任意中间元素）
            size_t pick = static_cast<size_t>(rng() % active_indices.size());
            TimerEntry &e = entries[active_indices[pick]];
            heap_delete(heap, e.heap_idx);
            ref_vals.erase(ref_vals.find(e.val));
            e.active = false;
            e.heap_idx = static_cast<size_t>(-1);
            active_indices[pick] = active_indices.back();
            active_indices.pop_back();
        }

        verify_heap(kCase, heap, entries, ref_vals);
    }

    // 逐个弹出堆顶，验证按非递减顺序出堆
    uint64_t last_popped = 0;
    bool has_last = false;
    while (!heap.empty()) {
        uint64_t top_val = heap[0].val;
        if (has_last) {
            CHECK_TRUE(kCase, last_popped <= top_val,
                       "连续弹出堆顶时破坏非递减顺序：" << last_popped << " > " << top_val);
        }
        last_popped = top_val;
        has_last = true;

        TimerEntry *victim = nullptr;
        for (size_t idx : active_indices) {
            if (entries[idx].active && entries[idx].heap_idx == 0) {
                victim = &entries[idx];
                break;
            }
        }
        CHECK_TRUE(kCase, victim != nullptr, "堆顶元素未映射到存活宿主");
        heap_delete(heap, 0);
        ref_vals.erase(ref_vals.find(victim->val));
        victim->active = false;
        victim->heap_idx = static_cast<size_t>(-1);
        verify_heap(kCase, heap, entries, ref_vals);
    }

    std::cout << "[PASS] " << kCase << "\n";
}

}  // namespace

int main() {
    std::cout << "=== 运行单元测试：test_heap (Ch.13 侵入式索引回写最小堆) ===\n";
    try {
        test_basic_upsert_update_delete();
        test_random_stress_500();
    } catch (const TestFailure &ex) {
        std::cerr << ex.message << "\n";
        return 1;
    }
    std::cout << "=== test_heap 全部通过！ ===\n";
    return 0;
}
