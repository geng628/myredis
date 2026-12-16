#include "runtime/thread_pool.hpp"

#include <cassert>

namespace {

void *worker(void *arg) {
    auto *tp = static_cast<ThreadPool *>(arg);
    while (true) {
        pthread_mutex_lock(&tp->mu);
        // 必须用 while 防虚假唤醒及多消费者抢锁导致队列再次为空
        while (tp->queue.empty() && !tp->stop) {
            pthread_cond_wait(&tp->not_empty, &tp->mu);
        }
        // 仅当收到停机信号且已入队任务全部清空时才退出，保证不丢任务
        if (tp->queue.empty() && tp->stop) {
            pthread_mutex_unlock(&tp->mu);
            break;
        }
        Work w = tp->queue.front();
        tp->queue.pop_front();
        pthread_mutex_unlock(&tp->mu);

        // 锁外执行任务，避免阻塞主线程投递或其他工作线程消费
        w.f(w.arg);
    }
    return nullptr;
}

} // namespace

void thread_pool_init(ThreadPool *tp, size_t num_threads) {
    assert(tp != nullptr && num_threads > 0);
    int rv = pthread_mutex_init(&tp->mu, nullptr);
    assert(rv == 0);
    rv = pthread_cond_init(&tp->not_empty, nullptr);
    assert(rv == 0);

    tp->stop = false;
    tp->initialized = true;
    tp->threads.resize(num_threads);
    for (size_t i = 0; i < num_threads; ++i) {
        rv = pthread_create(&tp->threads[i], nullptr, &worker, tp);
        assert(rv == 0);
    }
    (void)rv;
}

void thread_pool_queue(ThreadPool *tp, void (*f)(void *), void *arg) {
    assert(tp != nullptr && tp->initialized && f != nullptr);
    pthread_mutex_lock(&tp->mu);
    tp->queue.push_back(Work{f, arg});
    pthread_cond_signal(&tp->not_empty);
    pthread_mutex_unlock(&tp->mu);
}

void thread_pool_destroy(ThreadPool *tp) {
    if (!tp || !tp->initialized) {
        return;
    }
    pthread_mutex_lock(&tp->mu);
    tp->stop = true;
    // 必须用 broadcast 唤醒全部休眠线程，防止部分线程永久沉睡导致 join 死锁
    pthread_cond_broadcast(&tp->not_empty);
    pthread_mutex_unlock(&tp->mu);

    for (pthread_t t : tp->threads) {
        pthread_join(t, nullptr);
    }
    pthread_cond_destroy(&tp->not_empty);
    pthread_mutex_destroy(&tp->mu);

    tp->threads.clear();
    tp->queue.clear();
    tp->initialized = false;
    tp->stop = false;
}
