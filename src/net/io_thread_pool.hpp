#pragma once

#include <cstddef>
#include <memory>
#include <vector>

// ============================================================================
// Stage 4：Redis 6.0 风格 I/O 线程池（IoThreadPool）
//
// 核心思路：
//   - 每轮事件循环把就绪连接的 read() / write() 系统调用拆成三步：
//       Phase A：多个 I/O 线程并行从各自连接的 socket 读数据进 Conn::incoming；
//       Phase B：主线程独自顺序解析并执行 KVStore 命令（完全无锁，零并发 bug）；
//       Phase C：多个 I/O 线程并行把各自连接的 Conn::outgoing 写回 socket。
//   - 并发安全性：每个 Conn* 在同一轮内只会被分配给【唯一一个】线程，互不重叠；
//   - 低负载零开销：num_threads <= 1 或本轮待处理连接数小于阈值时直接在主线程执行。
// ============================================================================

struct Conn;

using IoTaskFn = void (*)(Conn *);

class IoThreadPool {
public:
    IoThreadPool();
    ~IoThreadPool();

    IoThreadPool(const IoThreadPool &) = delete;
    IoThreadPool &operator=(const IoThreadPool &) = delete;

    // 初始化 I/O 线程池；num_threads 为总线程数（含主线程自身），<= 1 时不创建辅助线程
    void init(size_t num_threads);

    // 幂等唤醒并回收全部辅助线程
    void stop();

    // 返回当前总 I/O 线程数（含主线程）
    size_t num_threads() const noexcept {
        return num_threads_;
    }

    // 同步派发一批互不重叠的连接任务给所有 I/O 线程并行执行，等全部完成后返回
    void dispatch(const std::vector<Conn *> &conns, IoTaskFn fn);

private:
    struct WorkerSlot;
    static void worker_main(WorkerSlot *slot);

    std::vector<std::unique_ptr<WorkerSlot>> helpers_; // 下标对应辅助线程 1..num_threads_-1
    size_t num_threads_ = 1;
    size_t threshold_ = 4; // 连接数低于此阈值时直接在主线程内联执行，避免同步开销
};
