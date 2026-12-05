#include "protocol/codec.h"

#include <cstdint>
#include <stdexcept>
#include <utility>

namespace myredis {

namespace {

// 显式按小端序解析 4 字节无符号整数（无对齐要求，无 strict-aliasing 风险）。
inline uint32_t read_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

FrameDecodeResult try_decode_frame(Buffer& in) {
    if (in.size() < kFrameHeaderSize) {
        return FrameDecodeResult{ParseStatus::kNeedMore, {}, {}};
    }

    const uint8_t* p = in.data();
    const uint32_t body_len = read_u32_le(p);

    // 防御恶意/损坏客户端声明超大帧长，在分配内存前即刻拒绝并由上层断开连接。
    if (body_len > kMaxMsgSize) {
        return FrameDecodeResult{
            ParseStatus::kError,
            {},
            "frame payload too large: " + std::to_string(body_len) +
                " > kMaxMsgSize (" + std::to_string(kMaxMsgSize) + ")",
        };
    }

    const size_t total_len = kFrameHeaderSize + static_cast<size_t>(body_len);
    if (in.size() < total_len) {
        // 半包状态：严禁消费任何字节，等待下一次读事件补齐剩余数据。
        return FrameDecodeResult{ParseStatus::kNeedMore, {}, {}};
    }

    std::string payload;
    if (body_len > 0) {
        payload.assign(reinterpret_cast<const char*>(p + kFrameHeaderSize), body_len);
    }
    in.consume(total_len);
    return FrameDecodeResult{ParseStatus::kOk, std::move(payload), {}};
}

void encode_frame(Buffer& out, std::string_view payload) {
    if (payload.size() > kMaxMsgSize) {
        throw std::length_error("encode_frame: payload exceeds kMaxMsgSize");
    }
    out.append_u32_le(static_cast<uint32_t>(payload.size()));
    out.append(payload);
}

}  // namespace myredis
