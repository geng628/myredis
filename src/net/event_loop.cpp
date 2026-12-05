#include "net/event_loop.h"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

#include "common/common.h"
#include "protocol/codec.h"

namespace myredis {

static_assert(std::atomic<bool>::is_always_lock_free,
              "stop_requested_ must be lock-free for async-signal-safe stop()");

namespace {

constexpr size_t kReadChunkSize = 64u * 1024u;
constexpr int kFallbackPollTimeoutMs = 50;

}  // namespace

EventLoop::EventLoop(RequestHandler handler) : handler_(std::move(handler)) {
    init_wakeup_pipe();
}

EventLoop::~EventLoop() {
    close_all();
    if (wakeup_read_fd_ >= 0) {
        ::close(wakeup_read_fd_);
        wakeup_read_fd_ = -1;
    }
    if (wakeup_write_fd_ >= 0) {
        ::close(wakeup_write_fd_);
        wakeup_write_fd_ = -1;
    }
}

bool EventLoop::set_nonblocking(int fd) noexcept {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return false;
    }
    return true;
}

bool EventLoop::set_cloexec(int fd) noexcept {
    int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags < 0) {
        return false;
    }
    if (::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
        return false;
    }
    return true;
}

void EventLoop::ignore_sigpipe() noexcept {
    struct sigaction sa{};
    sa.sa_handler = SIG_IGN;
    ::sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGPIPE, &sa, nullptr);
}

void EventLoop::init_wakeup_pipe() noexcept {
    int fds[2] = {-1, -1};
    if (::pipe(fds) < 0) {
        // 管道创建失败时不致命，run() 将自动回退到短超时 poll(50ms)。
        return;
    }
    if (!set_nonblocking(fds[0]) || !set_nonblocking(fds[1]) ||
        !set_cloexec(fds[0]) || !set_cloexec(fds[1])) {
        ::close(fds[0]);
        ::close(fds[1]);
        return;
    }
    wakeup_read_fd_ = fds[0];
    wakeup_write_fd_ = fds[1];
}

void EventLoop::drain_wakeup_pipe() noexcept {
    if (wakeup_read_fd_ < 0) {
        return;
    }
    uint8_t buf[64];
    while (true) {
        ssize_t rv = ::read(wakeup_read_fd_, buf, sizeof(buf));
        if (rv > 0) {
            continue;
        }
        if (rv < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}

void EventLoop::close_all() noexcept {
    fd2conn_.clear();
    active_conns_.store(0, std::memory_order_release);
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    bound_port_ = 0;
}

void EventLoop::close_conn(int fd) noexcept {
    if (fd < 0 || static_cast<size_t>(fd) >= fd2conn_.size()) {
        return;
    }
    auto& slot = fd2conn_[static_cast<size_t>(fd)];
    if (slot) {
        slot.reset();  // ~Conn() 自动关闭底层 fd
        active_conns_.fetch_sub(1, std::memory_order_release);
    }
}

bool EventLoop::listen(uint16_t port, const char* bind_ip) {
    // 若已存在旧的监听 socket，先清理干净。
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        bound_port_ = 0;
    }

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        log_errno("socket() failed");
        return false;
    }

    set_cloexec(fd);

    // 允许快速复用处于 TIME_WAIT 状态的端口，避免重启服务时 bind 报 EADDRINUSE。
    int reuse = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        log_errno("setsockopt(SO_REUSEADDR) failed");
        ::close(fd);
        return false;
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (bind_ip == nullptr || bind_ip[0] == '\0') {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        int rc = ::inet_pton(AF_INET, bind_ip, &addr.sin_addr);
        if (rc != 1) {
            log_error("invalid bind IP address");
            ::close(fd);
            return false;
        }
    }

    if (::bind(fd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        log_errno("bind() failed");
        ::close(fd);
        return false;
    }

    if (!set_nonblocking(fd)) {
        log_errno("failed to set listen socket non-blocking");
        ::close(fd);
        return false;
    }

    if (::listen(fd, SOMAXCONN) < 0) {
        log_errno("listen() failed");
        ::close(fd);
        return false;
    }

    // 通过 getsockname 获取实际绑定端口（兼容 port == 0 分配随机端口的场景）。
    struct sockaddr_in actual_addr{};
    socklen_t actual_len = sizeof(actual_addr);
    if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&actual_addr), &actual_len) < 0) {
        log_errno("getsockname() failed");
        ::close(fd);
        return false;
    }

    listen_fd_ = fd;
    bound_port_ = ntohs(actual_addr.sin_port);
    return true;
}

void EventLoop::stop() noexcept {
    stop_requested_.store(true, std::memory_order_release);
    if (wakeup_write_fd_ >= 0) {
        const int saved_errno = errno;
        const uint8_t byte = 1;
        // write() 对管道是 POSIX 异步信号安全操作；按规范保存并恢复 errno，
        // 避免信号处理器执行期间污染主线程正在检查的 errno。
        if (::write(wakeup_write_fd_, &byte, 1) < 0) {
            // Best-effort wakeup; ignore EAGAIN/EINTR.
        }
        errno = saved_errno;
    }
}

void EventLoop::run() {
    if (listen_fd_ < 0) {
        log_error("EventLoop::run() called before listen()");
        return;
    }

    ignore_sigpipe();

    std::vector<struct pollfd> poll_args;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        poll_args.clear();

        // 槽位 0：监听 socket，始终关注新连接到达（POLLIN）。
        struct pollfd listen_pfd{};
        listen_pfd.fd = listen_fd_;
        listen_pfd.events = POLLIN;
        listen_pfd.revents = 0;
        poll_args.push_back(listen_pfd);

        // 可选槽位 1：self-pipe 读端，用于在 stop() 时零延迟唤醒 poll()。
        const bool has_wakeup = (wakeup_read_fd_ >= 0);
        if (has_wakeup) {
            struct pollfd wakeup_pfd{};
            wakeup_pfd.fd = wakeup_read_fd_;
            wakeup_pfd.events = POLLIN;
            wakeup_pfd.revents = 0;
            poll_args.push_back(wakeup_pfd);
        }

        const size_t first_conn_idx = poll_args.size();

        // 遍历所有活跃连接，严格按 want_read / want_write 组装关注事件。
        for (const auto& conn : fd2conn_) {
            if (!conn) {
                continue;
            }
            struct pollfd pfd{};
            pfd.fd = conn->fd;
            pfd.events = POLLERR;
            if (conn->want_read) {
                pfd.events |= POLLIN;
            }
            if (conn->want_write) {
                pfd.events |= POLLOUT;
            }
            pfd.revents = 0;
            poll_args.push_back(pfd);
        }

        const int timeout_ms = has_wakeup ? -1 : kFallbackPollTimeoutMs;
        int rv = ::poll(poll_args.data(), static_cast<nfds_t>(poll_args.size()), timeout_ms);
        if (rv < 0) {
            if (errno == EINTR) {
                // 被信号（如 SIGINT/SIGTERM）中断：立刻回到循环头部重检退出标志。
                continue;
            }
            log_errno("poll() failed");
            break;
        }
        if (rv == 0) {
            continue;
        }

        // 先检查是否收到退出唤醒信号。
        if (has_wakeup && (poll_args[1].revents & POLLIN)) {
            drain_wakeup_pipe();
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
        }

        // 处理新连接接入。
        if (poll_args[0].revents & POLLIN) {
            handle_accept();
        }

        // 分发所有就绪的客户端连接 I/O 事件。
        for (size_t i = first_conn_idx; i < poll_args.size(); ++i) {
            const short ready = poll_args[i].revents;
            if (ready == 0) {
                continue;
            }
            const int fd = poll_args[i].fd;
            if (fd < 0 || static_cast<size_t>(fd) >= fd2conn_.size()) {
                continue;
            }
            Conn* conn = fd2conn_[static_cast<size_t>(fd)].get();
            if (!conn) {
                continue;
            }

            if ((ready & POLLIN) && conn->want_read) {
                handle_read(conn);
            }
            if (!conn->want_close && (ready & POLLOUT) && conn->want_write) {
                handle_write(conn);
            }
            if ((ready & (POLLERR | POLLNVAL)) ||
                ((ready & POLLHUP) && !(ready & POLLIN)) ||
                conn->want_close) {
                close_conn(fd);
            }
        }
    }

    // 退出事件循环后统一释放所有连接与监听资源，保证 ASan 零泄漏。
    close_all();
}

void EventLoop::handle_accept() {
    // 非阻塞循环 accept，直到返回 EAGAIN/EWOULDBLOCK，避免高并发建连积压在全连接队列。
    while (true) {
        struct sockaddr_in client_addr{};
        socklen_t addr_len = sizeof(client_addr);
        int conn_fd = ::accept(listen_fd_,
                               reinterpret_cast<struct sockaddr*>(&client_addr),
                               &addr_len);
        if (conn_fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR || errno == ECONNABORTED || errno == EPROTO) {
                continue;
            }
            log_errno("accept() failed");
            break;
        }

        set_cloexec(conn_fd);

        if (!set_nonblocking(conn_fd)) {
            log_errno("failed to set client socket non-blocking");
            ::close(conn_fd);
            continue;
        }

        // 关闭 Nagle 算法，降低小包请求-响应延迟（与 Redis 默认行为一致）。
        int nodelay = 1;
        if (::setsockopt(conn_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) < 0) {
            log_errno("setsockopt(TCP_NODELAY) failed");
        }

        auto conn = std::make_unique<Conn>(conn_fd);
        conn->want_read = true;

        if (static_cast<size_t>(conn_fd) >= fd2conn_.size()) {
            fd2conn_.resize(static_cast<size_t>(conn_fd) + 1);
        }
        if (fd2conn_[static_cast<size_t>(conn_fd)]) {
            fd2conn_[static_cast<size_t>(conn_fd)].reset();
            active_conns_.fetch_sub(1, std::memory_order_release);
        }
        fd2conn_[static_cast<size_t>(conn_fd)] = std::move(conn);
        active_conns_.fetch_add(1, std::memory_order_release);
    }
}

void EventLoop::handle_read(Conn* conn) {
    uint8_t buf[kReadChunkSize];
    ssize_t rv = 0;
    do {
        rv = ::read(conn->fd, buf, sizeof(buf));
    } while (rv < 0 && errno == EINTR);

    if (rv < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        }
        log_errno("read() error");
        conn->want_close = true;
        return;
    }

    if (rv == 0) {
        // 对端关闭写端（EOF）：
        // - 若 incoming 残留半包，说明客户端异常截断，直接关闭；
        // - 若 outgoing 也为空，属于正常断开，关闭连接；
        // - 若 outgoing 仍有未发完响应（客户端半关闭 SHUT_WR），先暂停读待写完再关闭。
        if (!conn->incoming.empty()) {
            log_warn("unexpected EOF with partial request");
            conn->want_close = true;
        } else if (conn->outgoing.empty()) {
            conn->want_close = true;
        } else {
            conn->want_read = false;
        }
        return;
    }

    conn->incoming.append(buf, static_cast<size_t>(rv));

    // 解析并处理当前缓冲区中全部完整请求（TCP Pipelining）。
    process_requests(conn);

    // 原书第 6 章经典优化：若已生成响应，立即尝试非阻塞 write，
    // 绝大多数场景下可一次性发完，省去下一轮 poll(POLLOUT) 的系统调用往返。
    if (!conn->want_close && !conn->outgoing.empty()) {
        conn->want_write = true;
        handle_write(conn);
    }
}

void EventLoop::process_requests(Conn* conn) {
    while (!conn->want_close && conn->outgoing.size() < kOutgoingHighWater) {
        if (!try_one_request(conn)) {
            break;
        }
    }
    if (conn->want_close) {
        return;
    }
    conn->want_write = !conn->outgoing.empty();
    // 背压保护：写缓冲超过高水位时暂停读取新数据，防止慢客户端持续灌入撑爆内存。
    if (conn->outgoing.size() >= kOutgoingHighWater) {
        conn->want_read = false;
    }
}

bool EventLoop::try_one_request(Conn* conn) {
    FrameDecodeResult decoded = try_decode_frame(conn->incoming);
    if (decoded.status == ParseStatus::kNeedMore) {
        return false;
    }
    if (decoded.status == ParseStatus::kError) {
        if (decoded.error_msg.empty()) {
            log_warn("protocol decode error");
        } else {
            log_warn(std::string_view(decoded.error_msg));
        }
        conn->want_close = true;
        return false;
    }

    std::string response;
    if (handler_) {
        handler_(decoded.payload, response);
    }

    if (response.size() > kMaxMsgSize) {
        log_error("response payload exceeds kMaxMsgSize");
        conn->want_close = true;
        return false;
    }

    encode_frame(conn->outgoing, response);
    return true;
}

void EventLoop::handle_write(Conn* conn) {
    if (conn->outgoing.empty()) {
        conn->want_write = false;
        conn->want_read = true;
        return;
    }

    ssize_t rv = 0;
    do {
        rv = ::write(conn->fd, conn->outgoing.data(), conn->outgoing.size());
    } while (rv < 0 && errno == EINTR);

    if (rv < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            // 内核发送缓冲已满，等待下一轮 POLLOUT 再继续刷出。
            conn->want_write = true;
            return;
        }
        log_errno("write() error");
        conn->want_close = true;
        return;
    }

    conn->outgoing.consume(static_cast<size_t>(rv));

    // 若之前因背压暂停了解包，且此刻写缓冲已回落到高水位以下，
    // 需立即继续消化 incoming 中已到达的 pipelined 请求，防止数据滞留死锁。
    if (!conn->want_close && !conn->incoming.empty() &&
        conn->outgoing.size() < kOutgoingHighWater) {
        process_requests(conn);
    }

    if (conn->want_close) {
        return;
    }

    if (conn->outgoing.empty()) {
        // 写缓冲已清空：必须关闭 want_write，避免水平触发 POLLOUT 导致 CPU 100% 空转。
        conn->want_write = false;
        conn->want_read = true;
    } else {
        conn->want_write = true;
        conn->want_read = (conn->outgoing.size() < kOutgoingHighWater);
    }
}

}  // namespace myredis
