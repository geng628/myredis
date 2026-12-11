#include "net/event_loop.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <utility>

#include "net/conn.hpp"
#include "protocol/protocol.hpp"
#include "storage/kv_store.hpp"

namespace {

// 将文件描述符设为非阻塞模式（macOS / Linux 通用 POSIX 写法）。
// 为什么单线程事件循环必须把所有 socket 设为 O_NONBLOCK？
//   在单线程模型中，一旦任意一个连接的 read()/write()/accept() 发生阻塞，
//   整个事件循环就会卡死，所有其他客户端全部失去响应；
//   开启 O_NONBLOCK 后，若内核暂无数据可读或发送缓冲已满，系统调用会立刻返回 -1
//   并设置 errno = EAGAIN/EWOULDBLOCK，事件循环便可立刻切去服务其他就绪连接。
bool fd_set_nb(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return false;
    }
    return true;
}

// 为管道等内部 fd 设置 close-on-exec 标志，避免后续若 fork/exec 子进程时意外继承内部管道
void fd_set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

} // namespace

EventLoop::EventLoop(ServerConfig config, IProtocol &protocol, KVStore &store)
    : config_(std::move(config)), protocol_(protocol), store_(store) {
    dlist_init(&idle_list_);
}

EventLoop::~EventLoop() {
    cleanup();
}

bool EventLoop::init() {
    cleanup();
    stop_requested_ = 0;
    dlist_init(&idle_list_);

    // 忽略 SIGPIPE（网络服务端必做配置）：
    // 在 POSIX 系统中，如果客户端已经关闭连接（或发来 RST），服务端仍调用 write() 写入数据，
    // 内核会向进程投递 SIGPIPE 信号，而 SIGPIPE 的默认动作是【直接杀死整个服务端进程】！
    // 将其设为 SIG_IGN 后，write() 只会返回 -1 且 errno == EPIPE，服务端只需安全销毁该单个连接。
    struct sigaction sa{};
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (::sigaction(SIGPIPE, &sa, nullptr) < 0) {
        std::fprintf(stderr, "[net] 忽略 SIGPIPE 失败: %s\n", std::strerror(errno));
        return false;
    }

    // 创建非阻塞 self-pipe（自管道唤醒技巧）：
    // 为什么不能只靠 sig_atomic_t 标志 + EINTR 退出？
    //   假设主线程刚检查完 while (!stop_requested_)、尚未进入 poll() 的瞬间收到 SIGTERM，
    //   且当前无定时器（timeout_ms == -1），那么 poll() 会一直阻塞下去睡过退出信号！
    //   把管道读端 wakeup_pipe_[0] 放进 poll()，stop() 向写端 wakeup_pipe_[1] 写入 1 字节
    //   （write() 是 POSIX async-signal-safe 的），就能保证 poll() 在任何时序下都被立刻唤醒。
    if (::pipe(wakeup_pipe_) < 0) {
        std::fprintf(stderr, "[net] 创建唤醒管道失败: %s\n", std::strerror(errno));
        return false;
    }
    for (int pfd : wakeup_pipe_) {
        fd_set_cloexec(pfd);
        if (!fd_set_nb(pfd)) {
            std::fprintf(stderr, "[net] 设置唤醒管道非阻塞失败: %s\n", std::strerror(errno));
            cleanup();
            return false;
        }
    }

    // 1. 创建 IPv4 TCP 监听 socket
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        std::fprintf(stderr, "[net] socket() 失败: %s\n", std::strerror(errno));
        cleanup();
        return false;
    }

    // 2. 开启 SO_REUSEADDR（服务端重启必配）：
    //    TCP 主动关闭连接的一方会进入长达 60-120 秒的 TIME_WAIT 状态以等待网络残余报文消散；
    //    若不开启 SO_REUSEADDR，重启 server 时 bind() 同一端口会立即报 EADDRINUSE 失败。
    int reuse = 1;
    if (::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        std::fprintf(stderr, "[net] setsockopt(SO_REUSEADDR) 失败: %s\n", std::strerror(errno));
        cleanup();
        return false;
    }

    // 3. 解析监听地址并绑定端口（端口号必须用 htons 转为网络字节序/大端序）
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.port);
    if (config_.host.empty() || config_.host == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        const char *ip_str = (config_.host == "localhost") ? "127.0.0.1" : config_.host.c_str();
        if (::inet_pton(AF_INET, ip_str, &addr.sin_addr) != 1) {
            std::fprintf(stderr, "[net] 无效的 IPv4 监听地址: %s\n", config_.host.c_str());
            cleanup();
            return false;
        }
    }

    if (::bind(listen_fd_, reinterpret_cast<const struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        std::fprintf(stderr,
                     "[net] bind(%s:%u) 失败: %s\n",
                     config_.host.c_str(),
                     static_cast<unsigned>(config_.port),
                     std::strerror(errno));
        cleanup();
        return false;
    }

    // 4. 将监听 socket 置为非阻塞模式并开始监听。
    //    SOMAXCONN 指定内核全连接队列（已完成三次握手、等待 accept 取走）的最大长度上限。
    if (!fd_set_nb(listen_fd_)) {
        std::fprintf(stderr, "[net] 设置监听 socket 非阻塞失败: %s\n", std::strerror(errno));
        cleanup();
        return false;
    }

    if (::listen(listen_fd_, SOMAXCONN) < 0) {
        std::fprintf(stderr, "[net] listen() 失败: %s\n", std::strerror(errno));
        cleanup();
        return false;
    }

    return true;
}

void EventLoop::run() {
    if (listen_fd_ < 0) {
        std::fprintf(stderr, "[net] EventLoop 尚未初始化，请先调用 init()\n");
        return;
    }

    std::vector<struct pollfd> poll_args;

    while (!stop_requested_) {
        // 1. 组装本轮 poll() 需要监听的 fd 列表
        poll_args.clear();

        // 下标 0：监听 socket（关注新连接到达）
        struct pollfd pfd_listen{};
        pfd_listen.fd = listen_fd_;
        pfd_listen.events = POLLIN;
        poll_args.push_back(pfd_listen);

        // 下标 1：内部唤醒管道读端（用于收到停止信号时立即唤醒）
        struct pollfd pfd_wakeup{};
        pfd_wakeup.fd = wakeup_pipe_[0];
        pfd_wakeup.events = POLLIN;
        poll_args.push_back(pfd_wakeup);

        // 下标 2 起：所有已建立的客户端连接
        for (Conn *conn : fd2conn_) {
            if (!conn) {
                continue;
            }
            struct pollfd pfd{};
            pfd.fd = conn->fd;
            pfd.events = 0;
            if (conn->want_read) {
                pfd.events |= POLLIN;
            }
            if (conn->want_write) {
                pfd.events |= POLLOUT;
            }
            poll_args.push_back(pfd);
        }

        // 2. 阻塞等待任意 fd 就绪，或直到最近一个定时器到期（timeout_ms == -1 表示无限等待）
        const int32_t timeout_ms = next_timer_ms();
        const int rv = ::poll(poll_args.data(), static_cast<nfds_t>(poll_args.size()), timeout_ms);
        if (rv < 0) {
            if (errno == EINTR) {
                // EINTR 表示 poll() 被信号（如 SIGINT/SIGTERM）中途打断，并非错误；
                // 回到 while 头部检查 stop_requested_ 决定退出还是继续下一轮。
                continue;
            }
            std::fprintf(stderr, "[net] poll() 发生错误: %s\n", std::strerror(errno));
            break;
        }

        // 3. 若唤醒管道可读则排空字节，并检查是否已请求退出
        if (poll_args[1].revents & POLLIN) {
            drain_wakeup_pipe();
        }
        if (stop_requested_) {
            break;
        }

        // 4. 接受所有排队中的新连接
        if (poll_args[0].revents & POLLIN) {
            handle_accept();
        }

        // 5. 处理所有就绪的客户端连接
        for (size_t i = 2; i < poll_args.size(); ++i) {
            const short ready = poll_args[i].revents;
            if (ready == 0) {
                continue;
            }
            const int fd = poll_args[i].fd;
            if (fd < 0 || static_cast<size_t>(fd) >= fd2conn_.size()) {
                continue;
            }
            Conn *conn = fd2conn_[static_cast<size_t>(fd)];
            if (!conn) {
                continue;
            }

            // 刷新该连接最近活跃时间，并将其移至空闲链表尾部（Ch.12 钩子）
            conn->last_active_ms = get_monotonic_msec();
            dlist_detach(&conn->idle_node);
            dlist_insert_before(&idle_list_, &conn->idle_node);

            bool did_io = false;
            if ((ready & POLLIN) && conn->want_read) {
                did_io = true;
                handle_read(conn);
            }
            // 注意先检查 !conn->want_close 且 conn->want_write：
            // 上方 handle_read() 内部可能已经乐观写完了全部响应（want_write 变回 false），
            // 或已因协议错误标记 want_close，此时不应再重复进入 handle_write()。
            if (!conn->want_close && (ready & POLLOUT) && conn->want_write) {
                did_io = true;
                handle_write(conn);
            }

            // 连接销毁判定（特别注意 POLLHUP && !did_io 的细节）：
            //   1. 为什么不能一看到 POLLHUP 就直接关闭连接？
            //      当客户端发完请求立即关闭写端（shutdown(SHUT_WR)）或关闭连接时，
            //      内核可能同时上报 POLLIN | POLLHUP，此时接收缓冲区里还有未读完的尾包数据；
            //      必须先让 handle_read() 把数据读净并回写响应，直到 read() 返回 0 再设 want_close。
            //   2. 为什么在 !did_io 时遇到 POLLHUP 必须立刻销毁？
            //      若本轮既没读也没写而内核持续返回 POLLHUP，不清理会导致 poll() 死循环空转 100% CPU。
            if (conn->want_close ||
                (ready & (POLLERR | POLLNVAL)) ||
                ((ready & POLLHUP) && !did_io)) {
                conn_destroy(conn);
            }
        }

        // 6. 处理定时任务（Ch.12 空闲连接清理、Ch.13 TTL 过期键清理）
        process_timers();
    }

    cleanup();
}

// 异步信号安全（async-signal-safe）的停止请求入口：
// 注意此处严禁直接 close(listen_fd_) 或 delete Conn*，因为 stop() 可能在信号处理函数中被调用，
// 与主线程正在遍历 fd2conn_ 产生竞态；只需置位原子标志并向非阻塞管道写 1 字节唤醒 poll()，
// 由 run() 主循环退出后在主线程统一调用 cleanup() 安全释放全部资源。
void EventLoop::stop() {
    stop_requested_ = 1;
    const int wfd = wakeup_pipe_[1];
    if (wfd >= 0) {
        const char byte = 1;
        const ssize_t rv = ::write(wfd, &byte, 1);
        (void)rv;
    }
}

void EventLoop::handle_accept() {
    // 为何要在循环中不断 accept() 直到 EAGAIN/EWOULDBLOCK？
    //   高并发场景下，同一轮 poll() 间隙可能同时有多个客户端完成三次握手排在全连接队列里；
    //   循环一次取空全部就绪连接可减少无谓的 poll() 轮次，直到非阻塞 accept() 返回 EAGAIN 为止。
    while (true) {
        struct sockaddr_in client_addr{};
        socklen_t addrlen = sizeof(client_addr);
        const int connfd = ::accept(
            listen_fd_, reinterpret_cast<struct sockaddr *>(&client_addr), &addrlen);
        if (connfd < 0) {
            if (errno == EINTR) {
                continue; // 被信号打断，立即重试
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break; // 全连接队列已清空（非阻塞正常语义，不是错误）
            }
            std::fprintf(stderr, "[net] accept() 失败: %s\n", std::strerror(errno));
            break;
        }

        // 新接进来的客户端 socket 同样必须设为非阻塞，否则后续 read()/write() 会卡住事件循环
        if (!fd_set_nb(connfd)) {
            std::fprintf(stderr, "[net] 设置客户端 fd=%d 非阻塞失败: %s\n", connfd, std::strerror(errno));
            ::close(connfd);
            continue;
        }

        // 开启 TCP_NODELAY 禁用 Nagle 算法（Redis / RPC 服务端标准优化）：
        //   Nagle 算法会把小响应包攒在内核里等待上一个包的 ACK，再叠加对端 TCP Delayed ACK
        //   机制，极易造成每个小请求无端增加 40ms-100ms 延迟；禁用后响应会立即发出。
        int nodelay = 1;
        (void)::setsockopt(connfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        Conn *conn = new Conn();
        conn->fd = connfd;
        conn->want_read = true;
        conn->want_write = false;
        conn->want_close = false;
        conn->last_active_ms = get_monotonic_msec();
        // 新连接挂入空闲链表尾部（Ch.12 钩子）
        dlist_insert_before(&idle_list_, &conn->idle_node);

        const size_t idx = static_cast<size_t>(connfd);
        if (fd2conn_.size() <= idx) {
            fd2conn_.resize(idx + 1, nullptr);
        }
        assert(fd2conn_[idx] == nullptr);
        fd2conn_[idx] = conn;
    }
}

void EventLoop::handle_read(Conn *conn) {
    // 1. 执行单次非阻塞 read()（64KB 栈上临时缓冲），将内核接收缓冲中的数据追加到 incoming。
    //    为什么只读一次 64KB 而不死循环读到 EAGAIN？
    //      既能通过 64KB 大块读取摊薄系统调用开销，又能防止某个高速灌包的客户端霸占事件循环、
    //      饿死其他并发连接；若内核还有剩余数据，下一轮 poll() 会立即再次触发 POLLIN。
    //    同时区分 EINTR 与 EAGAIN：
    //      - EINTR  : 调用被信号打断，可立即重试；
    //      - EAGAIN / EWOULDBLOCK : 非阻塞 fd 当前确实无可读数据，正常返回等待下次 poll()。
    uint8_t buf[64 * 1024];
    ssize_t rv = 0;
    do {
        rv = ::read(conn->fd, buf, sizeof(buf));
    } while (rv < 0 && errno == EINTR);

    if (rv < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return; // 本次暂无可读数据，等待下一轮 poll()
        }
        std::fprintf(stderr, "[net] read(fd=%d) 失败: %s\n", conn->fd, std::strerror(errno));
        conn->want_close = true;
        return;
    }

    if (rv == 0) {
        // read() 返回 0 代表对端已发送 FIN 正常关闭连接（EOF）
        conn->want_close = true;
        return;
    }

    buf_append(conn->incoming, buf, static_cast<size_t>(rv));

    // 2. 循环调用协议层拆包处理，一次性消费 incoming 中已到达的全部完整请求：
    //    - 若客户端通过 Pipelining 一次发来 50 条命令，这里会连续处理 50 次并把 50 条响应攒进 outgoing；
    //    - 若遇到半包，try_one_request 返回 kNeedMore，保留残余字节等待后续 read() 拼齐；
    //    - 若遇到非法帧/超长帧，返回 kError，标记 want_close 立刻断开该连接且不影响其他客户端。
    while (true) {
        const StepResult step = protocol_.try_one_request(conn->incoming, conn->outgoing, store_);
        if (step == StepResult::kContinue) {
            continue;
        }
        if (step == StepResult::kError) {
            conn->want_close = true;
            return;
        }
        // StepResult::kNeedMore：剩余字节不足一条完整请求，退出循环等待更多数据
        break;
    }

    // 3. 乐观非阻塞写（Optimistic Write）与反压切换：
    //    先切到“暂停读、等待写”状态，然后不等下一轮 poll(POLLOUT) 直接尝试写一次——
    //    绝大多数中小响应都能一次写入内核发送缓冲，省掉一整轮 poll() 系统调用开销；
    //    若大包（如 512KB）未能一次写完，则保持 want_write = true 交由后续 POLLOUT 续传。
    if (!conn->outgoing.empty()) {
        conn->want_read = false;
        conn->want_write = true;
        handle_write(conn);
    }
}

void EventLoop::handle_write(Conn *conn) {
    assert(!conn->outgoing.empty());

    // 执行单次非阻塞 write()（仅在 EINTR 时立即重试）
    ssize_t rv = 0;
    do {
        rv = ::write(conn->fd, conn->outgoing.data(), conn->outgoing.size());
    } while (rv < 0 && errno == EINTR);

    if (rv < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            // 内核发送缓冲区暂时已满（常见于大包发送或慢客户端），不是错误；
            // 保持 want_write = true，等待内核腾出空间后由下一轮 poll(POLLOUT) 唤醒续写。
            return;
        }
        std::fprintf(stderr, "[net] write(fd=%d) 失败: %s\n", conn->fd, std::strerror(errno));
        conn->want_close = true;
        return;
    }

    // 非阻塞 write() 可能只发出部分字节（短写），只从 outgoing 头部移除实际写出的 rv 字节
    if (rv > 0) {
        buf_consume(conn->outgoing, static_cast<size_t>(rv));
    }

    // 只有当 outgoing 彻底发空时，才切回读状态继续接收客户端后续请求
    if (conn->outgoing.empty()) {
        conn->want_read = true;
        conn->want_write = false;
    }
}

// 彻底销毁单个客户端连接：
// 按“摘除 fd2conn_ 映射 -> 从空闲链表摘链 -> 关闭内核 fd -> delete 对象”的顺序执行，
// 确保释放内存前不再有任何外部指针引用该 Conn。
void EventLoop::conn_destroy(Conn *conn) {
    if (!conn) {
        return;
    }
    const int fd = conn->fd;
    if (fd >= 0 && static_cast<size_t>(fd) < fd2conn_.size() &&
        fd2conn_[static_cast<size_t>(fd)] == conn) {
        fd2conn_[static_cast<size_t>(fd)] = nullptr;
    }
    dlist_detach(&conn->idle_node);
    if (fd >= 0) {
        ::close(fd);
    }
    delete conn;
}

int32_t EventLoop::next_timer_ms() const {
    const uint64_t now_ms = get_monotonic_msec();
    uint64_t next_ms = static_cast<uint64_t>(-1);

    // ========================================================================
    // [Ch.12 TODO] 计算空闲连接队列队头的最早超时时刻
    // ========================================================================
    // 实现要点：
    //   1. 先完成 src/ds/dlist.hpp 中的 dlist_empty / dlist_detach / dlist_insert_before；
    //   2. 若 !dlist_empty(&idle_list_)：
    //      - 队头 idle_list_.next 是最久未活跃的连接节点；
    //      - 通过 container_of(idle_list_.next, Conn, idle_node) 取出 Conn *conn；
    //      - 其超时时刻为 conn->last_active_ms + config_.idle_timeout_ms；
    //      - 更新 next_ms。
    // ========================================================================

    // [Ch.13 钩子] 查询 KVStore 最小堆中最近一个 TTL 键的剩余毫秒数（未实现时返回 -1）
    const int32_t ttl_timeout = store_.next_ttl_ms(now_ms);
    if (ttl_timeout >= 0) {
        const uint64_t ttl_deadline = now_ms + static_cast<uint64_t>(ttl_timeout);
        if (ttl_deadline < next_ms) {
            next_ms = ttl_deadline;
        }
    }

    if (next_ms == static_cast<uint64_t>(-1)) {
        return -1; // 无任何定时器时，poll() 阻塞等待网络事件
    }
    if (next_ms <= now_ms) {
        return 0;  // 已有定时器到期，立即返回进入 process_timers()
    }

    const uint64_t diff = next_ms - now_ms;
    return diff > static_cast<uint64_t>(INT32_MAX)
               ? INT32_MAX
               : static_cast<int32_t>(diff);
}

void EventLoop::process_timers() {
    const uint64_t now_ms = get_monotonic_msec();

    // ========================================================================
    // [Ch.12 TODO] 扫描并关闭所有超过 idle_timeout_ms 的空闲连接
    // ========================================================================
    // 实现要点：
    //   1. 循环检查 while (!dlist_empty(&idle_list_))：
    //      - 用 container_of(idle_list_.next, Conn, idle_node) 取出队头最老连接；
    //      - 计算 next_ms = conn->last_active_ms + config_.idle_timeout_ms；
    //      - 若 next_ms > now_ms，说明后续节点也未超时，直接 break；
    //      - 否则调用 conn_destroy(conn) 断开并释放连接（内部会自动 detach 链表节点）。
    // ========================================================================

    // [Ch.13 钩子] 清理已到期的 TTL 键（未实现 Ch.13 时为空操作）
    store_.process_expired_keys(now_ms);
}

// 排空唤醒管道中的残留字节（避免下次进入 poll() 时被旧字节重复唤醒）
void EventLoop::drain_wakeup_pipe() {
    char buf[64];
    while (wakeup_pipe_[0] >= 0) {
        const ssize_t rv = ::read(wakeup_pipe_[0], buf, sizeof(buf));
        if (rv <= 0) {
            break;
        }
    }
}

// 幂等释放所有活跃连接、监听 socket 与唤醒管道，确保异常退出与正常退出均零泄漏
void EventLoop::cleanup() {
    for (Conn *conn : fd2conn_) {
        if (conn) {
            conn_destroy(conn);
        }
    }
    fd2conn_.clear();

    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }

    for (int &pfd : wakeup_pipe_) {
        const int fd = pfd;
        pfd = -1;
        if (fd >= 0) {
            ::close(fd);
        }
    }
}
