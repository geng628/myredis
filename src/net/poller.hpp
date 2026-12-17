#pragma once

#include <cstdint>
#include <memory>
#include <vector>

// ============================================================================
// Stage 2：跨平台 I/O 多路复用抽象（Poller）
//
// 为什么替换 poll()？
//   poll() 每轮循环都要把所有连接（包括大量发呆的空闲连接）重新打包传给内核、
//   返回后再从头扫一遍，耗时 O(总连接数)；
//   kqueue（macOS/BSD）与 epoll（Linux）把连接表长期保存在内核里，只返回真正就绪的连接，
//   等待开销降至 O(活跃连接数)，且仅在读写兴趣变化时才提交变更。
//
// 设计说明：
//   - 通过 Pimpl 隐藏 <sys/event.h> / <sys/epoll.h>，避免平台头文件污染业务层；
//   - 三套后端（kqueue / epoll / poll 兜底）均采用水平触发（LT）语义，
//     与 EventLoop 现有“单次 read 限额 + while 拆包”100% 兼容。
// ============================================================================

enum PollEvent : uint8_t {
    kPollNone = 0,
    kPollRead = 1u << 0,
    kPollWrite = 1u << 1,
    kPollErr = 1u << 2,
    kPollHup = 1u << 3,
};

struct FiredEvent {
    int fd = -1;
    uint8_t events = kPollNone;
};

class Poller {
public:
    Poller();
    ~Poller();

    Poller(const Poller &) = delete;
    Poller &operator=(const Poller &) = delete;

    // 初始化底层内核句柄（重复调用会先安全关闭旧句柄）
    bool init();

    // 幂等释放底层内核句柄与内部缓冲
    void close();

    // 增量更新指定 fd 的监听事件（old_mask == new_mask 时立即返回，零系统调用）
    bool update(int fd, uint8_t old_mask, uint8_t new_mask);

    // 必须在 ::close(fd) 之前调用：立即移除 fd 在内核中的注册，避免 fd 复用竞态
    void remove(int fd, uint8_t old_mask);

    // 阻塞等待事件就绪或超时（timeout_ms < 0 无限等待，== 0 立即返回）
    // 返回写入 out 的就绪事件数（>= 0）；EINTR 或超时返回 0；不可恢复错误返回 -1
    int wait(int32_t timeout_ms, std::vector<FiredEvent> &out);

    // 返回当前生效的后端名称："kqueue" / "epoll" / "poll"
    const char *backend_name() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
