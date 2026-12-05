#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "common/buffer.h"
#include "common/common.h"

namespace myredis {

// M1 长度前缀帧协议（对齐《Build Your Own Redis》第 4/6 章）：
//
//   +----------------------+-----------------------------+
//   | len (4B uint32 LE)   | payload (len bytes)         |
//   +----------------------+-----------------------------+
//
// TCP 是无消息边界的字节流，单次 read() 可能出现半包（数据不全）或粘包（多帧黏在一起）。
// 通过固定 4 字节小端无符号长度前缀明确划分帧边界：
//   - 接收方先检查头部 4 字节，再检查长度是否 <= kMaxMsgSize（防 OOM），
//     最后检查缓冲中是否凑齐 4 + len 字节；
//   - 只有整帧就绪时才消费缓冲，支持在外层 while 循环中连续解帧实现 TCP Pipelining。
inline constexpr size_t kFrameHeaderSize = 4;

enum class ParseStatus {
    kOk,        // 成功解析出一帧完整消息（已从输入缓冲消费 4 + len 字节）
    kNeedMore,  // 字节不足（半包），未消费输入缓冲，需等待后续 read()
    kError,     // 协议非法（例如声明长度超过 kMaxMsgSize），上层应主动断开连接
};

struct FrameDecodeResult {
    ParseStatus status = ParseStatus::kNeedMore;
    std::string payload;
    std::string error_msg;
};

// 尝试从输入缓冲 in 中解码一帧完整消息：
//   - 不足 4 字节：返回 kNeedMore，不消费 in；
//   - 帧长 > kMaxMsgSize：返回 kError 并填充 error_msg，不消费 in；
//   - 不足 4 + len 字节：返回 kNeedMore，不消费 in；
//   - 完整帧：提取 payload，调用 in.consume(4 + len)，返回 kOk。
FrameDecodeResult try_decode_frame(Buffer& in);

// 将 payload 编码为“4 字节小端长度前缀 + payload”并追加到输出缓冲 out。
// 若 payload.size() > kMaxMsgSize，抛出 std::length_error 且不修改 out。
void encode_frame(Buffer& out, std::string_view payload);

}  // namespace myredis
