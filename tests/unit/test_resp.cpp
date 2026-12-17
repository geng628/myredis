// ============================================================================
// Stage 5 单元测试：RESP2 协议适配器（src/protocol/resp_protocol.{hpp,cpp}）
//
// 校验核心契约与边界场景：
//   1. Multi-Bulk 基础 CRUD（SET/GET/DEL/KEYS/KEYS */KEYS foo*）
//   2. 命令名大小写不敏感（SeT/gEt/PiNg/eChO）且参数保持原样
//   3. 二进制安全（空字符串、含 '\0' 与 "\r\n" 的 key/value）
//   4. 逐字节半包（未收齐时返回 kNeedMore 且不得消费 incoming）
//   5. 粘包 / Pipeline（一次塞入 10 条请求连续返回 kContinue）
//   6. Inline 命令（PING\r\n、PING hi\n、空行、纯空白行、*-1、*0）
//   7. ZSet / TTL / -WRONGTYPE / 非法参数 -ERR / -0.0 归一化为 "0"
//   8. 客户端握手命令（COMMAND / HELLO / CLIENT / SELECT / QUIT）
//   9. 畸形协议拦截（非法计数、超大计数、非 '$' 开头、缺 CRLF、裸 LF、超长 Inline）
// ============================================================================

#include "protocol/resp_protocol.hpp"
#include "storage/kv_store.hpp"

#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr const char *kHint =
    "提示：请检查 src/protocol/resp_protocol.cpp [Stage 5] 的拆包、握手与 TLV 转译逻辑。";

struct TestFailure {
    std::string message;
};

void fail_test(const char *case_name, int line, const std::string &detail) {
    std::ostringstream oss;
    oss << "[FAIL] test_resp :: " << case_name << " (line " << line << ")\n"
        << "  原因: " << detail << "\n"
        << "  " << kHint;
    throw TestFailure{oss.str()};
}

#define CHECK_TRUE(case_name, cond, detail_expr)          \
    do {                                                  \
        if (!(cond)) {                                    \
            std::ostringstream _oss;                      \
            _oss << detail_expr;                          \
            fail_test((case_name), __LINE__, _oss.str()); \
        }                                                 \
    } while (0)

std::string encode_cmd(const std::vector<std::string_view> &args) {
    std::string out = "*" + std::to_string(args.size()) + "\r\n";
    for (std::string_view a : args) {
        out += "$" + std::to_string(a.size()) + "\r\n";
        out.append(a.data(), a.size());
        out += "\r\n";
    }
    return out;
}

void feed(Buffer &buf, std::string_view sv) {
    if (!sv.empty()) {
        buf_append(buf, reinterpret_cast<const uint8_t *>(sv.data()), sv.size());
    }
}

std::string drain(Buffer &buf) {
    std::string s(reinterpret_cast<const char *>(buf.data()), buf.size());
    buf.consume(buf.size());
    return s;
}

std::string run_raw(RespProtocol &proto, KVStore &store, std::string_view raw, StepResult expect_st = StepResult::kContinue) {
    Buffer in;
    Buffer out;
    feed(in, raw);
    const StepResult st = proto.try_one_request(in, out, store);
    CHECK_TRUE("run_raw", st == expect_st, "状态码不匹配: 实际=" << static_cast<int>(st)
                                                                 << " 预期=" << static_cast<int>(expect_st));
    return drain(out);
}

std::string run_cmd(RespProtocol &proto, KVStore &store, const std::vector<std::string_view> &args) {
    return run_raw(proto, store, encode_cmd(args), StepResult::kContinue);
}

void test_basic_crud_and_case() {
    KVStore store;
    RespProtocol proto;

    CHECK_TRUE("basic_crud", std::string_view(proto.name()) == "resp2", "协议名应为 resp2");
    CHECK_TRUE("basic_crud", run_cmd(proto, store, {"SeT", "Name", "Crane"}) == "+OK\r\n", "SET 应返回 +OK");
    CHECK_TRUE("basic_crud", run_cmd(proto, store, {"gEt", "Name"}) == "$5\r\nCrane\r\n", "GET 命中失败");
    CHECK_TRUE("basic_crud", run_cmd(proto, store, {"GET", "name"}) == "$-1\r\n", "key 应区分大小写");
    CHECK_TRUE("basic_crud", run_cmd(proto, store, {"KEYS"}) == "*1\r\n$4\r\nName\r\n", "KEYS 返回异常");
    CHECK_TRUE("basic_crud", run_cmd(proto, store, {"KEYS", "*"}) == "*1\r\n$4\r\nName\r\n", "KEYS * 返回异常");
    const std::string bad_keys = run_cmd(proto, store, {"KEYS", "foo*"});
    CHECK_TRUE("basic_crud", bad_keys.rfind("-ERR ", 0) == 0, "KEYS foo* 应返回 -ERR, 实际=" << bad_keys);
    CHECK_TRUE("basic_crud", run_cmd(proto, store, {"dEl", "Name"}) == ":1\r\n", "DEL 存在键应返回 :1");
    CHECK_TRUE("basic_crud", run_cmd(proto, store, {"DEL", "Name"}) == ":0\r\n", "DEL 不存在键应返回 :0");
    CHECK_TRUE("basic_crud", run_cmd(proto, store, {"KEYS", "*"}) == "*0\r\n", "空库 KEYS * 应返回 *0");
}

void test_binary_safety() {
    KVStore store;
    RespProtocol proto;

    const std::string bin_key("k\0a\r\nb", 6);
    const std::string bin_val("v\0\r\n123\0", 8);
    CHECK_TRUE("binary_safety", run_cmd(proto, store, {"SET", bin_key, bin_val}) == "+OK\r\n", "二进制 SET 失败");
    const std::string expected_get = "$8\r\n" + bin_val + "\r\n";
    CHECK_TRUE("binary_safety", run_cmd(proto, store, {"GET", bin_key}) == expected_get, "二进制 GET 不一致");

    CHECK_TRUE("binary_safety", run_cmd(proto, store, {"SET", "empty", ""}) == "+OK\r\n", "空值 SET 失败");
    CHECK_TRUE("binary_safety", run_cmd(proto, store, {"GET", "empty"}) == "$0\r\n\r\n", "空值 GET 应返回 $0\\r\\n\\r\\n");
}

void test_half_packet_and_pipeline() {
    KVStore store;
    RespProtocol proto;

    // 1. 逐字节半包：末字节前始终 kNeedMore 且 incoming.size() 递增不被消费
    const std::string frame = encode_cmd({"SET", "hp", "value_123"});
    Buffer in;
    Buffer out;
    for (size_t i = 0; i + 1 < frame.size(); ++i) {
        buf_append_u8(in, static_cast<uint8_t>(frame[i]));
        const StepResult st = proto.try_one_request(in, out, store);
        CHECK_TRUE("half_packet", st == StepResult::kNeedMore, "半包第 " << i << " 字节应返回 kNeedMore");
        CHECK_TRUE("half_packet", in.size() == i + 1, "kNeedMore 不得消费 incoming");
        CHECK_TRUE("half_packet", out.empty(), "kNeedMore 不得写 outgoing");
    }
    buf_append_u8(in, static_cast<uint8_t>(frame.back()));
    CHECK_TRUE("half_packet", proto.try_one_request(in, out, store) == StepResult::kContinue, "末字节应完成解析");
    CHECK_TRUE("half_packet", in.empty() && drain(out) == "+OK\r\n", "半包结果错误");

    // 2. 粘包 / Pipeline：一次写入 10 条请求，连续返回 10 次 kContinue + 1 次 kNeedMore
    std::string batch;
    std::string expect;
    for (int i = 0; i < 10; ++i) {
        const std::string k = "p" + std::to_string(i);
        batch += encode_cmd({"SET", k, "ok"});
        expect += "+OK\r\n";
    }
    feed(in, batch);
    for (int i = 0; i < 10; ++i) {
        CHECK_TRUE("pipeline", proto.try_one_request(in, out, store) == StepResult::kContinue,
                   "Pipeline 第 " << i << " 条应返回 kContinue");
    }
    CHECK_TRUE("pipeline", proto.try_one_request(in, out, store) == StepResult::kNeedMore, "消费完应返回 kNeedMore");
    CHECK_TRUE("pipeline", in.empty() && drain(out) == expect, "Pipeline 响应序列不匹配");
}

void test_inline_and_empty() {
    KVStore store;
    RespProtocol proto;

    CHECK_TRUE("inline", run_raw(proto, store, "PING\r\n") == "+PONG\r\n", "Inline PING 应返回 +PONG");
    CHECK_TRUE("inline", run_raw(proto, store, "PiNg hi\n") == "$2\r\nhi\r\n", "Inline LF PING hi 失败");
    CHECK_TRUE("inline", run_raw(proto, store, "\r\n") == "", "空行应静默消费");
    CHECK_TRUE("inline", run_raw(proto, store, "   \t \r\n") == "", "纯空白行应静默消费");
    CHECK_TRUE("inline", run_raw(proto, store, "*0\r\n") == "", "*0 应静默消费");
    CHECK_TRUE("inline", run_raw(proto, store, "*-1\r\n") == "", "*-1 应静默消费");
}

void test_zset_ttl_and_errors() {
    KVStore store;
    RespProtocol proto;

    CHECK_TRUE("zset_ttl", run_cmd(proto, store, {"ZADD", "rank", "-0.0", "zero"}) == ":1\r\n", "ZADD -0.0 失败");
    CHECK_TRUE("zset_ttl", run_cmd(proto, store, {"ZSCORE", "rank", "zero"}) == "$1\r\n0\r\n", "-0.0 应归一化为 0");
    CHECK_TRUE("zset_ttl", run_cmd(proto, store, {"ZADD", "rank", "2.5", "alice"}) == ":1\r\n", "ZADD alice 失败");
    const std::string zq = run_cmd(proto, store, {"ZQUERY", "rank", "-1", "", "0", "10"});
    CHECK_TRUE("zset_ttl", zq == "*4\r\n$4\r\nzero\r\n$1\r\n0\r\n$5\r\nalice\r\n$3\r\n2.5\r\n",
               "ZQUERY 输出异常: " << zq);
    CHECK_TRUE("zset_ttl", run_cmd(proto, store, {"ZREM", "rank", "zero"}) == ":1\r\n", "ZREM 失败");

    // 类型冲突 -> -WRONGTYPE
    const std::string wt = run_cmd(proto, store, {"GET", "rank"});
    CHECK_TRUE("zset_ttl", wt.rfind("-WRONGTYPE ", 0) == 0, "类型冲突应返回 -WRONGTYPE, 实际=" << wt);

    // 非法浮点参数 -> -ERR
    const std::string bad_num = run_cmd(proto, store, {"ZADD", "rank", "not_a_num", "bob"});
    CHECK_TRUE("zset_ttl", bad_num.rfind("-ERR ", 0) == 0, "非法数字应返回 -ERR, 实际=" << bad_num);

    // TTL
    CHECK_TRUE("zset_ttl", run_cmd(proto, store, {"PTTL", "missing"}) == ":-2\r\n", "不存在键 PTTL 应为 -2");
    CHECK_TRUE("zset_ttl", run_cmd(proto, store, {"PTTL", "rank"}) == ":-1\r\n", "无 TTL 键 PTTL 应为 -1");
    CHECK_TRUE("zset_ttl", run_cmd(proto, store, {"PEXPIRE", "rank", "5000"}) == ":1\r\n", "PEXPIRE 失败");
    const std::string ttl = run_cmd(proto, store, {"PTTL", "rank"});
    CHECK_TRUE("zset_ttl", ttl.size() >= 4 && ttl[0] == ':' && ttl[1] != '-', "设置 TTL 后 PTTL 应为非负整数, 实际=" << ttl);
}

void test_handshake_commands() {
    KVStore store;
    RespProtocol proto;

    CHECK_TRUE("handshake", run_cmd(proto, store, {"eChO", "abc"}) == "$3\r\nabc\r\n", "ECHO 失败");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"COMMAND"}) == "*0\r\n", "COMMAND 应返回 *0");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"COMMAND", "DOCS"}) == "*0\r\n", "COMMAND DOCS 应返回 *0");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"COMMAND", "COUNT"}) == ":0\r\n", "COMMAND COUNT 应返回 :0");
    const std::string h2 = run_cmd(proto, store, {"HELLO", "2"});
    CHECK_TRUE("handshake", h2.rfind("*8\r\n", 0) == 0 && h2.find("myredis") != std::string::npos, "HELLO 2 失败");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"HELLO"}) == h2, "HELLO 无参应同 HELLO 2");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"HELLO", "3"}).rfind("-NOPROTO ", 0) == 0, "HELLO 3 应返回 -NOPROTO");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"CLIENT", "SETINFO", "LIB-NAME", "redis-py"}) == "+OK\r\n",
               "CLIENT SETINFO 失败");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"CLIENT", "SETNAME", "c1"}) == "+OK\r\n", "CLIENT SETNAME 失败");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"CLIENT", "GETNAME"}) == "$-1\r\n", "CLIENT GETNAME 失败");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"SELECT", "0"}) == "+OK\r\n", "SELECT 0 失败");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"SELECT", "1"}).rfind("-ERR ", 0) == 0, "SELECT 1 应报错");
    CHECK_TRUE("handshake", run_cmd(proto, store, {"QUIT"}) == "+OK\r\n", "QUIT 应返回 +OK");
}

void test_malformed_frames() {
    KVStore store;
    RespProtocol proto;

    const std::vector<std::string> bad_inputs = {
        "*abc\r\n",
        "*999999999\r\n",
        "*+1\r\n$1\r\na\r\n",
        "*1\r\n+not_bulk\r\n",
        "*1\r\n$-1\r\n",
        "*1\r\n$33554433\r\n", // 超过 k_max_msg (32MB)
        "*1\r\n$2\r\nabXX",
        "*1\n$1\r\na\r\n",     // Multi-Bulk 头行裸 LF
        "*1\r\n$1\na\r\n",     // Bulk 长度行裸 LF
        std::string(RespProtocol::kMaxInlineSize + 1, 'A'),
    };
    for (const std::string &bad : bad_inputs) {
        (void)run_raw(proto, store, bad, StepResult::kError);
    }
}

} // namespace

int main() {
    try {
        test_basic_crud_and_case();
        test_binary_safety();
        test_half_packet_and_pipeline();
        test_inline_and_empty();
        test_zset_ttl_and_errors();
        test_handshake_commands();
        test_malformed_frames();
        std::cout << "[PASS] test_resp 全部 7 组用例通过！\n";
        return 0;
    } catch (const TestFailure &e) {
        std::cerr << e.message << "\n";
        return 1;
    }
}
