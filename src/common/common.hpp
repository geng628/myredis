#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>

// ============================================================================
// 全局常量与底层公共工具（贯穿全书 Ch.6 - Ch.14）
// ============================================================================

// 单条消息最大字节数（Ch.6.6 起设为 32MB，大于常见内核缓冲区以便验证多轮读写）
constexpr size_t k_max_msg = 32u << 20;

// 单条命令允许的最大参数个数（Ch.7 安全上限，防止恶意请求 OOM）
constexpr size_t k_max_args = 200u * 1000u;

// 默认空闲连接超时时间：5 秒（Ch.12 使用，启动 server 时可通过 --idle-timeout-ms 调整）
constexpr uint64_t k_default_idle_timeout_ms = 5000;

// 触发异步删除的大容器阈值（Ch.14 线程池使用）
constexpr size_t k_large_container_size = 1000;

// 侵入式数据结构核心宏：通过成员指针反推宿主结构体指针（Ch.8 / 10 / 11 / 12 / 13）
//
// 原理剖析（与 Linux 内核 list_entry / container_of 思想完全一致）：
//   普通 STL 容器（如 std::list<T>）在节点内包裹数据 T，每次插入都要额外分配节点内存；
//   侵入式容器则是反过来把链节/树节（如 HNode、AVLNode、DList）直接嵌入宿主结构体 T 内部。
//   当算法只拿到内部成员指针 ptr（例如 &entry->node）时：
//     1. 先将 ptr 转为 char*，使指针减法按“1 字节”为单位运算；
//     2. 减去 offsetof(T, member)（该成员距离宿主结构体首地址的编译期字节偏移）；
//     3. 强转回 T*，即得到宿主结构体（如 Entry*、Conn*、ZNode*）的真实地址。
//   一个宿主结构体甚至可以同时嵌入多个不同容器的节点（如 ZNode 同时挂在 AVL 树和哈希表里），
//   零额外内存分配、缓存局部性极佳。
// 注意：与教程原版定义保持一致，要求在合法内存对象上调用。
#define container_of(ptr, T, member) \
    ((T *)((char *)(ptr) - offsetof(T, member)))

// Stage 3：64 位 8 字节分块哈希函数（MurmurHash64A 风格，纯 ISO C++17）
//
// 相比 Stage 0-2 的 32 位逐字节 FNV-1a 风格哈希：
//   - 每次通过 memcpy 读取 8 字节块并混合，32 字节 key 循环次数从 32 次骤降至 4 次；
//   - 64 位输出雪崩特性更好、碰撞率极低；
//   - len == 0 时跳过 memcpy，完全兼容 data == nullptr（UBSan 零告警）。
inline uint64_t str_hash(const uint8_t *data, size_t len) noexcept {
    constexpr uint64_t kMul = 0xc6a4a7935bd1e995ULL;
    constexpr int kRot = 47;
    uint64_t h = 0x8445d61a4e774912ULL ^ (static_cast<uint64_t>(len) * kMul);

    const size_t nblocks = len / 8;
    for (size_t i = 0; i < nblocks; ++i) {
        uint64_t k = 0;
        std::memcpy(&k, data + i * 8, 8);
        k *= kMul;
        k ^= k >> kRot;
        k *= kMul;
        h ^= k;
        h *= kMul;
    }

    const size_t rem_len = len & 7u;
    if (rem_len != 0) {
        uint64_t rem = 0;
        std::memcpy(&rem, data + nblocks * 8, rem_len);
        h ^= rem;
        h *= kMul;
    }

    h ^= h >> kRot;
    h *= kMul;
    h ^= h >> kRot;
    return h;
}

// 获取单调递增毫秒时间戳（macOS 与 Linux 均原生支持 CLOCK_MONOTONIC，Ch.12 / Ch.13 使用）
//
// 为什么不用 gettimeofday() 或 CLOCK_REALTIME？
//   系统墙上时间（wall clock）可能因为 NTP 校时、夏令时或手动改时间而向前/向后跳变，
//   会导致空闲连接误超时或 TTL 键永久不过期；
//   CLOCK_MONOTONIC 只会随系统运行单调递增，是实现超时与定时器的唯一正确时钟源。
inline uint64_t get_monotonic_msec() {
    struct timespec tv = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &tv);
    return static_cast<uint64_t>(tv.tv_sec) * 1000ULL +
           static_cast<uint64_t>(tv.tv_nsec) / 1000000ULL;
}
