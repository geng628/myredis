#pragma once

#include <unistd.h>

#include "common/buffer.h"

namespace myredis {

// 单条 TCP 客户端连接的状态与读写缓冲区（对应原书第 6 章 struct Conn）。
//
// 状态机核心思想：
// - want_read : 是否关注该 fd 的可读事件（POLLIN）。新连接默认开启；
//               当 outgoing 积压超过背压高水位时暂停，防止慢客户端打爆内存。
// - want_write: 是否关注该 fd 的可写事件（POLLOUT）。仅在 outgoing 非空时开启，
//               发送完毕后必须立即关闭，避免水平触发 poll() 陷入 CPU 100% 忙轮询。
// - want_close: 标记连接待关闭（协议错误、对端异常断开、读写致命错误等）。
//
// Conn 独占底层 socket fd，禁止拷贝与移动，通过 RAII 析构保证绝不泄漏文件描述符。
struct Conn {
    int fd = -1;
    bool want_read = false;
    bool want_write = false;
    bool want_close = false;
    Buffer incoming;
    Buffer outgoing;

    Conn() = default;
    explicit Conn(int sock_fd) noexcept : fd(sock_fd) {}

    ~Conn() { close(); }

    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;
    Conn(Conn&&) = delete;
    Conn& operator=(Conn&&) = delete;

    // 显式关闭底层连接，可安全重复调用（幂等）。
    void close() noexcept {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
};

}  // namespace myredis
