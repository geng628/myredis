#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "net/conn.h"

namespace myredis {

// 业务请求处理回调：输入完整解码后的请求负载，将响应负载写入 response。
// 通过回调解耦网络事件循环与上层业务：
// - M1 阶段可挂载简单的 PING/Echo 处理器；
// - M2+ 阶段无缝替换为 KV 命令解析与哈希表/ZSet 引擎。
using RequestHandler = std::function<void(std::string_view request, std::string& response)>;

// 单线程非阻塞 poll() 事件循环（对应原书第 6 章，并加入生产级工程防护）：
// 1. 忽略 SIGPIPE，避免向已断开的对端写数据时进程被内核终止；
// 2. 精确按 Conn 状态注册 POLLIN / POLLOUT，严禁空写缓冲时常驻 POLLOUT；
// 3. 单次读入后循环解包，完整支持 TCP Pipelining；
// 4. 响应写入 outgoing 后立即尝试一次非阻塞 write，减少一次 poll() 往返；
// 5. outgoing 高水位背压：写缓冲积压过多时暂停 want_read，待刷出后再恢复；
// 6. self-pipe 唤醒机制：支持从信号处理器或跨线程安全、零延迟地调用 stop() 优雅退出。
class EventLoop {
public:
    // 写缓冲背压高水位（默认 4 MiB）：当单连接待发数据达到该阈值时暂停读取新请求，
    // 借由 TCP 接收窗口反压慢客户端，避免服务端内存无限膨胀。
    static constexpr size_t kOutgoingHighWater = 4u << 20;

    explicit EventLoop(RequestHandler handler);
    ~EventLoop();

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) = delete;
    EventLoop& operator=(EventLoop&&) = delete;

    // 创建并绑定监听 socket，设置 SO_REUSEADDR 与 O_NONBLOCK。
    // 支持 port == 0 由内核分配临时空闲端口，可通过 bound_port() 获取实际端口。
    bool listen(uint16_t port, const char* bind_ip = "0.0.0.0");

    // 返回当前监听 socket 实际绑定的端口号（未监听时返回 0）。
    uint16_t bound_port() const noexcept { return bound_port_; }

    // 启动主 poll() 事件循环，阻塞直到收到 stop() 请求或不可恢复的错误。
    void run();

    // 请求退出事件循环。线程安全且异步信号安全（可在 SIGINT/SIGTERM 处理器中直接调用）。
    void stop() noexcept;

    // 返回当前活跃客户端连接数（不含监听 fd 与内部唤醒管道）。
    size_t active_connections() const noexcept {
        return active_conns_.load(std::memory_order_acquire);
    }

private:
    static bool set_nonblocking(int fd) noexcept;
    static bool set_cloexec(int fd) noexcept;
    static void ignore_sigpipe() noexcept;

    void init_wakeup_pipe() noexcept;
    void drain_wakeup_pipe() noexcept;
    void close_all() noexcept;
    void close_conn(int fd) noexcept;

    void handle_accept();
    void handle_read(Conn* conn);
    void handle_write(Conn* conn);

    // 循环从 incoming 解析并执行完整帧（支持 TCP Pipelining），同时受背压水位约束。
    void process_requests(Conn* conn);
    // 尝试解析并处理单条请求帧；若已成功消费一帧返回 true，需更多数据或出错返回 false。
    bool try_one_request(Conn* conn);

    RequestHandler handler_;
    int listen_fd_ = -1;
    uint16_t bound_port_ = 0;

    // self-pipe 用于异步信号/跨线程安全地立刻唤醒阻塞中的 poll()。
    int wakeup_read_fd_ = -1;
    int wakeup_write_fd_ = -1;

    // 按 fd 下标索引连接对象（对齐原书第 6 章 fd2conn 设计，O(1) 查找）。
    std::vector<std::unique_ptr<Conn>> fd2conn_;
    std::atomic<size_t> active_conns_{0};
    std::atomic<bool> stop_requested_{false};
};

}  // namespace myredis
