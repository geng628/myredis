// ============================================================================
// Stage 2 单元测试：跨平台 Poller（src/net/poller.hpp / poller.cpp）
//
// 使用匿名 pipe() 验证黑盒行为：
//   1. 初始化成功且后端名称符合当前平台（macOS=kqueue / Linux=epoll）
//   2. 空 Poller 调用 wait() 超时返回 0
//   3. 读写事件注册、触发、消费后恢复安静
//   4. 取消监听（update 为 kPollNone / remove）后不再上报
//   5. 对端关闭写端后上报 kPollHup（或 kPollRead | kPollHup）
//   6. remove() + close(fd) 后立即新建 pipe（复用 fd）无报错无串台
// ============================================================================

#include "net/poller.hpp"

#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr const char *kHint =
    "提示：请检查 src/net/poller.cpp [Stage 2] 的事件注册、移除与 wait() 逻辑。";

struct TestFailure {
    std::string message;
};

void fail_test(const char *case_name, int line, const std::string &detail) {
    std::ostringstream oss;
    oss << "[FAIL] test_poller :: " << case_name << " (line " << line << ")\n"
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

struct ScopedPipe {
    int fds[2] = {-1, -1};
    bool open() {
        return ::pipe(fds) == 0;
    }
    void close_read() {
        if (fds[0] >= 0) {
            ::close(fds[0]);
            fds[0] = -1;
        }
    }
    void close_write() {
        if (fds[1] >= 0) {
            ::close(fds[1]);
            fds[1] = -1;
        }
    }
    ~ScopedPipe() {
        close_read();
        close_write();
    }
};

bool has_event(const std::vector<FiredEvent> &evs, int fd, uint8_t mask) {
    for (const FiredEvent &e : evs) {
        if (e.fd == fd && (e.events & mask) != 0) {
            return true;
        }
    }
    return false;
}

void test_init_and_empty_wait() {
    Poller p;
    CHECK_TRUE("init_and_empty_wait", p.init(), "Poller::init() 必须成功");
    const std::string name = p.backend_name();
#if defined(__APPLE__) || defined(__FreeBSD__)
    CHECK_TRUE("init_and_empty_wait", name == "kqueue", "macOS/BSD 后端应为 kqueue，实际=" << name);
#elif defined(__linux__)
    CHECK_TRUE("init_and_empty_wait", name == "epoll", "Linux 后端应为 epoll，实际=" << name);
#endif
    std::vector<FiredEvent> out;
    const int n = p.wait(10, out);
    CHECK_TRUE("init_and_empty_wait", n == 0 && out.empty(), "空 Poller wait(10) 应超时返回 0");
}

void test_read_write_and_remove() {
    Poller p;
    CHECK_TRUE("read_write_and_remove", p.init(), "Poller::init() 失败");

    ScopedPipe pp;
    CHECK_TRUE("read_write_and_remove", pp.open(), "pipe() 创建失败");

    std::vector<FiredEvent> out;
    CHECK_TRUE("read_write_and_remove", p.update(pp.fds[0], kPollNone, kPollRead), "注册读事件失败");
    CHECK_TRUE("read_write_and_remove", p.wait(10, out) == 0, "管道为空时不应触发读事件");

    const char ch = 'X';
    CHECK_TRUE("read_write_and_remove", ::write(pp.fds[1], &ch, 1) == 1, "写入管道失败");
    const int n1 = p.wait(100, out);
    CHECK_TRUE("read_write_and_remove",
               n1 >= 1 && has_event(out, pp.fds[0], kPollRead),
               "写入 1 字节后应触发读事件，实际 n=" << n1);

    char got = 0;
    CHECK_TRUE("read_write_and_remove", ::read(pp.fds[0], &got, 1) == 1 && got == 'X', "读取字节异常");
    CHECK_TRUE("read_write_and_remove", p.wait(10, out) == 0, "读空后不应再触发读事件");

    // 写端应立即可写
    CHECK_TRUE("read_write_and_remove", p.update(pp.fds[1], kPollNone, kPollWrite), "注册写事件失败");
    const int n2 = p.wait(100, out);
    CHECK_TRUE("read_write_and_remove",
               n2 >= 1 && has_event(out, pp.fds[1], kPollWrite),
               "管道写端应立即触发 kPollWrite");

    // 取消写监听 & 移除读监听后再写入，均不应收到事件
    CHECK_TRUE("read_write_and_remove", p.update(pp.fds[1], kPollWrite, kPollNone), "取消写事件失败");
    p.remove(pp.fds[0], kPollRead);
    CHECK_TRUE("read_write_and_remove", ::write(pp.fds[1], &ch, 1) == 1, "二次写入失败");
    CHECK_TRUE("read_write_and_remove", p.wait(15, out) == 0, "移除监听后不应再收到任何事件");
}

void test_hup_and_fd_reuse() {
    Poller p;
    CHECK_TRUE("hup_and_fd_reuse", p.init(), "Poller::init() 失败");

    ScopedPipe p1;
    CHECK_TRUE("hup_and_fd_reuse", p1.open(), "pipe1 创建失败");
    CHECK_TRUE("hup_and_fd_reuse", p.update(p1.fds[0], kPollNone, kPollRead), "注册 pipe1 读失败");

    // 关闭写端应触发 kPollHup（部分平台同时带 kPollRead）
    p1.close_write();
    std::vector<FiredEvent> out;
    const int n1 = p.wait(100, out);
    CHECK_TRUE("hup_and_fd_reuse",
               n1 >= 1 && has_event(out, p1.fds[0], kPollHup | kPollRead),
               "写端关闭后读端应收到 HUP 或 READ，实际 n=" << n1);

    // remove 后立即关闭并新建 pipe（极大概率复用相同 fd 数值）
    p.remove(p1.fds[0], kPollRead);
    p1.close_read();

    ScopedPipe p2;
    CHECK_TRUE("hup_and_fd_reuse", p2.open(), "pipe2 创建失败");
    CHECK_TRUE("hup_and_fd_reuse", p.update(p2.fds[0], kPollNone, kPollRead), "注册 pipe2 读失败");
    CHECK_TRUE("hup_and_fd_reuse", p.wait(10, out) == 0, "新 pipe2 初始为空不应触发事件");

    const char ch = 'Z';
    CHECK_TRUE("hup_and_fd_reuse", ::write(p2.fds[1], &ch, 1) == 1, "写入 pipe2 失败");
    const int n2 = p.wait(100, out);
    CHECK_TRUE("hup_and_fd_reuse",
               n2 >= 1 && has_event(out, p2.fds[0], kPollRead),
               "fd 复用后 pipe2 应正常收到读事件");
    char got = 0;
    CHECK_TRUE("hup_and_fd_reuse", ::read(p2.fds[0], &got, 1) == 1 && got == 'Z', "读取 pipe2 异常");

    p.remove(p2.fds[0], kPollRead);
}

} // namespace

int main() {
    try {
        test_init_and_empty_wait();
        test_read_write_and_remove();
        test_hup_and_fd_reuse();
        std::cout << "[PASS] test_poller 全部 3 组用例通过！\n";
        return 0;
    } catch (const TestFailure &e) {
        std::cerr << e.message << "\n";
        return 1;
    }
}
