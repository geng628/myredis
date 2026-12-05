#pragma once

#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace myredis {

// 单条消息最大长度限制（32 MiB），用于协议解析阶段防御恶意超大包头引发的 OOM。
inline constexpr size_t kMaxMsgSize = 32u << 20;

// 服务端默认监听端口（对齐《Build Your Own Redis》原书默认端口）。
inline constexpr uint16_t kDefaultPort = 1234;

namespace detail {

// container_of 底层类型安全辅助函数：避免使用 GNU statement-expression 触发 -Wpedantic 告警。
template <typename Type, typename Member>
inline Type* container_of_impl(Member* ptr, size_t offset) noexcept {
    return reinterpret_cast<Type*>(reinterpret_cast<char*>(ptr) - offset);
}

template <typename Type, typename Member>
inline const Type* container_of_impl(const Member* ptr, size_t offset) noexcept {
    return reinterpret_cast<const Type*>(reinterpret_cast<const char*>(ptr) - offset);
}

inline void log_vprintf(const char* level, bool with_errno, int saved_errno,
                        const char* fmt, va_list ap) noexcept {
    char msg_buf[1024];
    const int n = std::vsnprintf(msg_buf, sizeof(msg_buf), fmt ? fmt : "(null)", ap);
    const char* text = (n >= 0) ? msg_buf : "(format error)";
    if (with_errno) {
        std::fprintf(stderr, "[%s] %s: %s (errno=%d)\n",
                     level, text, std::strerror(saved_errno), saved_errno);
    } else {
        std::fprintf(stderr, "[%s] %s\n", level, text);
    }
    errno = saved_errno;
}

inline void log_plain(const char* level, bool with_errno, int saved_errno,
                      std::string_view msg) noexcept {
    const char* ptr = msg.empty() ? "" : msg.data();
    const int len = static_cast<int>(msg.size());
    if (with_errno) {
        std::fprintf(stderr, "[%s] %.*s: %s (errno=%d)\n",
                     level, len, ptr, std::strerror(saved_errno), saved_errno);
    } else {
        std::fprintf(stderr, "[%s] %.*s\n", level, len, ptr);
    }
    errno = saved_errno;
}

}  // namespace detail

#if defined(__GNUC__) || defined(__clang__)
#define MYREDIS_PRINTF_ATTR(fmt_idx, arg_idx) \
    __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define MYREDIS_PRINTF_ATTR(fmt_idx, arg_idx)
#endif

// ---- 日志辅助函数（统一输出到 stderr，避免污染 stdout 协议/状态输出）----
// 同时提供 std::string_view 单参重载与 printf 风格变参重载（带编译期格式串检查）。

inline void log_info(std::string_view msg) noexcept {
    detail::log_plain("INFO", false, errno, msg);
}

MYREDIS_PRINTF_ATTR(1, 2)
inline void log_info(const char* fmt, ...) noexcept {
    const int saved = errno;
    va_list ap;
    va_start(ap, fmt);
    detail::log_vprintf("INFO", false, saved, fmt, ap);
    va_end(ap);
}

inline void log_warn(std::string_view msg) noexcept {
    detail::log_plain("WARN", false, errno, msg);
}

MYREDIS_PRINTF_ATTR(1, 2)
inline void log_warn(const char* fmt, ...) noexcept {
    const int saved = errno;
    va_list ap;
    va_start(ap, fmt);
    detail::log_vprintf("WARN", false, saved, fmt, ap);
    va_end(ap);
}

inline void log_error(std::string_view msg) noexcept {
    detail::log_plain("ERROR", false, errno, msg);
}

MYREDIS_PRINTF_ATTR(1, 2)
inline void log_error(const char* fmt, ...) noexcept {
    const int saved = errno;
    va_list ap;
    va_start(ap, fmt);
    detail::log_vprintf("ERROR", false, saved, fmt, ap);
    va_end(ap);
}

inline void log_errno(std::string_view msg) noexcept {
    const int saved = errno;
    detail::log_plain("ERROR", true, saved, msg);
}

MYREDIS_PRINTF_ATTR(1, 2)
inline void log_errno(const char* fmt, ...) noexcept {
    const int saved = errno;
    va_list ap;
    va_start(ap, fmt);
    detail::log_vprintf("ERROR", true, saved, fmt, ap);
    va_end(ap);
}

#undef MYREDIS_PRINTF_ATTR

}  // namespace myredis

// 侵入式数据结构核心宏：已知成员指针 ptr，通过 offsetof 反推宿主结构体 type 的指针。
// 供后续 M2~M4 的侵入式哈希表、AVL/跳表、双向链表与定时堆使用。
#define container_of(ptr, type, member)                                       \
    ::myredis::detail::container_of_impl<                                     \
        type, decltype(static_cast<type*>(nullptr)->member)>(                 \
        (ptr), offsetof(type, member))
