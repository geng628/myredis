#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// ============================================================================
// Ch.13 侵入式索引回写最小堆（Intrusive Indexed Min-Heap for TTL Timers）
//
// 教程对应：https://docs.hanzel.top/redis/ 第 13 章
//
// 核心设计理念：
//   与第 12 章固定超时的双向链表不同，TTL 每个键的过期时间互不相同，
//   需要用最小堆在 O(1) 时间内取最早到期键、O(log N) 插入/更新/删除任意键的 TTL。
//   为了让外部 Entry 能在 O(1) 时间内定位自己在数组堆中的实时下标（从而支持任意位置更新/删除），
//   每个 HeapItem 携带反向指针 ref（指向 Entry::heap_idx），堆调整期间每移动一个元素都必须同步回写！
//
// 面试高频考点：
//   - 为什么不用 STL 的 std::priority_queue？因为 priority_queue 不支持 O(log N) 修改或删除
//     堆中任意元素，而 PEXPIRE 改 TTL 或 DEL 删键需要立即更新/摘除目标项。
//   - 本项目最小堆精确过期 vs 真实 Redis 过期策略：最小堆可实现毫秒级精确触发且无僵尸键堆积，
//     内存开销为每带 TTL 键增加 16 字节数组项；真实 Redis 则采用“惰性删除 + 定期随机抽样”以省空间。
// ============================================================================

struct HeapItem {
    uint64_t val = 0;      // 排序权重（Ch.13 中为绝对到期时间戳 expire_at_ms）
    size_t *ref = nullptr; // 反向索引指针（指向宿主 Entry::heap_idx）
};

// 当数组 a 中下标 pos 处的元素值变化后，向上或向下调整以恢复最小堆性质并回写所有移动元素的 *ref
void heap_update(HeapItem *a, size_t pos, size_t len);

// 向堆中插入（当 pos >= a.size()，如 -1）或更新（当 pos < a.size()）元素，并维护最小堆性质与 *ref
void heap_upsert(std::vector<HeapItem> &a, size_t pos, HeapItem item);

// 删除堆中下标 pos 处的元素（用末尾元素填补并弹出尾部），恢复最小堆性质并同步回写 *ref
void heap_delete(std::vector<HeapItem> &a, size_t pos);
