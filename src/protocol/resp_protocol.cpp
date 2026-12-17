#include "protocol/resp_protocol.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "common/common.hpp"
#include "protocol/binary_protocol.hpp"
#include "storage/kv_store.hpp"

namespace {

constexpr size_t kMaxHeaderLine = 64;   // Multi-Bulk 头行（*<argc> / $<len>）最大字节数
constexpr size_t kMaxTlvDepth = 64;     // TLV 递归转译最大嵌套深度
constexpr size_t kMaxCmdNameLen = 64;   // 命令名最大字节数（超过直接按未知命令处理）

enum class ParseStatus {
    kOk,
    kNeedMore,
    kError
};

inline bool ascii_ieq(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// 严格解析十进制 int64：拒绝空串、空白、前导 '+'、溢出与尾随垃圾
bool parse_strict_i64(std::string_view s, int64_t &out) noexcept {
    if (s.empty()) {
        return false;
    }
    if (s[0] != '-' && !std::isdigit(static_cast<unsigned char>(s[0]))) {
        return false;
    }
    const char *begin = s.data();
    const char *end = begin + s.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out, 10);
    return ec == std::errc{} && ptr == end;
}

// 在 [data, data + size) 中查找严格 CRLF（拒绝裸 LF，并限制头行最大长度）
ParseStatus find_header_crlf(const uint8_t *data, size_t size, size_t &out_len) noexcept {
    const size_t limit = std::min(size, kMaxHeaderLine);
    for (size_t i = 0; i < limit; ++i) {
        if (data[i] == '\n') {
            return ParseStatus::kError;
        }
        if (data[i] == '\r') {
            if (i + 1 >= size) {
                return ParseStatus::kNeedMore;
            }
            if (data[i + 1] != '\n') {
                return ParseStatus::kError;
            }
            out_len = i;
            return ParseStatus::kOk;
        }
    }
    return (size >= kMaxHeaderLine) ? ParseStatus::kError : ParseStatus::kNeedMore;
}

// 解析 RESP2 Multi-Bulk 请求：*<argc>\r\n$<len1>\r\n<bytes1>\r\n...
ParseStatus parse_multibulk(const uint8_t *data,
                            size_t size,
                            std::vector<std::string_view> &out_cmd,
                            size_t &out_consumed) {
    out_cmd.clear();
    out_consumed = 0;

    size_t line_len = 0;
    const ParseStatus st = find_header_crlf(data + 1, size - 1, line_len);
    if (st != ParseStatus::kOk) {
        return st;
    }

    int64_t argc = 0;
    const std::string_view argc_sv(reinterpret_cast<const char *>(data + 1), line_len);
    if (!parse_strict_i64(argc_sv, argc)) {
        return ParseStatus::kError;
    }

    size_t pos = 1 + line_len + 2; // 跳过 "*<argc>\r\n"
    if (argc <= 0) {
        // *-1\r\n 与 *0\r\n 按空命令静默消费，不返回响应
        out_consumed = pos;
        return ParseStatus::kOk;
    }
    if (static_cast<uint64_t>(argc) > k_max_args) {
        return ParseStatus::kError;
    }

    // 禁止在未校验完剩余字节前盲目 reserve(argc)，防止恶意超大计数引发 OOM
    for (int64_t i = 0; i < argc; ++i) {
        if (pos >= size) {
            return ParseStatus::kNeedMore;
        }
        if (data[pos] != '$') {
            return ParseStatus::kError;
        }

        size_t bulk_hdr_len = 0;
        const ParseStatus bst = find_header_crlf(data + pos + 1, size - (pos + 1), bulk_hdr_len);
        if (bst != ParseStatus::kOk) {
            return bst;
        }

        int64_t bulk_len = 0;
        const std::string_view len_sv(reinterpret_cast<const char *>(data + pos + 1), bulk_hdr_len);
        if (!parse_strict_i64(len_sv, bulk_len)) {
            return ParseStatus::kError;
        }
        if (bulk_len < 0 || static_cast<uint64_t>(bulk_len) > k_max_msg) {
            return ParseStatus::kError;
        }

        const size_t body_pos = pos + 1 + bulk_hdr_len + 2;
        const auto ulen = static_cast<size_t>(bulk_len);
        if (body_pos > k_max_msg + 256 || ulen > k_max_msg) {
            return ParseStatus::kError;
        }
        if (size < body_pos || size - body_pos < 2 || size - body_pos - 2 < ulen) {
            return ParseStatus::kNeedMore;
        }
        if (data[body_pos + ulen] != '\r' || data[body_pos + ulen + 1] != '\n') {
            return ParseStatus::kError;
        }

        out_cmd.emplace_back(reinterpret_cast<const char *>(data + body_pos), ulen);
        pos = body_pos + ulen + 2;
    }

    out_consumed = pos;
    return ParseStatus::kOk;
}

// 解析 Inline 文本行命令（兼容 \r\n 与 \n，按空格/Tab 拆分）
ParseStatus parse_inline(const uint8_t *data,
                         size_t size,
                         std::vector<std::string_view> &out_cmd,
                         size_t &out_consumed) {
    out_cmd.clear();
    out_consumed = 0;

    const size_t limit = std::min(size, RespProtocol::kMaxInlineSize + 1);
    size_t nl_pos = limit;
    for (size_t i = 0; i < limit; ++i) {
        if (data[i] == '\n') {
            nl_pos = i;
            break;
        }
    }
    if (nl_pos == limit) {
        return (size > RespProtocol::kMaxInlineSize) ? ParseStatus::kError : ParseStatus::kNeedMore;
    }

    const size_t line_len = (nl_pos > 0 && data[nl_pos - 1] == '\r') ? (nl_pos - 1) : nl_pos;
    size_t cur = 0;
    while (cur < line_len) {
        while (cur < line_len && (data[cur] == ' ' || data[cur] == '\t')) {
            ++cur;
        }
        if (cur >= line_len) {
            break;
        }
        const size_t start = cur;
        while (cur < line_len && data[cur] != ' ' && data[cur] != '\t') {
            ++cur;
        }
        if (out_cmd.size() >= k_max_args) {
            return ParseStatus::kError;
        }
        out_cmd.emplace_back(reinterpret_cast<const char *>(data + start), cur - start);
    }

    out_consumed = nl_pos + 1;
    return ParseStatus::kOk;
}

// ---- RESP2 响应编码辅助函数 ----

void write_resp_simple(Buffer &out, std::string_view msg) {
    out.reserve_extra(1 + msg.size() + 2);
    buf_append_u8(out, '+');
    if (!msg.empty()) {
        buf_append(out, reinterpret_cast<const uint8_t *>(msg.data()), msg.size());
    }
    buf_append(out, reinterpret_cast<const uint8_t *>("\r\n"), 2);
}

void write_resp_err(Buffer &out, std::string_view prefix, std::string_view msg) {
    out.reserve_extra(1 + prefix.size() + 1 + msg.size() + 2);
    buf_append_u8(out, '-');
    buf_append(out, reinterpret_cast<const uint8_t *>(prefix.data()), prefix.size());
    buf_append_u8(out, ' ');
    // 将消息中的 CR/LF 替换为空格，防止错误文本意外破坏 RESP2 帧边界
    for (char ch : msg) {
        const uint8_t byte = (ch == '\r' || ch == '\n') ? static_cast<uint8_t>(' ')
                                                        : static_cast<uint8_t>(ch);
        buf_append_u8(out, byte);
    }
    buf_append(out, reinterpret_cast<const uint8_t *>("\r\n"), 2);
}

void write_resp_int(Buffer &out, int64_t val) {
    char tmp[32];
    const auto [ptr, ec] = std::to_chars(tmp, tmp + sizeof(tmp), val, 10);
    const size_t n = (ec == std::errc{}) ? static_cast<size_t>(ptr - tmp) : 0;
    out.reserve_extra(1 + n + 2);
    buf_append_u8(out, ':');
    buf_append(out, reinterpret_cast<const uint8_t *>(tmp), n);
    buf_append(out, reinterpret_cast<const uint8_t *>("\r\n"), 2);
}

void write_resp_nil(Buffer &out) {
    buf_append(out, reinterpret_cast<const uint8_t *>("$-1\r\n"), 5);
}

void write_resp_bulk(Buffer &out, std::string_view sv) {
    char len_buf[32];
    const auto [ptr, ec] = std::to_chars(len_buf, len_buf + sizeof(len_buf), sv.size(), 10);
    const size_t len_digits = (ec == std::errc{}) ? static_cast<size_t>(ptr - len_buf) : 0;
    out.reserve_extra(1 + len_digits + 2 + sv.size() + 2);
    buf_append_u8(out, '$');
    buf_append(out, reinterpret_cast<const uint8_t *>(len_buf), len_digits);
    buf_append(out, reinterpret_cast<const uint8_t *>("\r\n"), 2);
    if (!sv.empty()) {
        buf_append(out, reinterpret_cast<const uint8_t *>(sv.data()), sv.size());
    }
    buf_append(out, reinterpret_cast<const uint8_t *>("\r\n"), 2);
}

void write_resp_dbl(Buffer &out, double val) {
    if (val == 0.0) {
        val = 0.0; // 将 -0.0 归一化为 "0"
    }
    char tmp[64];
    size_t n = 0;
    if (std::isfinite(val)) {
        const auto [ptr, ec] = std::to_chars(tmp, tmp + sizeof(tmp), val);
        if (ec == std::errc{}) {
            n = static_cast<size_t>(ptr - tmp);
        }
    }
    if (n == 0) {
        const int written = std::snprintf(tmp, sizeof(tmp), "%.17g", val);
        n = (written > 0) ? std::min(static_cast<size_t>(written), sizeof(tmp) - 1) : 0;
    }
    write_resp_bulk(out, std::string_view(tmp, n));
}

void write_resp_arr_header(Buffer &out, uint32_t n) {
    char len_buf[32];
    const auto [ptr, ec] = std::to_chars(len_buf, len_buf + sizeof(len_buf), n, 10);
    const size_t len_digits = (ec == std::errc{}) ? static_cast<size_t>(ptr - len_buf) : 0;
    out.reserve_extra(1 + len_digits + 2);
    buf_append_u8(out, '*');
    buf_append(out, reinterpret_cast<const uint8_t *>(len_buf), len_digits);
    buf_append(out, reinterpret_cast<const uint8_t *>("\r\n"), 2);
}

// ---- 将 KVStore 输出的 TLV 递归线性转译为 RESP2 ----

bool translate_tlv(const uint8_t *data,
                   size_t size,
                   size_t &pos,
                   Buffer &out,
                   bool nil_as_ok,
                   size_t depth) {
    if (depth > kMaxTlvDepth || pos >= size) {
        return false;
    }
    const uint8_t tag = data[pos++];
    switch (tag) {
    case TAG_NIL:
        if (nil_as_ok) {
            write_resp_simple(out, "OK");
        } else {
            write_resp_nil(out);
        }
        return true;

    case TAG_ERR: {
        if (size - pos < 8) {
            return false;
        }
        uint32_t code = 0;
        uint32_t len = 0;
        std::memcpy(&code, data + pos, 4);
        std::memcpy(&len, data + pos + 4, 4);
        pos += 8;
        if (size - pos < len) {
            return false;
        }
        const std::string_view prefix = (code == ERR_BAD_TYP) ? "WRONGTYPE" : "ERR";
        write_resp_err(out, prefix, std::string_view(reinterpret_cast<const char *>(data + pos), len));
        pos += len;
        return true;
    }

    case TAG_STR: {
        if (size - pos < 4) {
            return false;
        }
        uint32_t len = 0;
        std::memcpy(&len, data + pos, 4);
        pos += 4;
        if (size - pos < len) {
            return false;
        }
        write_resp_bulk(out, std::string_view(reinterpret_cast<const char *>(data + pos), len));
        pos += len;
        return true;
    }

    case TAG_INT: {
        if (size - pos < 8) {
            return false;
        }
        int64_t val = 0;
        std::memcpy(&val, data + pos, 8);
        pos += 8;
        write_resp_int(out, val);
        return true;
    }

    case TAG_DBL: {
        if (size - pos < 8) {
            return false;
        }
        double val = 0.0;
        std::memcpy(&val, data + pos, 8);
        pos += 8;
        write_resp_dbl(out, val);
        return true;
    }

    case TAG_ARR: {
        if (size - pos < 4) {
            return false;
        }
        uint32_t n = 0;
        std::memcpy(&n, data + pos, 4);
        pos += 4;
        // 每个 TLV 元素至少占 1 字节，提前拦截异常超大数组计数
        if (static_cast<size_t>(n) > size - pos) {
            return false;
        }
        write_resp_arr_header(out, n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!translate_tlv(data, size, pos, out, false, depth + 1)) {
                return false;
            }
        }
        return true;
    }

    default:
        return false;
    }
}

// 处理 redis-cli / redis-benchmark / redis-py 常用内建命令与握手命令；
// 返回 true 表示已直接写好响应，无需转发给 KVStore。
bool try_handle_builtin(std::vector<std::string_view> &cmd, Buffer &out) {
    const std::string_view op = cmd[0];
    const size_t argc = cmd.size();

    if (op == "ping") {
        if (argc == 1) {
            write_resp_simple(out, "PONG");
        } else if (argc == 2) {
            write_resp_bulk(out, cmd[1]);
        } else {
            write_resp_err(out, "ERR", "wrong number of arguments for 'ping' command");
        }
        return true;
    }
    if (op == "echo") {
        if (argc == 2) {
            write_resp_bulk(out, cmd[1]);
        } else {
            write_resp_err(out, "ERR", "wrong number of arguments for 'echo' command");
        }
        return true;
    }
    if (op == "command") {
        if (argc == 1) {
            write_resp_arr_header(out, 0);
        } else if (ascii_ieq(cmd[1], "count")) {
            write_resp_int(out, 0);
        } else if (ascii_ieq(cmd[1], "docs") || ascii_ieq(cmd[1], "info") ||
                   ascii_ieq(cmd[1], "list")) {
            write_resp_arr_header(out, 0);
        } else {
            write_resp_err(out, "ERR", "unknown command.");
        }
        return true;
    }
    if (op == "hello") {
        if (argc == 1 || (argc == 2 && cmd[1] == "2")) {
            static constexpr std::string_view kHelloResp =
                "*8\r\n"
                "$6\r\nserver\r\n$7\r\nmyredis\r\n"
                "$7\r\nversion\r\n$5\r\n0.1.0\r\n"
                "$5\r\nproto\r\n:2\r\n"
                "$4\r\nmode\r\n$10\r\nstandalone\r\n";
            buf_append(out, reinterpret_cast<const uint8_t *>(kHelloResp.data()), kHelloResp.size());
        } else if (argc > 2 && cmd[1] == "2") {
            write_resp_err(out, "ERR", "unsupported HELLO options.");
        } else {
            write_resp_err(out, "NOPROTO", "sorry, this protocol version is not supported");
        }
        return true;
    }
    if (op == "client") {
        if (argc >= 3 && (ascii_ieq(cmd[1], "setname") || ascii_ieq(cmd[1], "setinfo"))) {
            write_resp_simple(out, "OK");
        } else if (argc == 2 && ascii_ieq(cmd[1], "getname")) {
            write_resp_nil(out);
        } else {
            write_resp_err(out, "ERR", "unknown subcommand.");
        }
        return true;
    }
    if (op == "select") {
        if (argc == 2 && cmd[1] == "0") {
            write_resp_simple(out, "OK");
        } else {
            write_resp_err(out, "ERR", "DB index is out of range.");
        }
        return true;
    }
    if (op == "quit") {
        if (argc == 1) {
            write_resp_simple(out, "OK");
        } else {
            write_resp_err(out, "ERR", "wrong number of arguments for 'quit' command");
        }
        return true;
    }
    if (op == "keys" && argc == 2) {
        if (cmd[1] == "*") {
            cmd.resize(1); // 复用 KVStore 的无参 keys 命令
            return false;
        }
        write_resp_err(out, "ERR", "only 'KEYS' or 'KEYS *' is supported.");
        return true;
    }
    return false;
}

} // namespace

StepResult RespProtocol::try_one_request(Buffer &incoming, Buffer &outgoing, KVStore &store) {
    if (incoming.empty()) {
        return StepResult::kNeedMore;
    }

    const uint8_t *data = incoming.data();
    const size_t size = incoming.size();
    size_t consumed = 0;

    // 1. 解析一条完整 RESP2 请求（未收齐时绝不消费 incoming）
    const ParseStatus st = (data[0] == '*')
                               ? parse_multibulk(data, size, cmd_buf_, consumed)
                               : parse_inline(data, size, cmd_buf_, consumed);
    if (st == ParseStatus::kNeedMore) {
        return StepResult::kNeedMore;
    }
    if (st == ParseStatus::kError) {
        return StepResult::kError;
    }

    // 空行、纯空白行、*0\r\n、*-1\r\n：静默消费并继续处理后续请求
    if (cmd_buf_.empty()) {
        buf_consume(incoming, consumed);
        return StepResult::kContinue;
    }

    // 2. 命令名 ASCII 小写归一化（其余 key/value/参数保持二进制原样）
    if (cmd_buf_[0].size() > kMaxCmdNameLen) {
        write_resp_err(outgoing, "ERR", "unknown command.");
        buf_consume(incoming, consumed);
        return StepResult::kContinue;
    }
    op_lower_.resize(cmd_buf_[0].size());
    for (size_t i = 0; i < cmd_buf_[0].size(); ++i) {
        op_lower_[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(cmd_buf_[0][i])));
    }
    cmd_buf_[0] = op_lower_;

    // 3. 优先处理 RESP2 内建/握手命令，其余转发至 KVStore 并从 TLV 线性转译为 RESP2
    if (!try_handle_builtin(cmd_buf_, outgoing)) {
        const bool is_set = (cmd_buf_[0] == "set");
        tlv_buf_.clear();
        store.do_request(cmd_buf_, tlv_buf_);

        if (tlv_buf_.size() > k_max_msg) {
            write_resp_err(outgoing, "ERR", "response is too big.");
        } else {
            const size_t out_mark = outgoing.size();
            size_t tlv_pos = 0;
            if (!translate_tlv(tlv_buf_.data(), tlv_buf_.size(), tlv_pos, outgoing, is_set, 0) ||
                tlv_pos != tlv_buf_.size()) {
                outgoing.truncate(out_mark);
                write_resp_err(outgoing, "ERR", "internal encoding error.");
            } else if (outgoing.size() - out_mark > k_max_msg) {
                outgoing.truncate(out_mark);
                write_resp_err(outgoing, "ERR", "response is too big.");
            }
        }
    }

    buf_consume(incoming, consumed);
    return StepResult::kContinue;
}
