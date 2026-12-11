#pragma once

#include "protocol/protocol.hpp"

// ============================================================================
// 【简历进阶扩展预留】RESP2 协议适配器（对接 redis-cli / redis-benchmark）
//
// 为什么预留此接口？
//   完成 Ch.1 - Ch.14 主线后，如果你希望用官方 redis-cli 直接连接你的服务端，
//   或者用 redis-benchmark 跑出可写入简历的真实 QPS / P99 延迟压测报告，
//   只需实现本类并在 main.cpp 中增加 `--protocol resp` 切换选项，
//   完全不需要改动 EventLoop 网络底座！
//
// 实现思路提示（RESP2 规范）：
//   1. 请求解析（支持 Multi-Bulk 数组与 Inline 行命令）：
//      - Multi-Bulk：`*<argc>\r\n$<len1>\r\n<arg1>\r\n...`
//      - Inline（如 PING）：按空白拆分直到 `\r\n`
//      - 若未遇到完整 `\r\n` 或 Bulk 字节未收齐，返回 StepResult::kNeedMore；
//      - 若前缀非法或超限，返回 StepResult::kError。
//   2. 命令分发与响应编码：
//      - 复用 KVStore 的命令执行逻辑（可增加 RESP 编码器或将 TLV 转译为 RESP2）：
//        * Simple String : `+<str>\r\n`（如 `+OK\r\n`、`+PONG\r\n`）
//        * Error         : `-ERR <msg>\r\n`
//        * Integer       : `:<int64>\r\n`
//        * Bulk String   : `$<len>\r\n<bytes>\r\n`；空值 Nil 为 `$-1\r\n`
//        * Array         : `*<n>\r\n<elem0>...`
//   3. 消费完已解析字节后返回 StepResult::kContinue，天然兼容 redis-benchmark -P 流水线压测。
// ============================================================================

class RespProtocol : public IProtocol {
public:
    StepResult try_one_request(Buffer &incoming, Buffer &outgoing, KVStore &store) override {
        // [进阶 TODO] 实现 RESP2 请求拆包、命令调用与 RESP2 响应序列化
        (void)incoming;
        (void)outgoing;
        (void)store;
        return StepResult::kError;
    }

    const char *name() const override {
        return "resp2";
    }
};
