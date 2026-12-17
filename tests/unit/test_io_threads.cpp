// ============================================================================
// Stage 4 单元测试：Redis 6.0 风格 IoThreadPool（src/net/io_thread_pool.{hpp,cpp}）
//
// 校验核心不变式与并发边界：
//   1. init(1) 单线程内联模式：空队列 / 1 个 / 20 个连接均精确执行 1 次
//   2. init(4) 阈值内联与并行分片：1 / 3 / 4 / 100 个连接连续 50 轮不漏不重
//   3. 休眠后唤醒（验证 Dekker seq_cst 协议零丢唤醒）：静置 15ms 后连续派发 20 轮无死锁
//   4. stop() 幂等调用与反复 init/stop 无泄漏（配合 ASan 验证）
// ============================================================================

#include "net/conn.hpp"
#include "net/io_thread_pool.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr size_t kMaxSlots = 128;
std::array<std::atomic<int>, kMaxSlots> g_counts;

constexpr const char *kHint =
    "提示：请检查 src/net/io_thread_pool.cpp [Stage 4] 的分片派发与唤醒逻辑。";

struct TestFailure {
    std::string message;
};

void fail_test(const char *case_name, int line, const std::string &detail) {
    std::ostringstream oss;
    oss << "[FAIL] test_io_threads :: " << case_name << " (line " << line << ")\n"
        << "  原因: " << detail << "\n"
        << "  " << kHint;
    throw TestFailure{oss.str()};
}

#define CHECK_TRUE(case_name, cond, detail_expr)          \
    do {                                                  \
        if (!(cond)) {                                    \
            std::ostringstream _oss;                      \
            _oss << detail_expr;                          \
            fail_test((case_name), __LINE__, _oss.str()); \
        }                                                 \
    } while (0)

void reset_counts(size_t n) {
    for (size_t i = 0; i < n; ++i) {
        g_counts[i].store(0, std::memory_order_relaxed);
    }
}

void inc_task(Conn *c) {
    g_counts[static_cast<size_t>(c->fd)].fetch_add(1, std::memory_order_relaxed);
}

std::vector<Conn *> make_ptrs(std::vector<Conn> &storage, size_t n) {
    storage.clear();
    storage.resize(n);
    std::vector<Conn *> ptrs;
    ptrs.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        storage[i].fd = static_cast<int>(i);
        ptrs.push_back(&storage[i]);
    }
    return ptrs;
}

void test_single_thread_mode() {
    IoThreadPool pool;
    pool.init(1);
    CHECK_TRUE("single_thread_mode", pool.num_threads() == 1, "init(1) 后线程数应为 1");

    std::vector<Conn> storage;
    std::vector<Conn *> empty;
    pool.dispatch(empty, &inc_task);

    for (size_t n : {size_t{1}, size_t{20}}) {
        reset_counts(n);
        auto ptrs = make_ptrs(storage, n);
        pool.dispatch(ptrs, &inc_task);
        for (size_t i = 0; i < n; ++i) {
            const int got = g_counts[i].load(std::memory_order_relaxed);
            CHECK_TRUE("single_thread_mode", got == 1, "n=" << n << " idx=" << i << " 执行次数=" << got);
        }
    }
}

void test_parallel_dispatch_exact_once() {
    IoThreadPool pool;
    pool.init(4);
    CHECK_TRUE("parallel_dispatch", pool.num_threads() == 4, "init(4) 后线程数应为 4");

    std::vector<Conn> storage;
    for (size_t n : {size_t{1}, size_t{3}, size_t{4}, size_t{100}}) {
        auto ptrs = make_ptrs(storage, n);
        reset_counts(n);
        constexpr int kRounds = 50;
        for (int r = 0; r < kRounds; ++r) {
            pool.dispatch(ptrs, &inc_task);
        }
        for (size_t i = 0; i < n; ++i) {
            const int got = g_counts[i].load(std::memory_order_relaxed);
            CHECK_TRUE("parallel_dispatch",
                       got == kRounds,
                       "n=" << n << " idx=" << i << " 预期=" << kRounds << " 实际=" << got);
        }
    }
}

void test_sleep_and_wakeup() {
    IoThreadPool pool;
    pool.init(4);

    std::vector<Conn> storage;
    auto ptrs = make_ptrs(storage, 64);
    reset_counts(64);

    // 先跑一轮，再静置 15ms 让辅助线程进入 cv.wait 休眠，验证 Dekker seq_cst 唤醒不丢信号
    pool.dispatch(ptrs, &inc_task);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    constexpr int kExtraRounds = 20;
    for (int r = 0; r < kExtraRounds; ++r) {
        pool.dispatch(ptrs, &inc_task);
        if (r == 5 || r == 12) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    for (size_t i = 0; i < 64; ++i) {
        const int got = g_counts[i].load(std::memory_order_relaxed);
        CHECK_TRUE("sleep_and_wakeup",
                   got == 1 + kExtraRounds,
                   "休眠唤醒后 idx=" << i << " 预期=" << (1 + kExtraRounds) << " 实际=" << got);
    }

    // 幂等 stop 与再次 init/stop
    pool.stop();
    pool.stop();
    CHECK_TRUE("sleep_and_wakeup", pool.num_threads() == 1, "stop() 后 num_threads 应回到 1");
    pool.init(2);
    reset_counts(16);
    auto ptrs2 = make_ptrs(storage, 16);
    pool.dispatch(ptrs2, &inc_task);
    for (size_t i = 0; i < 16; ++i) {
        CHECK_TRUE("sleep_and_wakeup",
                   g_counts[i].load(std::memory_order_relaxed) == 1,
                   "重建线程池后任务执行异常 idx=" << i);
    }
    pool.stop();
}

} // namespace

int main() {
    try {
        test_single_thread_mode();
        test_parallel_dispatch_exact_once();
        test_sleep_and_wakeup();
        std::cout << "[PASS] test_io_threads 全部 3 组用例通过！\n";
        return 0;
    } catch (const TestFailure &e) {
        std::cerr << e.message << "\n";
        return 1;
    }
}
