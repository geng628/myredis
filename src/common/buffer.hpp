#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// ============================================================================
// 字节缓冲区工具（Ch.6 / Ch.7 / Ch.9 共用）
//
// 为什么每个 TCP 连接都需要应用层 Buffer？
//   TCP 是面向字节流（Byte Stream）而非面向消息的协议：
//     - 一次 read() 可能只读到半条请求（半包），也可能一次读到多条请求（粘包/Pipelining）；
//     - 一次 write() 在内核发送缓冲满时可能只发出一部分（短写）。
//   因此每个连接都维护 incoming（接收缓冲）与 outgoing（发送缓冲），把不完整的字节暂存起来。
//
// 实现说明与进阶优化：
//   为了与教程 Ch.7-14 的代码风格保持一致，目前直接以 std::vector<uint8_t> 作为 Buffer。
//   【简历/性能优化进阶项（Ch.6.9）】
//   buf_consume 目前调用 vector::erase，需要搬移剩余字节，时间复杂度为 O(N)。
//   完成全书主线后，你可以将其升级为“读指针偏移 + 按需 compact”的自定义 Buffer 结构，
//   将头部消费均摊降至 O(1)，并在压测中对比优化前后的 QPS 与 CPU 占用。
// ============================================================================

using Buffer = std::vector<uint8_t>;

// 向缓冲区尾部追加 len 字节原始二进制数据
inline void buf_append(Buffer &buf, const uint8_t *data, const size_t len) {
    buf.insert(buf.end(), data, data + len);
}

// 从缓冲区头部消费（移除）前 n 字节；调用方必须保证 n <= buf.size()
inline void buf_consume(Buffer &buf, const size_t n) {
    assert(n <= buf.size());
    buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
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
    buf.push_back(data);
}

inline void buf_append_u32(Buffer &buf, const uint32_t data) {
    buf_append(buf, reinterpret_cast<const uint8_t *>(&data), sizeof(data));
}

inline void buf_append_i64(Buffer &buf, const int64_t data) {
    buf_append(buf, reinterpret_cast<const uint8_t *>(&data), sizeof(data));
}

inline void buf_append_dbl(Buffer &buf, const double data) {
    buf_append(buf, reinterpret_cast<const uint8_t *>(&data), sizeof(data));
}
