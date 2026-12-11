// ============================================================================
// Ch.14 单元测试：POSIX 线程池（src/runtime/thread_pool.cpp）
//
// 本测试仅通过公开 API 校验并发调度与优雅销毁行为：
//   1. 初始化 4 个工作线程，并发投递 1000 个原子累加任务
//   2. 调用 thread_pool_destroy 等待全部队列任务执行完毕并回收工作线程
//   3. 校验总计数严格等于 1000，且每个任务编号恰好执行 1 次（不漏不重）
//   4. 重复启停与带计算负载的任务批次校验（配合 ASan 验证零泄漏与无竞争）
// ============================================================================

#include "runtime/thread_pool.hpp"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr const char *kHint =
    "提示：请先完成 src/runtime/thread_pool.cpp [Ch.14] 的手写实现（含 thread_pool_init / thread_pool_queue / thread_pool_destroy）。";

struct TestFailure {
    std::string message;
};

void fail_test(const char *case_name, int line, const std::string &detail) {
    std::ostringstream oss;
    oss << "[FAIL] test_thread_pool :: " << case_name << " (line " << line << ")\n"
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

// 原子计数任务参数：同时持有全局总计数器与当前任务专属槽位计数器，
// 既校验总执行次数不丢任务，也校验每个独立任务恰好执行一次（无重复调度）。
struct CountTaskArg {
    std::atomic<int> *total = nullptr; // 所有任务共享的完成总数
    std::atomic<int> *slot = nullptr;  // 当前任务专属命中次数（预期最终为 1）
};

// 工作线程回调函数：采用 relaxed 原子自增，可见性由 thread_pool_destroy 的 pthread_join 同步保证
void count_task(void *raw) {
    auto *arg = static_cast<CountTaskArg *>(raw);
    arg->slot->fetch_add(1, std::memory_order_relaxed);
    arg->total->fetch_add(1, std::memory_order_relaxed);
}

// 轻量计算任务参数：用于验证并发累加正确性与多线程负载下的优雅退出
struct SumTaskArg {
    uint64_t value = 0;                // 本任务贡献的累加值
    std::atomic<uint64_t> *acc = nullptr; // 共享累加器
};

// 工作线程回调函数：执行少量位运算模拟异步销毁等实际工作负载，再累加到原子结果
void sum_task(void *raw) {
    auto *arg = static_cast<SumTaskArg *>(raw);
    // 轻微计算模拟真实异步工作负载
    uint64_t v = arg->value;
    uint64_t tmp = 0;
    for (uint64_t i = 0; i < 64; ++i) {
        tmp ^= (v + i);
    }
    (void)tmp;
    arg->acc->fetch_add(v, std::memory_order_relaxed);
}

// 用例 1：4 线程执行 1000 个独立计数任务；注意 args 与原子数组在 thread_pool_destroy 之后才析构，
// 保证所有工作线程彻底退出前任务参数内存始终有效、无悬空指针或数据竞争。
void test_1000_atomic_tasks() {
    const char *kCase = "4 线程并发执行 1000 个原子累加任务并优雅销毁";
    constexpr int kNumTasks = 1000;

    std::atomic<int> total{0};
    auto slots = std::make_unique<std::atomic<int>[]>(kNumTasks);
    for (int i = 0; i < kNumTasks; ++i) {
        slots[i].store(0, std::memory_order_relaxed);
    }

    std::vector<CountTaskArg> args(kNumTasks);
    for (int i = 0; i < kNumTasks; ++i) {
        args[static_cast<size_t>(i)] = CountTaskArg{&total, &slots[i]};
    }

    ThreadPool tp;
    thread_pool_init(&tp, 4);
    for (int i = 0; i < kNumTasks; ++i) {
        thread_pool_queue(&tp, &count_task, &args[static_cast<size_t>(i)]);
    }
    thread_pool_destroy(&tp);

    int got_total = total.load(std::memory_order_acquire);
    CHECK_TRUE(kCase, got_total == kNumTasks,
               "所有任务完成后总计数预期为 " << kNumTasks << "，实际为 " << got_total);

    for (int i = 0; i < kNumTasks; ++i) {
        int hits = slots[i].load(std::memory_order_acquire);
        CHECK_TRUE(kCase, hits == 1,
                   "任务编号 #" << i << " 预期恰好执行 1 次，实际执行 " << hits << " 次");
    }

    std::cout << "[PASS] " << kCase << "\n";
}

// 用例 2：验证第二轮带计算负载的 500 任务求和，以及重复调用 thread_pool_destroy 的幂等安全性
void test_second_batch_and_idempotent_destroy() {
    const char *kCase = "第二轮负载累加与重复销毁安全";
    constexpr uint64_t kN = 500;
    std::atomic<uint64_t> acc{0};
    std::vector<SumTaskArg> args(kN);
    uint64_t expected_sum = 0;
    for (uint64_t i = 1; i <= kN; ++i) {
        args[static_cast<size_t>(i - 1)] = SumTaskArg{i, &acc};
        expected_sum += i;
    }

    ThreadPool tp;
    thread_pool_init(&tp, 4);
    for (size_t i = 0; i < kN; ++i) {
        thread_pool_queue(&tp, &sum_task, &args[i]);
    }
    thread_pool_destroy(&tp);
    // 再次调用 destroy 应当幂等安全（不会二次销毁 mutex/cond 或重复 join）
    thread_pool_destroy(&tp);

    uint64_t got_sum = acc.load(std::memory_order_acquire);
    CHECK_TRUE(kCase, got_sum == expected_sum,
               "并发求和结果不匹配，预期 " << expected_sum << "，实际 " << got_sum);

    std::cout << "[PASS] " << kCase << "\n";
}

}  // namespace

int main() {
    std::cout << "=== 运行单元测试：test_thread_pool (Ch.14 POSIX 线程池) ===\n";
    try {
        test_1000_atomic_tasks();
        test_second_batch_and_idempotent_destroy();
    } catch (const TestFailure &ex) {
        std::cerr << ex.message << "\n";
        return 1;
    }
    std::cout << "=== test_thread_pool 全部通过！ ===\n";
    return 0;
}
