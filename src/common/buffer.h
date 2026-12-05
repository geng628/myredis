#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace myredis {

// 游标式字节缓冲区（Cursor-based Buffer）
//
// 相比原书示例使用 std::vector::erase(begin, begin + n) 每次消费触发 O(N) 搬移，
// 本类通过 [read_pos_, write_pos_) 双游标维护可读区间：
//   - consume(n) 仅推进 read_pos_，时间复杂度严格 O(1)；
//   - 当所有可读字节被消费完时立即归零 read_pos_ = write_pos_ = 0；
//   - 写入尾部空间不足时，优先在已浪费前缀足够大时执行一次 memmove 压缩复用内存，
//     避免频繁扩容与频繁搬移，实现均摊 O(1) 读写。
//
// 内存布局不变式：0 <= read_pos_ <= write_pos_ <= buf_.size()
//   [ 0 .. read_pos_ )          : 已消费的前缀空间（wasted_prefix）
//   [ read_pos_ .. write_pos_ ) : 当前可读有效数据（data(), size()）
//   [ write_pos_ .. buf_.size ) : 尾部可直接追加的空闲空间
class Buffer {
public:
    Buffer() = default;

    // 追加原始字节流（len == 0 时为空操作）。
    void append(const uint8_t* data, size_t len);

    // 追加字符串视图内容。
    void append(std::string_view sv);

    // 按小端序（Little-Endian）追加 32 位无符号整数（与本机字节序无关）。
    void append_u32_le(uint32_t v);

    // 返回当前可读数据起始地址；缓冲为空且未分配时可能返回 nullptr。
    const uint8_t* data() const noexcept;

    // 当前可读字节数（write_pos_ - read_pos_）。
    size_t size() const noexcept;

    // 当前是否无可读数据。
    bool empty() const noexcept;

    // 消费头部 n 字节；若 n >= size() 则安全夹紧并清空可读区且将游标归零。
    void consume(size_t n);

    // 逻辑清空缓冲区（游标归零，保留已分配容量以供复用）。
    void clear() noexcept;

    // 底层缓冲区当前总容量（字节）。
    size_t capacity() const noexcept;

    // 当前头部已消费但尚未回收的前缀字节数（即 read_pos_）。
    size_t wasted_prefix() const noexcept;

private:
    static constexpr size_t kMinCapacity = 256;

    // 确保尾部至少有 len 字节可写空间（必要时按均摊策略压缩或倍增扩容）。
    void ensure_writable(size_t len);

    std::vector<uint8_t> buf_;
    size_t read_pos_ = 0;
    size_t write_pos_ = 0;
};

}  // namespace myredis
