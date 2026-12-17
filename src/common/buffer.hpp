#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// ============================================================================
// 字节缓冲区（Stage 1：原始内存游标 Buffer）
//
// 为什么每个 TCP 连接都需要应用层 Buffer？
//   TCP 是面向字节流（Byte Stream）而非面向消息的协议：
//     - 一次 read() 可能只读到半条请求（半包），也可能一次读到多条请求（粘包/Pipelining）；
//     - 一次 write() 在内核发送缓冲满时可能只发出一部分（短写）。
//
// Stage 1 优化要点（对比 Stage 0 的 std::vector<uint8_t>）：
//   1. 维护 read_pos_ / write_pos_ 游标：buf_consume 从 O(N) memmove 降至均摊 O(1)；
//      彻底消灭 Pipelining 批量拆包时的 O(K^2) 左移开销。
//   2. 直接使用 malloc / realloc / free：提供 prepare_write() + commit_write()，
//      供 ::read() 直接写入尾部连续空间，省去 64KB 栈缓冲二次拷贝与 resize 冗余清零。
//   3. 均摊 O(1) 按需紧缩（compact）+ 空闲大缓冲迟滞缩容：
//      偶发超大报文（如 32MB）发完并连续低水位读空后自动缩回 16KB，
//      同时避免持续大包流水线反复缩扩引发内核缺页风暴。
//
// 核心不变式：
//   - read_pos_ <= write_pos_ <= cap_
//   - 所有外部可见偏移与长度（size()、operator[]、truncate()）均相对于 read_pos_，
//     保证 compact() 与扩容不会让 response_begin / out_begin_arr 保存的相对偏移失效。
// ============================================================================

class Buffer {
public:
    static constexpr size_t kMinCapacity = 256;
    static constexpr size_t kShrinkThreshold = 128 * 1024; // 128KB：超过此容量且持续低水位读空才缩容
    static constexpr size_t kShrinkTarget = 16 * 1024;     // 16KB：缩容后的常规目标容量
    static constexpr uint32_t kShrinkIdleDrains = 64;      // 连续低水位（<= cap_/4）读空此次数后才缩容，防止大包流水线抖动

    Buffer() = default;

    ~Buffer() {
        std::free(buf_);
    }

    // 禁用拷贝，防止意外复制大缓冲区
    Buffer(const Buffer &) = delete;
    Buffer &operator=(const Buffer &) = delete;

    Buffer(Buffer &&other) noexcept
        : buf_(other.buf_),
          cap_(other.cap_),
          read_pos_(other.read_pos_),
          write_pos_(other.write_pos_),
          low_drains_(other.low_drains_) {
        other.buf_ = nullptr;
        other.cap_ = 0;
        other.read_pos_ = 0;
        other.write_pos_ = 0;
        other.low_drains_ = 0;
    }

    Buffer &operator=(Buffer &&other) noexcept {
        if (this != &other) {
            std::free(buf_);
            buf_ = other.buf_;
            cap_ = other.cap_;
            read_pos_ = other.read_pos_;
            write_pos_ = other.write_pos_;
            low_drains_ = other.low_drains_;
            other.buf_ = nullptr;
            other.cap_ = 0;
            other.read_pos_ = 0;
            other.write_pos_ = 0;
            other.low_drains_ = 0;
        }
        return *this;
    }

    // 返回当前可读数据首地址（相对于 read_pos_）
    uint8_t *data() noexcept {
        return buf_ ? buf_ + read_pos_ : nullptr;
    }

    const uint8_t *data() const noexcept {
        return buf_ ? buf_ + read_pos_ : nullptr;
    }

    // 当前可读字节数
    size_t size() const noexcept {
        return write_pos_ - read_pos_;
    }

    bool empty() const noexcept {
        return read_pos_ == write_pos_;
    }

    size_t capacity() const noexcept {
        return cap_;
    }

    // 按相对偏移访问可读字节（不受 compact / 扩容影响）
    uint8_t &operator[](size_t i) noexcept {
        assert(i < size());
        return buf_[read_pos_ + i];
    }

    const uint8_t &operator[](size_t i) const noexcept {
        assert(i < size());
        return buf_[read_pos_ + i];
    }

    // 确保尾部至少有 n 字节连续可写空间
    void reserve_extra(size_t n) {
        ensure_writable(n);
    }

    // 确保总的可读 + 可写目标字节数至少为 total
    void reserve(size_t total) {
        const size_t cur = size();
        if (total > cur) {
            ensure_writable(total - cur);
        }
    }

    // 预留尾部 n 字节连续未初始化可写空间，供 ::read() 直接写入，避免二次拷贝与清零
    uint8_t *prepare_write(size_t n) {
        if (n == 0) {
            return buf_ ? buf_ + write_pos_ : nullptr;
        }
        ensure_writable(n);
        return buf_ + write_pos_;
    }

    // 提交通过 prepare_write() 实际写入的字节数
    void commit_write(size_t n) noexcept {
        assert(n <= cap_ - write_pos_);
        write_pos_ += n;
    }

    // 向尾部追加 len 字节原始二进制数据
    void append(const uint8_t *src, size_t len) {
        if (len == 0) {
            return;
        }
        assert(src != nullptr);
        ensure_writable(len);
        std::memcpy(buf_ + write_pos_, src, len);
        write_pos_ += len;
    }

    // 向尾部追加单个字节
    void append_u8(uint8_t v) {
        ensure_writable(1);
        buf_[write_pos_++] = v;
    }

    // 从头部消费 n 字节：仅推进 read_pos_，读空时直接归零并按需缩容
    void consume(size_t n) noexcept {
        assert(n <= size());
        read_pos_ += n;
        if (read_pos_ == write_pos_) {
            const size_t peak = write_pos_;
            read_pos_ = 0;
            write_pos_ = 0;
            maybe_shrink(peak);
        }
    }

    // 将当前可读长度截断为 new_size（相对于 read_pos_），供超大响应回退使用
    void truncate(size_t new_size) noexcept {
        assert(new_size <= size());
        const size_t peak = write_pos_;
        write_pos_ = read_pos_ + new_size;
        if (read_pos_ == write_pos_) {
            read_pos_ = 0;
            write_pos_ = 0;
            maybe_shrink(peak);
        }
    }

    // 清空当前可读数据并按需缩容
    void clear() noexcept {
        const size_t peak = write_pos_;
        read_pos_ = 0;
        write_pos_ = 0;
        maybe_shrink(peak);
    }

private:
    void ensure_writable(size_t n) {
        // 快路径：尾部剩余连续空间已足够
        if (cap_ - write_pos_ >= n) {
            return;
        }

        const size_t readable = write_pos_ - read_pos_;
        // 均摊 O(1) 紧缩策略：
        //   仅当头部死区足以凑够所需空间，且可读数据不超过容量一半（或大缓冲死区 >= 1/4）时才搬移，
        //   避免高水位附近每来几字节就触发一次 memmove 抖动。
        if (read_pos_ > 0 && cap_ - readable >= n &&
            (readable <= cap_ / 2 || (cap_ >= kShrinkThreshold && read_pos_ >= cap_ / 4))) {
            if (readable > 0) {
                std::memmove(buf_, buf_ + read_pos_, readable);
            }
            read_pos_ = 0;
            write_pos_ = readable;
            low_drains_ = 0;
            return;
        }

        // 扩容路径：按 2 倍增长（带防溢出保护）
        const size_t needed = readable + n;
        size_t new_cap = (cap_ == 0) ? kMinCapacity : cap_;
        while (new_cap < needed) {
            new_cap = (new_cap <= SIZE_MAX / 2) ? (new_cap * 2) : needed;
        }

        uint8_t *new_buf = nullptr;
        if (read_pos_ == 0) {
            // 头部无死区时直接 realloc，允许分配器原地扩容
            new_buf = static_cast<uint8_t *>(std::realloc(buf_, new_cap));
            if (!new_buf) {
                std::fprintf(stderr, "[buffer] 内存分配失败 (%zu 字节)\n", new_cap);
                std::abort();
            }
        } else {
            // 头部有死区时直接 malloc 新块并仅拷贝有效可读区间，省去搬移死区
            new_buf = static_cast<uint8_t *>(std::malloc(new_cap));
            if (!new_buf) {
                std::fprintf(stderr, "[buffer] 内存分配失败 (%zu 字节)\n", new_cap);
                std::abort();
            }
            if (readable > 0) {
                std::memcpy(new_buf, buf_ + read_pos_, readable);
            }
            std::free(buf_);
            read_pos_ = 0;
            write_pos_ = readable;
        }

        buf_ = new_buf;
        cap_ = new_cap;
        low_drains_ = 0;
    }

    // 迟滞缩容：读空且容量超过 kShrinkThreshold 时，仅在连续 kShrinkIdleDrains 次
    // 峰值用量不超过 cap_ / 4 后才缩回 kShrinkTarget，避免持续大包流水线触发反复分配与缺页。
    void maybe_shrink(size_t peak_used) noexcept {
        if (read_pos_ != write_pos_ || cap_ <= kShrinkThreshold) {
            return;
        }
        if (peak_used > cap_ / 4) {
            low_drains_ = 0;
            return;
        }
        if (++low_drains_ < kShrinkIdleDrains) {
            return;
        }
        auto *new_buf = static_cast<uint8_t *>(std::malloc(kShrinkTarget));
        if (new_buf) {
            std::free(buf_);
            buf_ = new_buf;
            cap_ = kShrinkTarget;
            low_drains_ = 0;
        }
    }

    uint8_t *buf_ = nullptr;
    size_t cap_ = 0;
    size_t read_pos_ = 0;
    size_t write_pos_ = 0;
    uint32_t low_drains_ = 0;
};

// 向缓冲区尾部追加 len 字节原始二进制数据
inline void buf_append(Buffer &buf, const uint8_t *data, const size_t len) {
    buf.append(data, len);
}

// 从缓冲区头部消费（移除）前 n 字节；调用方必须保证 n <= buf.size()
inline void buf_consume(Buffer &buf, const size_t n) {
    buf.consume(n);
}

// ============================================================================
// 小端序（Little-Endian）基础类型序列化辅助函数（供 Ch.6 / Ch.7 / Ch.9 调用）
//
// 说明：
//   - 小端序指低位字节存放在低地址（例如 0x00000005 按字节序列写为 05 00 00 00）；
//   - 现代主流开发平台（x86_64 与 Apple Silicon ARM64）均采用小端序与 IEEE 754 浮点格式，
//     因此直接按内存字节拷贝即可与教程二进制协议及 Python struct.pack("<I") 严格对齐。
// ============================================================================

inline void buf_append_u8(Buffer &buf, const uint8_t data) {
    buf.append_u8(data);
}

inline void buf_append_u32(Buffer &buf, const uint32_t data) {
    buf.append(reinterpret_cast<const uint8_t *>(&data), sizeof(data));
}

inline void buf_append_i64(Buffer &buf, const int64_t data) {
    buf.append(reinterpret_cast<const uint8_t *>(&data), sizeof(data));
}

inline void buf_append_dbl(Buffer &buf, const double data) {
    buf.append(reinterpret_cast<const uint8_t *>(&data), sizeof(data));
}
