#include "net/io_thread_pool.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace {

// 混合自旋参数（基于 Stage 4 sample 实测调优）：
//   - 初版在自旋中调用 std::this_thread::yield() 会触发 macOS swtch_pri 内核陷阱（1739 采样）；
//   - 改用 CPU 级 yield/pause 指令完成微秒级等待，仅在极端 OS 抢占时作为兜底安全阀 yield。
constexpr int kWorkerSpinLimit = 100000;
constexpr int kWaitYieldStart = 200000;
constexpr int kYieldStride = 1024;

inline void cpu_relax() noexcept {
#if defined(__aarch64__) || defined(_M_ARM64)
    __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    __builtin_ia32_pause();
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

} // namespace

// 每个辅助线程独立独占一个 128 字节对齐槽位：
// 覆盖 Apple Silicon 128B 与 x86 64B 缓存行，彻底消除多核轮询相邻原子变量时的伪共享（False Sharing）。
struct alignas(128) IoThreadPool::WorkerSlot {
    std::atomic<uint32_t> pending{0};  // >0 表示本轮任务数；0 表示空闲已完成
    std::atomic<bool> sleeping{false}; // 是否即将/正在条件变量上休眠（配合 seq_cst 构成 Dekker 协议）
    std::atomic<bool> stop{false};     // 停机请求标志
    IoTaskFn fn = nullptr;
    std::vector<Conn *> tasks;
    std::mutex mu;
    std::condition_variable cv;
    std::thread thread;
};

void IoThreadPool::worker_main(WorkerSlot *slot) {
    while (true) {
        // 1. 忙等快路径：连续高负载下无需进入内核休眠/唤醒，避免数微秒至数十微秒调度抖动
        bool has_work = false;
        for (int spin = 0; spin < kWorkerSpinLimit; ++spin) {
            if (slot->pending.load(std::memory_order_acquire) > 0 ||
                slot->stop.load(std::memory_order_acquire)) {
                has_work = true;
                break;
            }
            cpu_relax();
        }

        // 2. 空闲休眠慢路径：使用 Dekker seq_cst 顺序一致握手，保证绝不丢失主线程唤醒
        if (!has_work) {
            std::unique_lock<std::mutex> lock(slot->mu);
            slot->sleeping.store(true, std::memory_order_seq_cst);
            slot->cv.wait(lock, [slot] {
                return slot->pending.load(std::memory_order_seq_cst) > 0 ||
                       slot->stop.load(std::memory_order_seq_cst);
            });
            slot->sleeping.store(false, std::memory_order_relaxed);
        }

        const uint32_t pending = slot->pending.load(std::memory_order_acquire);
        if (pending == 0 && slot->stop.load(std::memory_order_acquire)) {
            break;
        }
        if (pending == 0) {
            continue;
        }

        // 3. 锁外执行属于本槽位的连接任务（每个 Conn* 均独占，无任何数据竞争）
        const IoTaskFn fn = slot->fn;
        for (Conn *conn : slot->tasks) {
            fn(conn);
        }
        slot->tasks.clear();
        slot->pending.store(0, std::memory_order_release);
    }
}

IoThreadPool::IoThreadPool() = default;

IoThreadPool::~IoThreadPool() {
    stop();
}

void IoThreadPool::init(size_t num_threads) {
    stop();
    if (num_threads <= 1) {
        num_threads_ = 1;
        threshold_ = 4;
        return;
    }

    num_threads_ = num_threads;
    threshold_ = std::max<size_t>(8, num_threads_ * 2);
    const size_t num_helpers = num_threads_ - 1;
    helpers_.reserve(num_helpers);

    for (size_t i = 0; i < num_helpers; ++i) {
        auto slot = std::make_unique<WorkerSlot>();
        slot->tasks.reserve(64);
        WorkerSlot *raw = slot.get();
        slot->thread = std::thread(worker_main, raw);
        helpers_.push_back(std::move(slot));
    }
}

void IoThreadPool::stop() {
    for (auto &slot : helpers_) {
        {
            std::lock_guard<std::mutex> lock(slot->mu);
            slot->stop.store(true, std::memory_order_seq_cst);
            slot->cv.notify_one();
        }
    }
    for (auto &slot : helpers_) {
        if (slot->thread.joinable()) {
            slot->thread.join();
        }
    }
    helpers_.clear();
    num_threads_ = 1;
    threshold_ = 4;
}

void IoThreadPool::dispatch(const std::vector<Conn *> &conns, IoTaskFn fn) {
    if (conns.empty()) {
        return;
    }

    // 低并发或单线程模式：主线程直接顺序执行，避免线程同步开销倒挂
    if (helpers_.empty() || conns.size() < threshold_) {
        for (Conn *conn : conns) {
            fn(conn);
        }
        return;
    }

    const size_t active_workers = std::min(num_threads_, conns.size());
    const size_t active_helpers = active_workers - 1;

    for (size_t h = 0; h < active_helpers; ++h) {
        helpers_[h]->tasks.clear();
        helpers_[h]->fn = fn;
    }

    // 轮询均匀分片：分片 0 留给主线程，分片 1..active_helpers 分给辅助线程
    for (size_t i = 0; i < conns.size(); ++i) {
        const size_t shard = i % active_workers;
        if (shard != 0) {
            helpers_[shard - 1]->tasks.push_back(conns[i]);
        }
    }

    // 发布任务：先 seq_cst 写 pending，再 seq_cst 读 sleeping，与 worker_main 构成零丢唤醒配对
    for (size_t h = 0; h < active_helpers; ++h) {
        WorkerSlot *slot = helpers_[h].get();
        slot->pending.store(static_cast<uint32_t>(slot->tasks.size()), std::memory_order_seq_cst);
        if (slot->sleeping.load(std::memory_order_seq_cst)) {
            std::lock_guard<std::mutex> lock(slot->mu);
            slot->cv.notify_one();
        }
    }

    // 主线程同步承担分片 0
    for (size_t i = 0; i < conns.size(); i += active_workers) {
        fn(conns[i]);
    }

    // 屏障等待所有参与本轮的辅助线程完成
    for (size_t h = 0; h < active_helpers; ++h) {
        WorkerSlot *slot = helpers_[h].get();
        int spin = 0;
        while (slot->pending.load(std::memory_order_acquire) != 0) {
            cpu_relax();
            if (++spin >= kWaitYieldStart && ((spin & (kYieldStride - 1)) == 0)) {
                std::this_thread::yield();
            }
        }
    }
}
