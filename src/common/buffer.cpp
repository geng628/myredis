#include "common/buffer.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace myredis {

void Buffer::append(const uint8_t* data, size_t len) {
    if (len == 0) {
        return;
    }
    ensure_writable(len);
    std::memcpy(buf_.data() + write_pos_, data, len);
    write_pos_ += len;
}

void Buffer::append(std::string_view sv) {
    if (sv.empty()) {
        return;
    }
    append(reinterpret_cast<const uint8_t*>(sv.data()), sv.size());
}

void Buffer::append_u32_le(uint32_t v) {
    // 显式按小端序拆字节写入，避免依赖宿主 CPU 字节序或未对齐指针强转引发 UB。
    const uint8_t bytes[4] = {
        static_cast<uint8_t>(v & 0xFFu),
        static_cast<uint8_t>((v >> 8) & 0xFFu),
        static_cast<uint8_t>((v >> 16) & 0xFFu),
        static_cast<uint8_t>((v >> 24) & 0xFFu),
    };
    append(bytes, sizeof(bytes));
}

const uint8_t* Buffer::data() const noexcept {
    // 避免对空 vector 的 nullptr 执行 nullptr + 0 指针算术触发 UBSan。
    return read_pos_ == 0 ? buf_.data() : buf_.data() + read_pos_;
}

size_t Buffer::size() const noexcept {
    return write_pos_ - read_pos_;
}

bool Buffer::empty() const noexcept {
    return read_pos_ == write_pos_;
}

void Buffer::consume(size_t n) {
    const size_t readable = size();
    if (n >= readable) {
        // 消费完所有可读数据（或超出范围时安全夹紧），直接归零游标回收全部空间。
        read_pos_ = 0;
        write_pos_ = 0;
        return;
    }
    read_pos_ += n;
}

void Buffer::clear() noexcept {
    read_pos_ = 0;
    write_pos_ = 0;
}

size_t Buffer::capacity() const noexcept {
    return buf_.size();
}

size_t Buffer::wasted_prefix() const noexcept {
    return read_pos_;
}

void Buffer::ensure_writable(size_t len) {
    const size_t tail_avail = buf_.size() - write_pos_;
    if (tail_avail >= len) {
        return;
    }

    const size_t readable = write_pos_ - read_pos_;
    if (len > std::numeric_limits<size_t>::max() - readable) {
        throw std::length_error("Buffer::ensure_writable: requested size overflow");
    }

    // 游标压缩策略（Compaction）：
    // 仅当“前缀空闲 + 尾部空闲”足以装下本次追加数据，且已浪费前缀足够大
    // （read_pos_ >= buf_.size() / 2 或 read_pos_ >= readable）时，才执行一次 memmove。
    // 这样既复用已有内存避免无限扩容，又保证每次压缩搬移的字节数不超过此前已消费的字节数，
    // 从而防止高频小步滑动退化为 O(N^2)，保持严格 O(1) 均摊复杂度。
    if (read_pos_ > 0 && read_pos_ + tail_avail >= len &&
        (read_pos_ >= buf_.size() / 2 || read_pos_ >= readable)) {
        if (readable > 0) {
            std::memmove(buf_.data(), buf_.data() + read_pos_, readable);
        }
        read_pos_ = 0;
        write_pos_ = readable;
        return;
    }

    // 空间不足或前缀浪费比例过低：按倍增策略扩容，同时仅拷贝有效区间以丢弃前缀空洞。
    const size_t needed = readable + len;
    size_t new_cap = needed;
    if (buf_.empty()) {
        new_cap = std::max(kMinCapacity, needed);
    } else if (buf_.size() <= std::numeric_limits<size_t>::max() / 2) {
        new_cap = std::max(buf_.size() * 2, needed);
    }

    std::vector<uint8_t> next(new_cap);
    if (readable > 0) {
        std::memcpy(next.data(), buf_.data() + read_pos_, readable);
    }
    buf_.swap(next);
    read_pos_ = 0;
    write_pos_ = readable;
}

}  // namespace myredis
