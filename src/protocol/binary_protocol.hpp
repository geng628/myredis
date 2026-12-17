#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "common/buffer.hpp"
#include "protocol/protocol.hpp"

// ============================================================================
// 教程默认二进制协议（4 字节小端长度前缀）
//
// 演进路线：
//   - Ch.6      : 外层帧格式 [len: u32][payload: len bytes]，默认 Echo 回显
//   - Ch.7 - 8  : 请求 [nstr: u32][len1: u32][str1]...；响应 [status: u32][data...]
//   - Ch.9 - 14 : 请求格式不变；响应升级为 TLV（Tag-Length-Value）递归序列化
//
// 注意：所有整型均采用小端序（Little-Endian），且长度头受 k_max_msg 限制。
// ============================================================================

// Ch.7 - Ch.8 简易响应状态码（V1 协议，线格式固定占 4 字节小端 u32）
enum ResCode : uint32_t {
    RES_OK = 0,  // 成功
    RES_ERR = 1, // 错误（如未知命令、参数错误）
    RES_NX = 2   // 键不存在
};

// Ch.7 - Ch.8 简易响应结构体（V1 协议）
// 使用 std::vector<uint8_t> 保存响应体，天然二进制安全（支持 '\0' 字节）
struct Response {
    uint32_t status = RES_OK;
    std::vector<uint8_t> data;
};

// Ch.9 - Ch.14 TLV 响应数据类型标签（线格式固定占 1 字节 u8）
enum SerTag : uint8_t {
    TAG_NIL = 0, // 空值：      [tag: u8]
    TAG_ERR = 1, // 错误：      [tag: u8][code: u32][len: u32][msg]
    TAG_STR = 2, // 字符串：    [tag: u8][len: u32][bytes]
    TAG_INT = 3, // 64 位整数： [tag: u8][val: i64]
    TAG_DBL = 4, // 浮点数：    [tag: u8][val: f64]
    TAG_ARR = 5  // 数组：      [tag: u8][n: u32][elem_0]...[elem_{n-1}]
};

// Ch.9 - Ch.14 TLV 语义错误码（线格式固定占 4 字节小端 u32）
enum ErrCode : uint32_t {
    ERR_UNKNOWN = 1, // 未知命令
    ERR_TOO_BIG = 2, // 响应超出 k_max_msg 上限
    ERR_BAD_TYP = 3, // 键类型不匹配（例如对字符串执行 zadd）
    ERR_BAD_ARG = 4  // 命令参数非法（例如无法解析为浮点数或整数）
};

// ============================================================================
// 请求解析与响应序列化函数（Ch.7 / Ch.9 / Ch.11 手写 TODO）
// ============================================================================

// [Ch.7 / Stage 1] 解析请求载荷 [nstr: u32][len1: u32][str1]... 到 out（零拷贝视图）；
// out 中的 string_view 直接指向 [data, data + size)，在消费 incoming 前有效；成功返回 0，失败返回 -1
int32_t parse_req(const uint8_t *data, size_t size, std::vector<std::string_view> &out);

// [Ch.7] 将 V1 响应 Response 编码为 [outer_len: u32][status: u32][data...] 追加到 out
void make_response(const Response &resp, Buffer &out);

// [Ch.9] TLV 基础类型序列化辅助函数
void out_nil(Buffer &out);
void out_str(Buffer &out, const char *s, size_t size);
void out_str(Buffer &out, std::string_view s);
void out_int(Buffer &out, int64_t val);
void out_dbl(Buffer &out, double val);
void out_err(Buffer &out, uint32_t code, std::string_view msg);
void out_arr(Buffer &out, uint32_t n);

// [Ch.11] 不定长数组延迟回填接口（例如 zquery 事先不知道输出元素个数）
size_t out_begin_arr(Buffer &out);
void out_end_arr(Buffer &out, size_t ctx, uint32_t n);

// [Ch.9] 外层 4 字节响应长度占位与回填接口
void response_begin(Buffer &out, size_t *header);
size_t response_size(const Buffer &out, size_t header);
void response_end(Buffer &out, size_t header);

// ============================================================================
// 教程二进制协议实现类
// ============================================================================
class BinaryProtocol : public IProtocol {
public:
    StepResult try_one_request(Buffer &incoming, Buffer &outgoing, KVStore &store) override;

    const char *name() const override {
        return "binary";
    }

private:
    // 在单线程事件循环中跨请求复用参数视图数组容量，消除每条请求的 vector 堆分配
    std::vector<std::string_view> cmd_buf_;
};
