#include "protocol/binary_protocol.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>

#include "common/common.hpp"
#include "storage/kv_store.hpp"

// ============================================================================
// 请求反序列化（Ch.7 手写区）
// ============================================================================

int32_t parse_req(const uint8_t *data, const size_t size, std::vector<std::string_view> &out) {
    // [Ch.7 / Stage 1] 零拷贝解析请求二进制载荷：[nstr: u32][len1: u32][str1]...[lenN: u32][strN]
    // 视图直接指向 incoming 缓冲区内存，在调用 buf_consume 前有效，彻底消除每参数的 string 堆分配。
    out.clear();
    const uint8_t *cur = data;
    const uint8_t *end = data + size;
    uint32_t count = 0;
    if (static_cast<size_t>(end - cur) < 4) {
        return -1;
    }
    std::memcpy(&count, cur, sizeof(uint32_t));
    cur += sizeof(uint32_t);
    if (count > k_max_args) {
        return -1;
    }
    // 每个参数至少占 4 字节长度头，提前拦截畸形超大 count，避免无谓 reserve 触发 OOM
    const size_t max_possible = static_cast<size_t>(end - cur) / 4;
    if (count > max_possible) {
        return -1;
    }
    if (out.capacity() < count) {
        out.reserve(count);
    }

    uint32_t len = 0;
    while (out.size() < count) {
        if (static_cast<size_t>(end - cur) < 4) {
            return -1;
        }
        std::memcpy(&len, cur, sizeof(uint32_t));
        cur += sizeof(uint32_t);
        if (static_cast<size_t>(end - cur) < len) {
            return -1;
        }
        out.emplace_back(reinterpret_cast<const char *>(cur), len);
        cur += len;
    }
    if (cur != end) {
        return -1;
    }
    return 0;
}

// ============================================================================
// Ch.7 - Ch.8 简易响应序列化（V1 协议，Ch.7 手写区）
// ============================================================================

void make_response(const Response &resp, Buffer &out) {
    // [Ch.7 TODO] 将 V1 响应编码写入 out：[outer_len: u32][status: u32][data...]
    //
    // 实现要点：
    //   1. 计算 outer_len = 4 + resp.data.size()（其中 4 为 status 字段字节数）；
    //   2. 使用 buf_append_u32 依次写入 outer_len 和 resp.status；
    //   3. 若 resp.data 非空，使用 buf_append 追加 resp.data 的全部字节。
    const auto outer_len = static_cast<uint32_t>(sizeof(resp.status) + resp.data.size());
    buf_append_u32(out, outer_len);
    buf_append_u32(out, resp.status);
    if (!resp.data.empty()) {
        buf_append(out, resp.data.data(), resp.data.size());
    }
}

// ============================================================================
// Ch.9 - Ch.14 TLV 序列化函数（Ch.9 / Ch.11 手写区）
// ============================================================================

void out_nil(Buffer &out) {
    // [Ch.9 TODO] 写入 TAG_NIL（仅 1 字节）
    buf_append_u8(out, TAG_NIL);
}

void out_str(Buffer &out, const char *s, size_t size) {
    // 写入 TAG_STR：[TAG_STR: u8][size: u32][bytes: size]，提前预留一次空间减少容量判断
    out.reserve_extra(1 + 4 + size);
    buf_append_u8(out, TAG_STR);
    buf_append_u32(out, static_cast<uint32_t>(size));
    if (size > 0) {
        buf_append(out, reinterpret_cast<const uint8_t *>(s), size);
    }
}

void out_str(Buffer &out, std::string_view s) {
    out_str(out, s.data(), s.size());
}

void out_int(Buffer &out, int64_t val) {
    out.reserve_extra(1 + 8);
    buf_append_u8(out, TAG_INT);
    buf_append_i64(out, val);
}

void out_dbl(Buffer &out, double val) {
    out.reserve_extra(1 + 8);
    buf_append_u8(out, TAG_DBL);
    buf_append_dbl(out, val);
}

void out_err(Buffer &out, uint32_t code, std::string_view msg) {
    // 写入 TAG_ERR：[TAG_ERR: u8][code: u32][msg.size(): u32][msg bytes]
    out.reserve_extra(1 + 4 + 4 + msg.size());
    buf_append_u8(out, TAG_ERR);
    buf_append_u32(out, code);
    buf_append_u32(out, static_cast<uint32_t>(msg.size()));
    if (!msg.empty()) {
        buf_append(out, reinterpret_cast<const uint8_t *>(msg.data()), msg.size());
    }
}

void out_arr(Buffer &out, uint32_t n) {
    out.reserve_extra(1 + 4);
    buf_append_u8(out, TAG_ARR);
    buf_append_u32(out, n);
}

size_t out_begin_arr(Buffer &out) {
    out.reserve_extra(1 + 4);
    buf_append_u8(out, TAG_ARR);
    buf_append_u32(out, 0);
    return out.size() - 4; // 元素个数 n 占位处的相对偏移（不受 compact / 扩容影响）
}

void out_end_arr(Buffer &out, size_t ctx, uint32_t n) {
    assert(ctx >= 1 && ctx + 4 <= out.size());
    assert(out[ctx - 1] == TAG_ARR);
    std::memcpy(&out[ctx], &n, 4);
}

void response_begin(Buffer &out, size_t *header) {
    // [Ch.9 TODO] 为外层 4 字节响应长度预留占位空间：
    //   1. 记录当前 out.size() 到 *header（同样必须存偏移量而非指针）；
    //   2. 向 out 追加 4 字节占位值 0（buf_append_u32(out, 0)）。
    *header = out.size();
    buf_append_u32(out, 0);
}

size_t response_size(const Buffer &out, size_t header) {
    // [Ch.9 TODO] 返回本次响应的载荷字节数（不含外层 4 字节长度头本身）：
    // 即 out.size() - header - 4。
    return out.size() - header - 4;
}

void response_end(Buffer &out, size_t header) {
    // [Ch.9 TODO] 回填外层 4 字节响应长度并做超大响应保护：
    //   1. 计算 msg_size = response_size(out, header)；
    //   2. 若 msg_size > k_max_msg：
    //      - 将 out 截断回 header + 4（丢弃超长载荷）；
    //      - 调用 out_err(out, ERR_TOO_BIG, "response is too big.") 改写为错误响应；
    //      - 重新计算 msg_size = response_size(out, header)；
    //   3. 将 uint32_t(msg_size) 通过 std::memcpy 回填到 &out[header]。
    size_t msg_size = response_size(out, header);
    if (msg_size > k_max_msg) {
        out.truncate(header + 4);
        out_err(out, ERR_TOO_BIG, "response is too big.");
        msg_size = response_size(out, header);
    }
    const auto len = static_cast<uint32_t>(msg_size);
    std::memcpy(&out[header], &len, 4);
}

// ============================================================================
// Ch.6 外层长度前缀拆包与分发（已实现，可直接跑通 Ch.6 黑盒测试）
//
// 外层二进制帧格式（所有章节共用，小端序）：
//   +-------------------+---------------------------------+
//   | len: 4 bytes u32  | payload: len bytes              |
//   +-------------------+---------------------------------+
//   |<- 解决 TCP 粘包 ->|<- Ch.6 原样回显 / Ch.7+ 命令体 ->|
// ============================================================================

StepResult BinaryProtocol::try_one_request(Buffer &incoming, Buffer &outgoing, KVStore &store) {
    // 1. 检查是否已收齐 4 字节小端长度头；不足则说明遇到了 TCP 半包，等待后续 read()
    if (incoming.size() < 4) {
        return StepResult::kNeedMore;
    }

    // 使用 std::memcpy 而非 *(uint32_t *)incoming.data() 读取 4 字节长度头：
    // 严格遵守 C++ 别名规则并避免未对齐访问（UBSan 下零告警），现代编译器会将其优化为单条加载指令
    uint32_t len = 0;
    std::memcpy(&len, incoming.data(), 4);

    // 2. 协议上限保护：防止恶意超大长度头（例如 > 32MB）导致服务端无限等待或内存耗尽
    if (len > k_max_msg) {
        std::fprintf(stderr,
                     "[protocol] 消息长度超限: %u 字节（上限 %zu 字节），断开连接\n",
                     len,
                     k_max_msg);
        return StepResult::kError;
    }

    // 3. 检查完整消息体是否已全部到达（先转为 size_t 再加 4，防止 32 位无符号整型溢出）
    const size_t frame_size = 4 + static_cast<size_t>(len);
    if (frame_size > incoming.size()) {
        return StepResult::kNeedMore;
    }

    const uint8_t *request = incoming.data() + 4;

    /*
    // ------------------------------------------------------------------------
    // 【已停用：Ch.6 Echo 回显模式】
    // 将收到的完整帧原样回显为 [len: u32][payload: len bytes]，
    // 用于验证非阻塞事件循环、半包重组、Pipelining 粘包、大包分片与多客户端并发。
    // 注意：仅当 len > 0 时追加载荷体，优雅兼容 0 字节空消息回显。
    // ------------------------------------------------------------------------
    (void)store;
    buf_append_u32(outgoing, len);
    if (len > 0) {
        buf_append(outgoing, request, len);
    }
    */

    /*
    // ------------------------------------------------------------------------
    // 【已停用：Ch.7 - Ch.8 V1 键值命令协议】
    // payload 解析为命令 -> KVStore::do_request_v1 执行 -> 编码为 [status][data] 响应。
    // ------------------------------------------------------------------------
    if (parse_req(request, len, cmd_buf_) < 0) {
        std::fprintf(stderr, "[protocol] 请求格式非法，断开连接\n");
        return StepResult::kError;
    }
    Response resp;
    store.do_request_v1(cmd_buf_, resp);
    make_response(resp, outgoing);
    */

    // ------------------------------------------------------------------------
    // 【当前激活：Ch.9 - Ch.14 完整 TLV 协议 + Stage 1 零拷贝视图解析】
    // payload 解析为视图（复用 cmd_buf_）-> response_begin -> KVStore::do_request -> response_end。
    // ------------------------------------------------------------------------
    if (parse_req(request, len, cmd_buf_) < 0) {
        std::fprintf(stderr, "[protocol] 请求格式非法，断开连接\n");
        return StepResult::kError;
    }
    size_t header_pos = 0;
    response_begin(outgoing, &header_pos);
    store.do_request(cmd_buf_, outgoing);
    response_end(outgoing, header_pos);

    // 4. 从输入缓冲区移除已处理的完整帧，返回 kContinue 以继续处理后续粘包/Pipelining
    buf_consume(incoming, frame_size);
    return StepResult::kContinue;
}
