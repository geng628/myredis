#pragma once

#include "common/buffer.hpp"

// ============================================================================
// 协议层抽象接口（IProtocol）
//
// 设计说明：
//   为了将“网络事件循环（Ch.1-6）”与“应用层编解码协议（Ch.6/7/9 或 RESP2）”
//   彻底解耦，EventLoop 只依赖 IProtocol 抽象接口：
//     - 默认实现为 BinaryProtocol（完全对应教程的 4 字节小端长度前缀协议）；
//     - 后续可基于本接口扩展 RespProtocol，无需改动 EventLoop 即可接入
//       redis-cli 与 redis-benchmark 进行真实压测。
// ============================================================================

class KVStore;

// 单次协议拆包与处理的状态返回值（驱动 EventLoop::handle_read 中的拆包循环）
enum class StepResult {
    kNeedMore, // 接收缓冲中的数据不足一条完整请求，保留残余字节等待下一次 read()
    kContinue, // 已成功消费并处理一条完整请求，EventLoop 应继续循环尝试解析下一条粘包/Pipelining 请求
    kError     // 协议格式非法或消息超长，EventLoop 应立刻断开并销毁该连接
};

// 应用层协议接口
class IProtocol {
public:
    virtual ~IProtocol() = default;

    // 尝试从 incoming 头部解析并执行【一条】完整请求，并将序列化后的响应追加到 outgoing：
    //   - 返回 kNeedMore 时，不得消费 incoming 中尚未收齐的字节；
    //   - 返回 kContinue 时，必须先从 incoming 头部移除已处理的字节，防止重复解析死循环；
    //   - 返回 kError    时，网络层将立刻关闭连接，无需继续处理后续字节。
    virtual StepResult try_one_request(Buffer &incoming, Buffer &outgoing, KVStore &store) = 0;

    // 返回协议名称（用于启动日志打印，例如 "binary" / "resp2"）
    virtual const char *name() const = 0;
};
