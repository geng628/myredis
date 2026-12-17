#pragma once

#include <cstdint>

#include "common/buffer.hpp"
#include "ds/dlist.hpp"
#include "net/poller.hpp"

// ============================================================================
// 客户端 TCP 连接上下文（Ch.6 非阻塞状态机 + Ch.12 空闲连接超时节点）
//
// 设计要点：
//   1. 单线程事件循环无法用调用栈保存每个连接的进度，因此把读写意愿和缓冲区
//      全部显式保存在 Conn 状态机结构体中；
//   2. 读写互斥反压（Backpressure）：当 outgoing 非空时关闭 want_read、开启 want_write，
//      暂停继续从慢客户端读入新请求，防止服务端发送缓冲无限膨胀导致 OOM。
// ============================================================================

struct Conn {
    // 客户端已连接 socket 的文件描述符
    int fd = -1;

    // 应用层告知事件循环下一轮 poll() 需要监听的事件及关闭意图：
    //   - want_read  : 关注 POLLIN，期望继续读取请求数据
    //   - want_write : 关注 POLLOUT，outgoing 中仍有未发完的响应数据
    //   - want_close : 发生协议错误、I/O 错误或对端 EOF，本轮结束后销毁连接
    bool want_read = false;
    bool want_write = false;
    bool want_close = false;

    // 当前已同步到内核 Poller 的监听事件掩码；只有期望掩码变化时才通知内核，节省系统调用
    uint8_t watched_events = kPollNone;

    // Stage 4 多线程 I/O 单轮瞬态字段（用于合并同一 fd 的多次事件并严格去重，每轮结束清零）
    uint8_t ready_events = kPollNone; // 本轮聚合后的就绪事件掩码
    bool did_read = false;            // Phase A 是否成功从 socket 读到了新字节（rv > 0）
    bool did_io = false;              // 本轮是否进入过读或写操作（用于 kPollHup 销毁判定）

    // 读/写应用层缓冲区（支撑 TCP 半包重组、粘包拆分、大包分片与 Pipelining 流水线）
    Buffer incoming;
    Buffer outgoing;

    // Ch.12 空闲连接超时管理：
    //   - last_active_ms : 最近一次收到 I/O 事件（或建连）时的单调毫秒时间戳
    //   - idle_node      : 嵌入式的双向循环链表节点，挂入 EventLoop::idle_list_
    uint64_t last_active_ms = 0;
    DList idle_node{};

    Conn() {
        // 构造时初始化为指向自身的合法环（自环），确保即使尚未插入空闲链表就调用
        // dlist_detach(&idle_node) 也不会访问空指针或悬空指针。
        dlist_init(&idle_node);
    }
};
