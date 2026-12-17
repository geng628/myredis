#include "net/poller.hpp"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

#if defined(__APPLE__) || defined(__FreeBSD__)
#include <fcntl.h>
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/epoll.h>
#else
#include <poll.h>
#endif

namespace {

constexpr size_t kInitialEventsCap = 256;
constexpr size_t kMaxEventsCap = 65536;

#if defined(__APPLE__) || defined(__FreeBSD__)
void set_cloexec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}
#endif

} // namespace

// ============================================================================
// 后端 A：macOS / FreeBSD kqueue
// ============================================================================
#if defined(__APPLE__) || defined(__FreeBSD__)

struct Poller::Impl {
    int kq = -1;
    std::vector<struct kevent> changes;
    std::vector<struct kevent> raw_events;

    ~Impl() {
        close();
    }

    bool init() {
        close();
        kq = ::kqueue();
        if (kq < 0) {
            std::fprintf(stderr, "[poller] kqueue() 失败: %s\n", std::strerror(errno));
            return false;
        }
        set_cloexec(kq);
        changes.reserve(kInitialEventsCap);
        raw_events.resize(kInitialEventsCap);
        return true;
    }

    void close() {
        if (kq >= 0) {
            ::close(kq);
            kq = -1;
        }
        changes.clear();
        raw_events.clear();
    }

    bool flush_changes(bool ignore_enoent) {
        if (changes.empty()) {
            return true;
        }
        int rv = 0;
        do {
            rv = ::kevent(kq,
                          changes.data(),
                          static_cast<int>(changes.size()),
                          nullptr,
                          0,
                          nullptr);
        } while (rv < 0 && errno == EINTR);

        changes.clear();
        if (rv < 0) {
            if (ignore_enoent && (errno == ENOENT || errno == EBADF)) {
                return true;
            }
            std::fprintf(stderr, "[poller] kevent(flush) 失败: %s\n", std::strerror(errno));
            return false;
        }
        return true;
    }

    bool update(int fd, uint8_t old_mask, uint8_t new_mask) {
        if (kq < 0) {
            return false;
        }
        if (old_mask == new_mask) {
            return true;
        }

        auto push_ev = [&](int16_t filter, uint16_t flags) {
            struct kevent ev{};
            EV_SET(&ev, static_cast<uintptr_t>(fd), filter, flags, 0, 0, nullptr);
            changes.push_back(ev);
        };

        if ((new_mask & kPollRead) && !(old_mask & kPollRead)) {
            push_ev(EVFILT_READ, EV_ADD | EV_ENABLE);
        } else if (!(new_mask & kPollRead) && (old_mask & kPollRead)) {
            push_ev(EVFILT_READ, EV_DELETE);
        }

        if ((new_mask & kPollWrite) && !(old_mask & kPollWrite)) {
            push_ev(EVFILT_WRITE, EV_ADD | EV_ENABLE);
        } else if (!(new_mask & kPollWrite) && (old_mask & kPollWrite)) {
            push_ev(EVFILT_WRITE, EV_DELETE);
        }

        // 限制暂存变更列表长度，防止单轮批量建连/切换时积累过大
        if (changes.size() >= kInitialEventsCap) {
            return flush_changes(false);
        }
        return true;
    }

    void remove(int fd, uint8_t old_mask) {
        if (kq < 0 || old_mask == kPollNone) {
            return;
        }
        // 先刷盘此前积攒的变更（避免待删除 fd 在 changes 里仍排在后面触发乱序），
        // 再立即同步 EV_DELETE，确保随后 ::close(fd) + 新建 fd 复用时零竞态。
        (void)flush_changes(true);

        auto delete_filter = [&](int16_t filter) {
            struct kevent ev{};
            EV_SET(&ev, static_cast<uintptr_t>(fd), filter, EV_DELETE, 0, 0, nullptr);
            int rv = 0;
            do {
                rv = ::kevent(kq, &ev, 1, nullptr, 0, nullptr);
            } while (rv < 0 && errno == EINTR);
            (void)rv; // 忽略 ENOENT/EBADF（例如已随旧状态移除）
        };

        if (old_mask & kPollRead) {
            delete_filter(EVFILT_READ);
        }
        if (old_mask & kPollWrite) {
            delete_filter(EVFILT_WRITE);
        }
    }

    int wait(int32_t timeout_ms, std::vector<FiredEvent> &out) {
        out.clear();
        if (kq < 0) {
            errno = EBADF;
            return -1;
        }
        if (raw_events.empty()) {
            raw_events.resize(kInitialEventsCap);
        }

        struct timespec ts{};
        const struct timespec *ts_ptr = nullptr;
        if (timeout_ms >= 0) {
            ts.tv_sec = timeout_ms / 1000;
            ts.tv_nsec = static_cast<long>(timeout_ms % 1000) * 1000000L;
            ts_ptr = &ts;
        }

        // 将暂存的 changelist 随本次 wait 一并提交，减少一次系统调用
        const int nchanges = static_cast<int>(changes.size());
        const struct kevent *changelist = nchanges > 0 ? changes.data() : nullptr;
        const int rv = ::kevent(kq,
                                changelist,
                                nchanges,
                                raw_events.data(),
                                static_cast<int>(raw_events.size()),
                                ts_ptr);
        changes.clear();

        if (rv < 0) {
            if (errno == EINTR) {
                return 0;
            }
            return -1;
        }

        out.reserve(static_cast<size_t>(rv));
        for (int i = 0; i < rv; ++i) {
            const struct kevent &ev = raw_events[static_cast<size_t>(i)];
            if (ev.flags & EV_ERROR) {
                if (ev.data == 0 || ev.data == ENOENT || ev.data == EBADF) {
                    continue;
                }
                std::fprintf(stderr,
                             "[poller] kevent 返回 EV_ERROR (fd=%d, err=%s)\n",
                             static_cast<int>(ev.ident),
                             std::strerror(static_cast<int>(ev.data)));
                continue;
            }

            uint8_t mask = kPollNone;
            if (ev.filter == EVFILT_READ) {
                mask |= kPollRead;
            } else if (ev.filter == EVFILT_WRITE) {
                mask |= kPollWrite;
            }
            if (ev.flags & EV_EOF) {
                mask |= kPollHup;
                // 在 kqueue 中，socket 错误通常通过 EV_EOF + fflags(errno) 上报
                if (ev.fflags != 0) {
                    mask |= kPollErr;
                }
            }
            if (mask != kPollNone) {
                out.push_back(FiredEvent{static_cast<int>(ev.ident), mask});
            }
        }

        // 若单次事件数组被完全打满，按 2 倍动态扩容（封顶 65536）
        if (static_cast<size_t>(rv) == raw_events.size() && raw_events.size() < kMaxEventsCap) {
            raw_events.resize(std::min(raw_events.size() * 2, kMaxEventsCap));
        }
        return static_cast<int>(out.size());
    }

    static const char *name() noexcept {
        return "kqueue";
    }
};

// ============================================================================
// 后端 B：Linux epoll
// ============================================================================
#elif defined(__linux__)

struct Poller::Impl {
    int epfd = -1;
    std::vector<struct epoll_event> raw_events;

    ~Impl() {
        close();
    }

    bool init() {
        close();
        epfd = ::epoll_create1(EPOLL_CLOEXEC);
        if (epfd < 0) {
            std::fprintf(stderr, "[poller] epoll_create1() 失败: %s\n", std::strerror(errno));
            return false;
        }
        raw_events.resize(kInitialEventsCap);
        return true;
    }

    void close() {
        if (epfd >= 0) {
            ::close(epfd);
            epfd = -1;
        }
        raw_events.clear();
    }

    static uint32_t to_epoll_mask(uint8_t mask) {
        uint32_t ev = 0;
        if (mask & kPollRead) {
            ev |= EPOLLIN;
        }
        if (mask & kPollWrite) {
            ev |= EPOLLOUT;
        }
        return ev;
    }

    bool update(int fd, uint8_t old_mask, uint8_t new_mask) {
        if (epfd < 0) {
            return false;
        }
        if (old_mask == new_mask) {
            return true;
        }
        if (new_mask == kPollNone) {
            if (::epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr) < 0 && errno != ENOENT) {
                std::fprintf(stderr, "[poller] epoll_ctl(DEL) 失败: %s\n", std::strerror(errno));
                return false;
            }
            return true;
        }
        struct epoll_event ev{};
        ev.events = to_epoll_mask(new_mask);
        ev.data.fd = fd;
        const int op = (old_mask == kPollNone) ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
        if (::epoll_ctl(epfd, op, fd, &ev) < 0) {
            std::fprintf(stderr, "[poller] epoll_ctl(%s) 失败: %s\n",
                         op == EPOLL_CTL_ADD ? "ADD" : "MOD",
                         std::strerror(errno));
            return false;
        }
        return true;
    }

    void remove(int fd, uint8_t old_mask) {
        if (epfd < 0 || old_mask == kPollNone) {
            return;
        }
        (void)::epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);
    }

    int wait(int32_t timeout_ms, std::vector<FiredEvent> &out) {
        out.clear();
        if (epfd < 0) {
            errno = EBADF;
            return -1;
        }
        if (raw_events.empty()) {
            raw_events.resize(kInitialEventsCap);
        }

        const int rv = ::epoll_wait(epfd,
                                    raw_events.data(),
                                    static_cast<int>(raw_events.size()),
                                    timeout_ms);
        if (rv < 0) {
            if (errno == EINTR) {
                return 0;
            }
            return -1;
        }

        out.reserve(static_cast<size_t>(rv));
        for (int i = 0; i < rv; ++i) {
            const uint32_t rev = raw_events[static_cast<size_t>(i)].events;
            uint8_t mask = kPollNone;
            if (rev & EPOLLIN) {
                mask |= kPollRead;
            }
            if (rev & EPOLLOUT) {
                mask |= kPollWrite;
            }
            if (rev & EPOLLERR) {
                mask |= kPollErr;
            }
            if (rev & (EPOLLHUP | EPOLLRDHUP)) {
                mask |= kPollHup;
            }
            if (mask != kPollNone) {
                out.push_back(FiredEvent{raw_events[static_cast<size_t>(i)].data.fd, mask});
            }
        }

        if (static_cast<size_t>(rv) == raw_events.size() && raw_events.size() < kMaxEventsCap) {
            raw_events.resize(std::min(raw_events.size() * 2, kMaxEventsCap));
        }
        return static_cast<int>(out.size());
    }

    static const char *name() noexcept {
        return "epoll";
    }
};

// ============================================================================
// 后端 C：通用 POSIX poll 兜底
// ============================================================================
#else

struct Poller::Impl {
    std::vector<struct pollfd> fds;

    bool init() {
        fds.clear();
        return true;
    }

    void close() {
        fds.clear();
    }

    static short to_poll_mask(uint8_t mask) {
        short ev = 0;
        if (mask & kPollRead) {
            ev |= POLLIN;
        }
        if (mask & kPollWrite) {
            ev |= POLLOUT;
        }
        return ev;
    }

    bool update(int fd, uint8_t old_mask, uint8_t new_mask) {
        if (old_mask == new_mask) {
            return true;
        }
        auto it = std::find_if(fds.begin(), fds.end(), [fd](const struct pollfd &p) {
            return p.fd == fd;
        });
        if (new_mask == kPollNone) {
            if (it != fds.end()) {
                *it = fds.back();
                fds.pop_back();
            }
            return true;
        }
        if (it == fds.end()) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = to_poll_mask(new_mask);
            fds.push_back(pfd);
        } else {
            it->events = to_poll_mask(new_mask);
        }
        return true;
    }

    void remove(int fd, uint8_t old_mask) {
        if (old_mask == kPollNone) {
            return;
        }
        (void)update(fd, old_mask, kPollNone);
    }

    int wait(int32_t timeout_ms, std::vector<FiredEvent> &out) {
        out.clear();
        const int rv = ::poll(fds.empty() ? nullptr : fds.data(),
                              static_cast<nfds_t>(fds.size()),
                              timeout_ms);
        if (rv < 0) {
            if (errno == EINTR) {
                return 0;
            }
            return -1;
        }
        if (rv == 0) {
            return 0;
        }
        out.reserve(static_cast<size_t>(rv));
        for (const struct pollfd &p : fds) {
            if (p.revents == 0) {
                continue;
            }
            uint8_t mask = kPollNone;
            if (p.revents & POLLIN) {
                mask |= kPollRead;
            }
            if (p.revents & POLLOUT) {
                mask |= kPollWrite;
            }
            if (p.revents & (POLLERR | POLLNVAL)) {
                mask |= kPollErr;
            }
            if (p.revents & POLLHUP) {
                mask |= kPollHup;
            }
            if (mask != kPollNone) {
                out.push_back(FiredEvent{p.fd, mask});
            }
        }
        return static_cast<int>(out.size());
    }

    static const char *name() noexcept {
        return "poll";
    }
};

#endif

Poller::Poller() : impl_(std::make_unique<Impl>()) {}
Poller::~Poller() = default;

bool Poller::init() {
    return impl_->init();
}

void Poller::close() {
    impl_->close();
}

bool Poller::update(int fd, uint8_t old_mask, uint8_t new_mask) {
    return impl_->update(fd, old_mask, new_mask);
}

void Poller::remove(int fd, uint8_t old_mask) {
    impl_->remove(fd, old_mask);
}

int Poller::wait(int32_t timeout_ms, std::vector<FiredEvent> &out) {
    return impl_->wait(timeout_ms, out);
}

const char *Poller::backend_name() const noexcept {
    return Impl::name();
}
