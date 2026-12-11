#pragma once

// ============================================================================
// Ch.12 侵入式循环双向链表（Intrusive Circular Doubly-Linked List）
//
// 教程对应：https://docs.hanzel.top/redis/ 第 12 章
//
// 核心设计理念：
//   使用带哨兵头节点（dummy head）的循环双向链表管理固定时长的空闲连接超时队列：
//   - 空链表时哨兵满足 node->prev == node && node->next == node，所有插删操作均无空指针分支；
//   - 新连接或刚产生 I/O 活跃的连接通过“先摘除再尾插（dlist_insert_before(&head, node)）”
//     移动到队尾，队头 head.next 永远是最久未活跃、最先到期的连接，查询与维护均为 O(1)。
//
// 面试高频考点：
//   - 为什么空闲连接超时只需 O(1) 双向链表，而第 13 章键级 TTL 却要 O(log N) 最小堆？
//     因为所有连接的空闲超时时长相同（如 5000ms），最后活跃时间越晚、到期时间必然越晚，
//     天然单调递增，只需简单尾插即可保持有序；而不同 Key 的 TTL 任意指定，必须用堆维护最小值。
// ============================================================================

struct DList {
    DList *prev = nullptr; // 前驱节点指针（空链表时哨兵指向自身）
    DList *next = nullptr; // 后继节点指针（空链表时哨兵指向自身）
};

// 初始化单个节点/哨兵头节点为自环状态
// 说明：此函数已保留最小安全初始化，保证 Ch.6 底座构造 Conn 与 EventLoop 时无悬空指针；
//       Ch.12 原理即让哨兵/孤立节点的 prev 与 next 均指向自身。
inline void dlist_init(DList *node) {
    node->prev = node;
    node->next = node;
}

// 判断哨兵链表是否为空
inline bool dlist_empty(const DList *node) {
    // [Ch.12 TODO]
    // 判断哨兵链表的 next 是否指向自身（node->next == node）。
    // 注意：在完成 Ch.12 之前默认返回 true，确保 Ch.6 事件循环不会误触发超时关闭连接。
    (void)node;
    return true;
}

// 将节点从所在双向链表中摘除（调用前需保证节点处于合法循环链表中）
inline void dlist_detach(DList *node) {
    // [Ch.12 TODO]
    // 取出 prev = node->prev 与 next = node->next，将二者首尾相连：
    // prev->next = next; next->prev = prev;
    (void)node;
}

// 将 rookie 节点插入到 target 节点之前（当 target 为哨兵头时，即等价于尾插到队尾）
inline void dlist_insert_before(DList *target, DList *rookie) {
    // [Ch.12 TODO]
    // 取出 prev = target->prev，依次维护 4 条双向指针链路：
    // prev->next = rookie; rookie->prev = prev;
    // rookie->next = target; target->prev = rookie;
    // 踩坑提醒：先保存 prev = target->prev，再修改 target->prev，避免覆盖后丢失前驱节点！
    (void)target;
    (void)rookie;
}
