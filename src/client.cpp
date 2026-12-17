#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "common/buffer.hpp"
#include "common/common.hpp"
#include "protocol/binary_protocol.hpp"

// ============================================================================
// myredis 命令行调试客户端（同步阻塞短连接模式）
//
// 支持三种调试模式（对应全书三个协议演进阶段）：
//   1. --echo <msg>    : Ch.6 原始长度前缀帧 Echo 调试
//                        请求/响应均为 [len: u32][payload: len bytes]
//   2. --v1 <cmd...>   : Ch.7 - Ch.8 简易 V1 协议调试
//                        请求 [outer_len][nstr][len1][str1]...；响应 [outer_len][status][data...]
//   3. <cmd...>（默认）: Ch.9 - Ch.14 完整 TLV 协议递归解码调试
//                        请求格式同 V1；响应 [outer_len][TLV payload]
//
// 注意：本客户端自带完整的请求编码与响应解码逻辑，不依赖 binary_protocol.cpp 中的 TODO 桩，
//       因此从第 6 章到第 14 章都可以随时用来联调排错。
// ============================================================================

namespace {

// 客户端工作协议模式
enum class ClientMode {
    kTlv, // 默认模式：Ch.9-14 递归 TLV 协议
    kV1,  // --v1 模式：Ch.7-8 简易 [status][data] 协议
    kEcho // --echo 模式：Ch.6 原始帧 Echo 回显
};

// RAII 文件描述符封装：
//   利用对象析构自动 ::close(fd)，确保任何错误提前 return 路径都不会泄漏 socket fd；
//   同时禁用拷贝构造与赋值，防止两个对象持有同一 fd 导致重复关闭（double-close）。
struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(const int f) : fd(f) {}
    ~ScopedFd() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
};

void print_usage(const char *prog) {
    std::printf(
        "用法：%s [选项] <命令或消息...>\n"
        "\n"
        "选项：\n"
        "  --host <ip>         服务端 IPv4 地址（默认：127.0.0.1）\n"
        "  --port <port>       服务端端口，范围 1-65535（默认：1234）\n"
        "  --echo <msg>        Ch.6 原始帧 Echo 模式（发送 [len][msg] 并回显）\n"
        "  --v1 <cmd...>       Ch.7-8 V1 协议模式（解析 [status][data] 响应）\n"
        "  -h, --help          显示本帮助信息\n"
        "\n"
        "示例：\n"
        "  %s --echo \"hello myredis\"              # Ch.6 回显调试\n"
        "  %s --v1 set name alice                 # Ch.7-8 设置键值\n"
        "  %s --v1 get name                       # Ch.7-8 读取键值\n"
        "  %s set score 100                       # Ch.9-14 默认 TLV 模式\n"
        "  %s zadd rank -1.5 alice                # Ch.11 有序集合（支持负数参数）\n"
        "  %s zquery rank -10 \"\" 0 10             # Ch.11 范围查询\n",
        prog, prog, prog, prog, prog, prog, prog);
}

// 严格解析非负 64 位整数（拒绝空串、负数、溢出与非法尾部字符）
bool parse_u64(const char *str, uint64_t &out) {
    if (!str || str[0] == '\0' || !std::isdigit(static_cast<unsigned char>(str[0]))) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    const unsigned long long val = std::strtoull(str, &end, 10);
    if (errno == ERANGE || !end || *end != '\0') {
        return false;
    }
    out = static_cast<uint64_t>(val);
    return true;
}

// 从阻塞 TCP socket 精确读取 n 字节（Ch.4 核心基础函数）。
// 为什么必须用 while 循环而不能只调一次 read()？
//   1. TCP 是字节流协议，数据包可能被拆分成多个分段到达，单次 read() 可能只返回部分字节（短读）；
//   2. 阻塞中的 read() 可能被系统信号打断并返回 -1 且 errno == EINTR，此时并非真正出错，必须重试；
//   3. 只有当 read() 返回 0 时才表示对端关闭连接（EOF），此时提前返回失败。
int read_full(const int fd, uint8_t *buf, const size_t n) {
    size_t offset = 0;
    while (offset < n) {
        const ssize_t rv = ::read(fd, buf + offset, n - offset);
        if (rv < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::fprintf(stderr, "[client] read() 失败: %s\n", std::strerror(errno));
            return -1;
        }
        if (rv == 0) {
            std::fprintf(stderr, "[client] 服务端提前关闭连接（EOF）\n");
            return -1;
        }
        offset += static_cast<size_t>(rv);
    }
    return 0;
}

// 向阻塞 TCP socket 精确写入全部 n 字节（Ch.4 核心基础函数）。
// 当发送缓冲区剩余空间不足 n 字节时，单次 write() 只会写入一部分（短写）；
// 同样需要循环推进 offset 并忽略 EINTR，直到所有字节全部交给内核发送缓冲。
int write_all(const int fd, const uint8_t *buf, const size_t n) {
    size_t offset = 0;
    while (offset < n) {
        const ssize_t rv = ::write(fd, buf + offset, n - offset);
        if (rv < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::fprintf(stderr, "[client] write() 失败: %s\n", std::strerror(errno));
            return -1;
        }
        if (rv == 0) {
            std::fprintf(stderr, "[client] write() 返回 0，写入中断\n");
            return -1;
        }
        offset += static_cast<size_t>(rv);
    }
    return 0;
}

// 建立到指定 IPv4 地址与端口的同步 TCP 连接（完成三次握手）
int connect_server(const std::string &host, uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        std::fprintf(stderr, "[client] socket() 失败: %s\n", std::strerror(errno));
        return -1;
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    // TCP/IP 协议头要求端口号使用网络字节序（大端序），必须通过 htons() 转换
    addr.sin_port = htons(port);
    const char *ip_str = (host == "localhost") ? "127.0.0.1" : host.c_str();
    // inet_pton 将点分十进制 IPv4 字符串转换为 32 位网络字节序二进制地址
    if (::inet_pton(AF_INET, ip_str, &addr.sin_addr) != 1) {
        std::fprintf(stderr, "[client] 无效的 IPv4 地址: %s\n", host.c_str());
        ::close(fd);
        return -1;
    }

    if (::connect(fd, reinterpret_cast<const struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        std::fprintf(stderr,
                     "[client] 连接 %s:%u 失败: %s\n",
                     host.c_str(),
                     static_cast<unsigned>(port),
                     std::strerror(errno));
        ::close(fd);
        return -1;
    }

    return fd;
}

// 安全打印二进制字节串（支持任意二进制数据与 '\0'，不可见字节按 \xHH 转义避免弄乱终端）
void print_bytes_escaped(const uint8_t *data, const size_t len) {
    for (size_t i = 0; i < len; ++i) {
        const unsigned char ch = data[i];
        if (ch >= 0x20 && ch <= 0x7E) {
            std::putchar(static_cast<int>(ch));
        } else if (ch == '\n') {
            std::fputs("\\n", stdout);
        } else if (ch == '\r') {
            std::fputs("\\r", stdout);
        } else if (ch == '\t') {
            std::fputs("\\t", stdout);
        } else {
            std::printf("\\x%02x", static_cast<unsigned>(ch));
        }
    }
}

// 编码并发送 Ch.7 - Ch.14 通用命令请求帧（所有整型均为小端序）：
//   +---------------+-----------+----------+---------+-----+----------+---------+
//   | outer_len:u32 | nstr: u32 | len1:u32 | str1... | ... | lenN:u32 | strN... |
//   +---------------+-----------+----------+---------+-----+----------+---------+
//   |<-- 4 字节头 ->|<-------------------- outer_len 字节载荷 ----------------->|
bool send_cmd_request(const int fd, const std::vector<std::string> &cmd) {
    size_t payload_len = 4; // nstr 字段本身占 4 字节
    for (const std::string &s : cmd) {
        if (s.size() > k_max_msg || payload_len + 4 + s.size() > k_max_msg) {
            std::fprintf(stderr, "[client] 错误：请求长度超过上限 %zu 字节\n", k_max_msg);
            return false;
        }
        payload_len += 4 + s.size();
    }

    Buffer buf;
    buf.reserve(4 + payload_len);
    buf_append_u32(buf, static_cast<uint32_t>(payload_len));
    buf_append_u32(buf, static_cast<uint32_t>(cmd.size()));
    for (const std::string &s : cmd) {
        buf_append_u32(buf, static_cast<uint32_t>(s.size()));
        if (!s.empty()) {
            buf_append(buf, reinterpret_cast<const uint8_t *>(s.data()), s.size());
        }
    }

    return write_all(fd, buf.data(), buf.size()) == 0;
}

// 按“4 字节小端长度头 + 载荷体”两段式读取一条完整响应帧（三种模式共用）
bool recv_frame(int fd, Buffer &payload) {
    uint8_t header[4];
    if (read_full(fd, header, sizeof(header)) != 0) {
        return false;
    }

    // 使用 std::memcpy 读取小端 u32，避免指针强转触发严格别名或内存对齐未定义行为
    uint32_t len = 0;
    std::memcpy(&len, header, 4);
    if (len > k_max_msg) {
        std::fprintf(stderr, "[client] 错误：服务端返回帧超长（%u 字节）\n", len);
        return false;
    }

    // 直接读取到 Buffer 未初始化预留区，省去冗余零初始化
    payload.clear();
    if (len > 0) {
        uint8_t *dst = payload.prepare_write(len);
        if (read_full(fd, dst, len) != 0) {
            return false;
        }
        payload.commit_write(len);
    }
    return true;
}

// 将 Ch.7-8 V1 响应状态码映射为可读字符串
const char *v1_status_name(uint32_t status) {
    switch (status) {
    case RES_OK:
        return "OK";
    case RES_ERR:
        return "ERR";
    case RES_NX:
        return "NX";
    default:
        return "UNKNOWN";
    }
}

void print_indent(int indent) {
    for (int i = 0; i < indent; ++i) {
        std::putchar(' ');
    }
}

// 递归解码并打印 Ch.9-14 TLV（Tag-Length-Value）响应载荷，返回本值消耗的字节数；格式非法返回 -1。
// 各类型二进制布局（所有整型均为小端序）：
//   - TAG_NIL (0): [tag: u8]
//   - TAG_ERR (1): [tag: u8][code: u32][len: u32][msg: len bytes]
//   - TAG_STR (2): [tag: u8][len: u32][bytes: len bytes]
//   - TAG_INT (3): [tag: u8][val: i64]
//   - TAG_DBL (4): [tag: u8][val: f64]
//   - TAG_ARR (5): [tag: u8][n: u32][elem_0]...[elem_{n-1}]（每个元素递归遵循上述 TLV 规则）
ssize_t print_tlv_value(const uint8_t *data, size_t size, int indent, int depth) {
    // 限制数组最大递归深度，防止恶意或畸形报文引起调用栈溢出
    constexpr int kMaxRecursionDepth = 64;
    if (depth > kMaxRecursionDepth) {
        std::fprintf(stderr, "[client] 错误：TLV 数组嵌套层级过深\n");
        return -1;
    }
    if (size < 1) {
        std::fprintf(stderr, "[client] 错误：TLV 响应被截断（缺少 tag 字节）\n");
        return -1;
    }

    const uint8_t tag = data[0];
    switch (tag) {
    case TAG_NIL: {
        print_indent(indent);
        std::printf("(nil)\n");
        return 1;
    }
    case TAG_ERR: {
        if (size < 1 + 8) {
            std::fprintf(stderr, "[client] 错误：TAG_ERR 头部截断\n");
            return -1;
        }
        uint32_t code = 0;
        uint32_t len = 0;
        std::memcpy(&code, data + 1, 4);
        std::memcpy(&len, data + 5, 4);
        if (size < 1 + 8 + static_cast<size_t>(len)) {
            std::fprintf(stderr, "[client] 错误：TAG_ERR 消息体截断\n");
            return -1;
        }
        print_indent(indent);
        std::printf("(err) %u ", code);
        print_bytes_escaped(data + 9, len);
        std::putchar('\n');
        return static_cast<ssize_t>(1 + 8 + static_cast<size_t>(len));
    }
    case TAG_STR: {
        if (size < 1 + 4) {
            std::fprintf(stderr, "[client] 错误：TAG_STR 长度字段截断\n");
            return -1;
        }
        uint32_t len = 0;
        std::memcpy(&len, data + 1, 4);
        if (size < 1 + 4 + static_cast<size_t>(len)) {
            std::fprintf(stderr, "[client] 错误：TAG_STR 字符串体截断\n");
            return -1;
        }
        print_indent(indent);
        std::printf("(str) ");
        print_bytes_escaped(data + 5, len);
        std::putchar('\n');
        return static_cast<ssize_t>(1 + 4 + static_cast<size_t>(len));
    }
    case TAG_INT: {
        if (size < 1 + 8) {
            std::fprintf(stderr, "[client] 错误：TAG_INT 数据截断\n");
            return -1;
        }
        int64_t val = 0;
        std::memcpy(&val, data + 1, 8);
        print_indent(indent);
        std::printf("(int) %lld\n", static_cast<long long>(val));
        return 1 + 8;
    }
    case TAG_DBL: {
        if (size < 1 + 8) {
            std::fprintf(stderr, "[client] 错误：TAG_DBL 数据截断\n");
            return -1;
        }
        double val = 0.0;
        std::memcpy(&val, data + 1, 8);
        print_indent(indent);
        std::printf("(dbl) %.15g\n", val);
        return 1 + 8;
    }
    case TAG_ARR: {
        if (size < 1 + 4) {
            std::fprintf(stderr, "[client] 错误：TAG_ARR 长度字段截断\n");
            return -1;
        }
        uint32_t n = 0;
        std::memcpy(&n, data + 1, 4);
        print_indent(indent);
        std::printf("(arr) len=%u\n", n);

        size_t consumed = 1 + 4;
        for (uint32_t i = 0; i < n; ++i) {
            const ssize_t rv =
                print_tlv_value(data + consumed, size - consumed, indent + 2, depth + 1);
            if (rv < 0) {
                return -1;
            }
            consumed += static_cast<size_t>(rv);
        }

        print_indent(indent);
        std::printf("(arr) end\n");
        return static_cast<ssize_t>(consumed);
    }
    default:
        std::fprintf(stderr, "[client] 错误：未知的 TLV 类型标签 %u\n", static_cast<unsigned>(tag));
        return -1;
    }
}

} // namespace

int main(int argc, char **argv) {
    // 忽略 SIGPIPE，避免服务端主动断开时客户端异常终止
    struct sigaction sa{};
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)::sigaction(SIGPIPE, &sa, nullptr);

    std::string host = "127.0.0.1";
    uint16_t port = 1234;
    ClientMode mode = ClientMode::kTlv;
    bool mode_set = false;
    std::vector<std::string> args;

    int i = 1;
    while (i < argc) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "--") {
            ++i;
            break;
        }
        if (arg == "--host") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[client] 错误：--host 缺少参数值\n");
                return 1;
            }
            host = argv[i + 1];
            i += 2;
            continue;
        }
        if (arg == "--port") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[client] 错误：--port 缺少参数值\n");
                return 1;
            }
            uint64_t port_val = 0;
            if (!parse_u64(argv[i + 1], port_val) || port_val == 0 || port_val > 65535) {
                std::fprintf(stderr, "[client] 错误：无效端口号（必须为 1-65535 整数）\n");
                return 1;
            }
            port = static_cast<uint16_t>(port_val);
            i += 2;
            continue;
        }
        if (arg == "--echo") {
            if (mode_set && mode != ClientMode::kEcho) {
                std::fprintf(stderr, "[client] 错误：--echo 与 --v1 不能同时指定\n");
                return 1;
            }
            mode = ClientMode::kEcho;
            mode_set = true;
            ++i;
            continue;
        }
        if (arg == "--v1") {
            if (mode_set && mode != ClientMode::kV1) {
                std::fprintf(stderr, "[client] 错误：--echo 与 --v1 不能同时指定\n");
                return 1;
            }
            mode = ClientMode::kV1;
            mode_set = true;
            ++i;
            continue;
        }
        if (arg.size() >= 2 && arg[0] == '-' && arg[1] == '-') {
            std::fprintf(stderr, "[client] 错误：未知选项 '%s'（使用 --help 查看帮助）\n", arg.c_str());
            return 1;
        }
        // 遇到第一个非选项参数后，其余全部原样作为命令/消息参数（保留如 -1.5 等负数值）
        break;
    }

    for (; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }

    if (args.empty()) {
        std::fprintf(stderr, "[client] 错误：请提供要发送的消息或命令\n\n");
        print_usage(argv[0]);
        return 1;
    }

    const int raw_fd = connect_server(host, port);
    if (raw_fd < 0) {
        return 1;
    }
    ScopedFd sock(raw_fd);

    // ------------------------------------------------------------------------
    // 模式 1：Ch.6 Echo 原始帧调试
    // 线格式：请求与响应均为 [len: u32][payload: len bytes]
    // ------------------------------------------------------------------------
    if (mode == ClientMode::kEcho) {
        // 将多个词用空格拼接为单条回显消息（单个参数时保持完全原样，支持空串）
        std::string msg = args[0];
        for (size_t idx = 1; idx < args.size(); ++idx) {
            msg.push_back(' ');
            msg += args[idx];
        }
        if (msg.size() > k_max_msg) {
            std::fprintf(stderr, "[client] 错误：消息超过上限 %zu 字节\n", k_max_msg);
            return 1;
        }

        Buffer req;
        req.reserve(4 + msg.size());
        buf_append_u32(req, static_cast<uint32_t>(msg.size()));
        if (!msg.empty()) {
            buf_append(req, reinterpret_cast<const uint8_t *>(msg.data()), msg.size());
        }
        if (write_all(sock.fd, req.data(), req.size()) != 0) {
            return 1;
        }

        Buffer resp;
        if (!recv_frame(sock.fd, resp)) {
            return 1;
        }

        std::printf("[echo] (len=%zu) ", resp.size());
        print_bytes_escaped(resp.data(), resp.size());
        std::putchar('\n');
        return 0;
    }

    // ------------------------------------------------------------------------
    // 模式 2 与 模式 3 共用请求编码：[outer_len: u32][nstr: u32][len1][str1]...
    // ------------------------------------------------------------------------
    if (!send_cmd_request(sock.fd, args)) {
        return 1;
    }

    Buffer resp;
    if (!recv_frame(sock.fd, resp)) {
        return 1;
    }

    // ------------------------------------------------------------------------
    // 模式 2：Ch.7 - Ch.8 V1 响应解析
    // 响应载荷格式：[status: u32 (0=OK, 1=ERR, 2=NX)][data: 剩余全部字节]
    // ------------------------------------------------------------------------
    if (mode == ClientMode::kV1) {
        if (resp.size() < 4) {
            std::fprintf(stderr, "[client] 错误：V1 响应长度不足 4 字节（实际 %zu 字节）\n", resp.size());
            return 1;
        }
        uint32_t status = 0;
        std::memcpy(&status, resp.data(), 4);
        const size_t data_len = resp.size() - 4;
        std::printf("[v1] status=%u (%s) data=\"", status, v1_status_name(status));
        if (data_len > 0) {
            print_bytes_escaped(resp.data() + 4, data_len);
        }
        std::printf("\"\n");
        return 0;
    }

    // ------------------------------------------------------------------------
    // 模式 3（默认）：Ch.9 - Ch.14 递归 TLV 响应解码
    // 除了解码成功，还必须确认恰好消费完全部字节（无多余尾部垃圾字节）
    // ------------------------------------------------------------------------
    const ssize_t consumed = print_tlv_value(resp.data(), resp.size(), 0, 0);
    if (consumed < 0 || static_cast<size_t>(consumed) != resp.size()) {
        if (consumed >= 0) {
            std::fprintf(stderr,
                         "[client] 错误：TLV 响应存在多余尾部字节（已解析 %zd / 共 %zu 字节）\n",
                         consumed,
                         resp.size());
        }
        std::fprintf(stderr,
                     "[client] 提示：若服务端仍处于 Ch.6 Echo 模式请加 --echo；若处于 Ch.7-8 模式请加 --v1\n");
        return 1;
    }

    return 0;
}
