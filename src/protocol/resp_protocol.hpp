#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "common/buffer.hpp"
#include "protocol/protocol.hpp"

// ============================================================================
// Stage 5：RESP2 协议适配器（对接 redis-cli / redis-benchmark / redis-py）
//
// 架构边界：
//   - 通过 IProtocol 抽象无缝接入 EventLoop，完全不修改网络循环与 KVStore；
//   - 复用内部 cmd_buf_ / op_lower_ / tlv_buf_：解析 RESP2 请求后直接调用现有
//     KVStore::do_request()，再将 TLV 响应线性转译为 RESP2 写入 outgoing；
//   - EventLoop::process_conn_requests 仅在主线程调用，因此复用成员天然线程安全。
// ============================================================================

class RespProtocol : public IProtocol {
public:
    static constexpr size_t kMaxInlineSize = 64 * 1024; // Inline 行命令长度上限：64KB

    StepResult try_one_request(Buffer &incoming, Buffer &outgoing, KVStore &store) override;

    const char *name() const override {
        return "resp2";
    }

private:
    std::vector<std::string_view> cmd_buf_; // 跨请求复用的零拷贝参数视图数组
    std::string op_lower_;                  // 命令名小写归一化缓冲（保留其余参数原样）
    Buffer tlv_buf_;                        // 接收 KVStore TLV 输出并线性转译的复用缓冲
};
