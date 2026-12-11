#include "runtime/thread_pool.hpp"

// ============================================================================
// Ch.14 POSIX 线程池实现区（手写 TODO 骨架）
//
// 推荐先在文件内编写静态线程入口函数：
//   static void *worker(void *arg)
//   工作循环关键不变式与防踩坑清单：
//     1. 进入临界区：pthread_mutex_lock(&tp->mu);
//     2. 等待条件成立：必须使用 while (tp->queue.empty() && !tp->stop) 循环调用
//        pthread_cond_wait(&tp->not_empty, &tp->mu)，严禁写成 if！
//        原因：POSIX 条件变量可能发生虚假唤醒（spurious wakeup），也可能多个线程被同时唤醒后
//        队列已被先抢到锁的线程取空。
//     3. 优雅退出条件：当 tp->queue.empty() && tp->stop 时，解锁并 break 退出线程循环
//        （注意：只有队列为空且 stop == true 才退出，确保已投递但尚未消费的任务全部执行完毕、不丢任务）。
//     4. 锁外执行任务：从 tp->queue.front() 取出 Work 并 pop_front() 后，立即调用
//        pthread_mutex_unlock(&tp->mu)，再执行 w.f(w.arg)！
//        踩坑提醒：若在持锁期间执行 w.f(w.arg)，多线程会退化成串行执行，且可能阻塞主线程投递任务。
//
// 验收命令：
//   cmake --build build && ./build/test_thread_pool
//   python3 tests/test_redis.py --chapter 14
// ============================================================================

void thread_pool_init(ThreadPool *tp, size_t num_threads) {
    // [Ch.14 TODO]
    // 1. 断言 num_threads > 0；
    // 2. 调用 pthread_mutex_init(&tp->mu, nullptr) 与 pthread_cond_init(&tp->not_empty, nullptr)
    //    （校验返回值为 0）；
    // 3. 初始化 tp->stop = false, tp->initialized = true，并调整 tp->threads.resize(num_threads)；
    // 4. 循环调用 pthread_create(&tp->threads[i], nullptr, &worker, tp) 创建工作线程。
    (void)tp;
    (void)num_threads;
}

void thread_pool_queue(ThreadPool *tp, void (*f)(void *), void *arg) {
    // [Ch.14 TODO]
    // 1. 加锁 pthread_mutex_lock(&tp->mu)；
    // 2. 将 Work{f, arg} 压入 tp->queue 队尾；
    // 3. 调用 pthread_cond_signal(&tp->not_empty) 唤醒一个等待中的工作线程；
    // 4. 解锁 pthread_mutex_unlock(&tp->mu)。
    (void)tp;
    (void)f;
    (void)arg;
}

void thread_pool_destroy(ThreadPool *tp) {
    // [Ch.14 TODO - 简历工程加分项：优雅停机 & ASan 零泄漏]
    // 1. 若 !tp->initialized，直接返回（保证幂等，防止未初始化就析构崩溃）；
    // 2. 加锁置 tp->stop = true，调用 pthread_cond_broadcast(&tp->not_empty) 唤醒【全部】工作线程
    //    （踩坑提醒：这里必须用 broadcast 而不是 signal，否则其余线程会永远沉睡导致 pthread_join 死锁！），
    //    然后解锁；
    // 3. 遍历 tp->threads，对每个线程调用 pthread_join(t, nullptr) 等待其处理完余留任务并退出；
    // 4. 依次调用 pthread_cond_destroy(&tp->not_empty) 和 pthread_mutex_destroy(&tp->mu)；
    // 5. 清空 tp->threads，重置 tp->initialized = false、tp->stop = false。
    (void)tp;
}
