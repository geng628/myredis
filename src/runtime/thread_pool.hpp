#pragma once

#include <cstddef>
#include <deque>
#include <pthread.h>
#include <vector>

// ============================================================================
// Ch.14 POSIX 线程池（用于大容器后台异步销毁，避免阻塞单线程事件循环）
//
// 教程对应：https://docs.hanzel.top/redis/ 第 14 章
//
// 核心设计理念：
//   当客户端 DEL 一个包含成千上万个成员的超大 ZSet 时，逐个 free(ZNode) 可能耗时数毫秒
//   甚至数十毫秒，直接导致单线程事件循环卡顿。
//   解决思路：主线程只负责在 O(1) 内将 Entry 从主哈希表与 TTL 堆摘除（切断所有共享引用），
//   再将耗时的“内存回收任务”投递给后台线程池异步执行，既消除延迟毛刺，又无需给主存储加锁。
//
// 面试高频考点：
//   - 对应真实 Redis 4.0 引入的 UNLINK / Lazy Free 机制：把大 Key 的 O(N) 析构从主事件循环剥离。
//   - 典型生产者-消费者模型：用 while 配合 pthread_cond_wait 防虚假唤醒；取任务后先解锁再执行回调；
//     停机时用 pthread_cond_broadcast 而非 signal，防止工作线程永久挂起导致 join 死锁。
// ============================================================================

struct Work {
    void (*f)(void *) = nullptr; // 任务回调函数指针（在工作线程中锁外执行）
    void *arg = nullptr;         // 传递给回调函数的上下文参数（例如待异步释放的 Entry*）
};

struct ThreadPool {
    std::vector<pthread_t> threads; // 工作线程句柄列表
    std::deque<Work> queue;         // FIFO 异步任务队列（受互斥锁 mu 保护）
    pthread_mutex_t mu{};           // 保护 queue 与 stop 状态的 POSIX 互斥锁
    pthread_cond_t not_empty{};     // 任务队列非空或准备停机时唤醒工作线程的条件变量
    bool initialized = false;       // 标记线程池是否已成功初始化，用于析构时保证幂等安全
    bool stop = false;              // 优雅停机标志：置 true 后工作线程消费完余留任务即退出
};

// 初始化互斥锁、条件变量并启动 num_threads 个工作线程
void thread_pool_init(ThreadPool *tp, size_t num_threads);

// 向任务队列尾投递一个异步任务并唤醒工作线程
void thread_pool_queue(ThreadPool *tp, void (*f)(void *), void *arg);

// [简历工程加分项] 优雅关闭线程池：等待已入队任务全部执行完毕，join 所有线程并销毁同步原语
// 说明：原教程让工作线程随进程结束而退出；实现本函数可在单元测试与 ASan/UBSan 下实现零资源泄漏
void thread_pool_destroy(ThreadPool *tp);
