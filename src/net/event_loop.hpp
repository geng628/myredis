#pragma once

#include <csignal>
#include <cstdint>
#include <string>
#include <vector>

#include "common/common.hpp"
#include "ds/dlist.hpp"
#include "net/io_thread_pool.hpp"
#include "net/poller.hpp"

// ============================================================================
// 单线程非阻塞事件循环（Stage 2：基于跨平台 Poller）
//
// 设计原则：
//   - 通过 Poller 抽象在 macOS 使用 kqueue、Linux 使用 epoll（其他 POSIX 兜底 poll），
//     将事件等待开销从 O(总连接数) 降至 O(活跃连接数)；
//   - 通过 IProtocol 解耦协议解析，通过 KVStore 接入存储与 TTL 引擎；
//   - 内置 self-pipe 唤醒通道，确保 SIGINT / SIGTERM 下安全退出且无内存泄漏。
// ============================================================================

struct Conn;
class IProtocol;
class KVStore;

// 服务端监听与超时配置
struct ServerConfig {
    std::string host = "127.0.0.1";
    uint16_t port = 1234;
    uint64_t idle_timeout_ms = k_default_idle_timeout_ms;
    size_t io_threads = 1; // 总 I/O 线程数（含主线程，默认 1 保持纯单线程零开销）
};

class EventLoop {
public:
    EventLoop(ServerConfig config, IProtocol &protocol, KVStore &store);
    ~EventLoop();

    EventLoop(const EventLoop &) = delete;
    EventLoop &operator=(const EventLoop &) = delete;

    // 创建非阻塞监听 socket、设置 SO_REUSEADDR、bind 并 listen；失败返回 false
    bool init();

    // 进入主事件循环，直到 stop() 被调用或发生不可恢复错误
    void run();

    // 请求优雅退出（async-signal-safe，可在信号处理函数中直接调用）
    void stop();

    // 返回当前生效的 I/O 多路复用后端名称（"kqueue" / "epoll" / "poll"）
    const char *poller_name() const noexcept;

    // 返回当前总 I/O 线程数（含主线程）
    size_t io_threads() const noexcept;

private:
    static void do_read_io(Conn *conn);
    static void do_write_io(Conn *conn);
    void process_conn_requests(Conn *conn);
    void finalize_conn(Conn *conn, uint8_t ready, bool did_io);
    void dispatch_fired_single(const std::vector<FiredEvent> &fired_events,
                               bool &wakeup_ready,
                               bool &accept_ready);
    void dispatch_fired_threaded(const std::vector<FiredEvent> &fired_events,
                                 bool &wakeup_ready,
                                 bool &accept_ready);

    void sync_events(Conn *conn);
    void handle_accept();
    void handle_read(Conn *conn);
    void handle_write(Conn *conn);
    void conn_destroy(Conn *conn);

    // 计算距离最近一个定时器的剩余毫秒数（-1 表示无定时器）
    int32_t next_timer_ms() const;

    // 处理到期的空闲连接（Ch.12）与过期键（Ch.13）
    void process_timers();

    void drain_wakeup_pipe();
    void cleanup();

    ServerConfig config_;
    IProtocol &protocol_;
    KVStore &store_;

    // 监听 socket 文件描述符（只接受新连接，不直接读写业务数据）
    int listen_fd_ = -1;

    // self-pipe 唤醒管道：[0] 为读端（加入 poll 监听），[1] 为写端（供 stop() 写入 1 字节唤醒）
    int wakeup_pipe_[2] = {-1, -1};

    // 跨平台 I/O 多路复用器及其内部 fd 已注册事件掩码
    Poller poller_;
    uint8_t listen_watched_ = kPollNone;
    uint8_t wakeup_watched_ = kPollNone;

    // 退出请求标志：sig_atomic_t 是 C/POSIX 标准唯一保证在异步信号上下文中读写原子的整型，
    // 配合 volatile 防止编译器把循环条件优化成死循环
    volatile sig_atomic_t stop_requested_ = 0;

    // 以 fd 为下标的扁平连接映射表：
    // POSIX 总是优先分配最小的非负空闲整数作为 fd，因此直接用 vector 按下标索引即可
    // 实现 O(1) 查找且零哈希冲突开销，比 std::unordered_map 更轻量
    std::vector<Conn *> fd2conn_;

    // Ch.12 空闲连接双向循环链表哨兵节点：
    // 每次连接活跃时将其移动到链表尾部，因此链表天然按 last_active_ms 升序排列——
    // 队头（idle_list_.next）永远是最久未活跃的连接，检查超时仅需 O(1)
    DList idle_list_{};

    // Stage 3 时钟缓存：每轮 Poller::wait() 返回后刷新一次，避免热循环中反复调用 clock_gettime
    uint64_t now_ms_ = 0;

    // Stage 4 Redis 6.0 风格多线程 I/O 线程池及跨轮复用的批处理队列
    IoThreadPool io_pool_;
    std::vector<Conn *> active_conns_;
    std::vector<Conn *> read_queue_;
    std::vector<Conn *> write_queue_;
};
