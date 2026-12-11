#include "ds/heap.hpp"

// ============================================================================
// Ch.13 侵入式索引回写最小堆实现区（手写 TODO 骨架）
//
// 0-based 完全二叉树下标公式（推荐写成静态辅助函数）：
//   - heap_parent(size_t i) -> (i + 1) / 2 - 1   （仅当 i > 0 时有效）
//   - heap_left(size_t i)   -> i * 2 + 1
//   - heap_right(size_t i)  -> i * 2 + 2
//
// 核心辅助函数建议（static）：
//   1. heap_up(HeapItem *a, size_t pos)
//      - 取出待上浮元素 t = a[pos]；
//      - 只要 pos > 0 且父节点 a[parent].val > t.val：
//        将父节点下移到 a[pos]，同步回写 *a[pos].ref = pos（注意判空 ref），令 pos = parent；
//      - 循环结束将 t 放入最终位置 a[pos]，并同步回写 *a[pos].ref = pos。
//
//   2. heap_down(HeapItem *a, size_t pos, size_t len)
//      - 取出待下沉元素 t = a[pos]；
//      - 循环比较左右孩子（注意边界 l < len、r < len），找出三者（t、左孩子、右孩子）中 val 最小者：
//        * 若 t 本身最小，则下沉结束，跳出循环；
//        * 否则将更小的孩子上移到 a[pos]，同步回写 *a[pos].ref = pos，令 pos = min_pos 继续下沉；
//      - 循环结束将 t 放入最终位置 a[pos]，并同步回写 *a[pos].ref = pos。
//
// 最容易踩的坑（单测 test_heap 会严格校验 *item.ref == 实际下标）：
//   - 即使某个新插入或被替换的元素“恰好已经满足堆序、没有发生任何父子交换”，
//     也必须保证它的 *ref 被正确写入当前的 pos！
//   - 使用空穴法（先存 t，最后落位写回）时，循环结束后一定要执行 a[pos] = t 且回写 *t.ref = pos。
//   - 访问 *item.ref 前最好养成判空（if (item.ref)）的防御习惯。
//
// 验收命令：
//   cmake --build build && ./build/test_heap
//   python3 tests/test_redis.py --chapter 13
// ============================================================================

void heap_update(HeapItem *a, size_t pos, size_t len) {
    // [Ch.13 TODO]
    // 根据 a[pos] 与父节点的比较结果决定上浮还是下沉：
    // 1. 若 pos > 0 && a[heap_parent(pos)].val > a[pos].val：调用 heap_up(a, pos)；
    // 2. 否则：调用 heap_down(a, pos, len)。
    (void)a;
    (void)pos;
    (void)len;
}

void heap_upsert(std::vector<HeapItem> &a, size_t pos, HeapItem item) {
    // [Ch.13 TODO]
    // 1. 若 pos < a.size()：说明该元素已在堆中，直接覆写 a[pos] = item；
    // 2. 否则（例如 Entry::heap_idx == static_cast<size_t>(-1)）：说明是新增元素，
    //    令 pos = a.size()，然后 a.push_back(item)；
    // 3. 调用 heap_update(a.data(), pos, a.size()) 调整堆序并同步更新所有涉及元素的 *ref。
    (void)a;
    (void)pos;
    (void)item;
}

void heap_delete(std::vector<HeapItem> &a, size_t pos) {
    // [Ch.13 TODO]
    // 1. 断言 pos < a.size()；
    // 2. 用堆尾元素覆盖被删位置：a[pos] = a.back(); a.pop_back();
    // 3. 若 pos < a.size()（即被删的不是原堆尾元素），调用 heap_update(a.data(), pos, a.size())
    //    将填补上来的原堆尾元素调整到合适位置，并同步回写其 *ref！
    // 踩坑提醒：如果被删位置本身就是最后一个元素，pop_back 后 pos == a.size()，切勿越界调用 heap_update。
    (void)a;
    (void)pos;
}
