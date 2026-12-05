#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "common/buffer.h"
#include "common/common.h"
#include "protocol/codec.h"

namespace {

class ScopedFd {
public:
    explicit ScopedFd(int fd = -1) noexcept : fd_(fd) {}
    ~ScopedFd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    int get() const noexcept { return fd_; }

private:
    int fd_ = -1;
};

void ignore_sigpipe() noexcept {
    struct sigaction sa{};
    sa.sa_handler = SIG_IGN;
    ::sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGPIPE, &sa, nullptr);
}

void print_usage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s [--host <ip>] [--port <1-65535>] [--pipeline] [msg1 msg2 ...]\n"
                 "Options:\n"
                 "  --host <ip>   Server IPv4 address or hostname (default: 127.0.0.1)\n"
                 "  --port <port> Server port (default: %u)\n"
                 "  --pipeline    Send all messages in one pipelined batch before reading replies\n"
                 "  -h, --help    Show this help message\n"
                 "\n"
                 "If no messages are provided, sends a default demo sequence:\n"
                 "  PING, hello, pipelined-msg\n",
                 prog,
                 static_cast<unsigned>(myredis::kDefaultPort));
}

bool parse_port(const char* str, uint16_t& out_port) {
    if (str == nullptr || str[0] == '\0') {
        return false;
    }
    unsigned long val = 0;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(str); *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        val = val * 10u + static_cast<unsigned long>(*p - '0');
        if (val > std::numeric_limits<uint16_t>::max()) {
            return false;
        }
    }
    if (val == 0) {
        return false;
    }
    out_port = static_cast<uint16_t>(val);
    return true;
}

// 阻塞循环写入全部 len 字节，正确处理短写与 EINTR（对应原书第 4 章 write_all）。
bool write_all(int fd, const uint8_t* data, size_t len) {
    size_t written = 0;
    while (written < len) {
        ssize_t rv = ::write(fd, data + written, len - written);
        if (rv < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::fprintf(stderr, "Error: write() failed: %s\n", std::strerror(errno));
            return false;
        }
        if (rv == 0) {
            std::fprintf(stderr, "Error: unexpected zero-byte write()\n");
            return false;
        }
        written += static_cast<size_t>(rv);
    }
    return true;
}

// 阻塞循环读取恰好 len 字节，正确处理 TCP 拆包与 EINTR（对应原书第 4 章 read_full）。
bool read_full(int fd, uint8_t* buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        ssize_t rv = ::read(fd, buf + total, len - total);
        if (rv < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::fprintf(stderr, "Error: read() failed: %s\n", std::strerror(errno));
            return false;
        }
        if (rv == 0) {
            std::fprintf(stderr, "Error: unexpected EOF from server\n");
            return false;
        }
        total += static_cast<size_t>(rv);
    }
    return true;
}

int connect_to_server(const std::string& host, uint16_t port) {
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        // 回退使用 getaddrinfo 支持 localhost 等主机名解析。
        struct addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &res);
        if (rc != 0 || res == nullptr) {
            std::fprintf(stderr, "Error: failed to resolve host '%s': %s\n",
                         host.c_str(),
                         ::gai_strerror(rc));
            return -1;
        }
        const auto* resolved = reinterpret_cast<const struct sockaddr_in*>(res->ai_addr);
        addr.sin_addr = resolved->sin_addr;
        ::freeaddrinfo(res);
    }

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        std::fprintf(stderr, "Error: socket() failed: %s\n", std::strerror(errno));
        return -1;
    }

    int nodelay = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    while (::connect(fd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        if (errno == EINTR) {
            continue;
        }
        std::fprintf(stderr, "Error: connect(%s:%u) failed: %s\n",
                     host.c_str(),
                     static_cast<unsigned>(port),
                     std::strerror(errno));
        ::close(fd);
        return -1;
    }

    return fd;
}

// 按长度前缀帧格式从 fd 读取一条完整响应，并复用 protocol/codec.h 解码校验。
bool read_one_response(int fd, std::string& out_payload) {
    uint8_t header[4];
    if (!read_full(fd, header, sizeof(header))) {
        return false;
    }

    const uint32_t len = static_cast<uint32_t>(header[0]) |
                         (static_cast<uint32_t>(header[1]) << 8) |
                         (static_cast<uint32_t>(header[2]) << 16) |
                         (static_cast<uint32_t>(header[3]) << 24);
    if (len > myredis::kMaxMsgSize) {
        std::fprintf(stderr, "Error: response length %u exceeds kMaxMsgSize\n", len);
        return false;
    }

    myredis::Buffer in_buf;
    in_buf.append(header, sizeof(header));

    if (len > 0) {
        std::vector<uint8_t> payload(len);
        if (!read_full(fd, payload.data(), len)) {
            return false;
        }
        in_buf.append(payload.data(), payload.size());
    }

    myredis::FrameDecodeResult decoded = myredis::try_decode_frame(in_buf);
    if (decoded.status != myredis::ParseStatus::kOk) {
        std::fprintf(stderr, "Error: failed to decode response: %s\n",
                     decoded.error_msg.c_str());
        return false;
    }

    out_payload = std::move(decoded.payload);
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    ignore_sigpipe();

    std::string host = "127.0.0.1";
    uint16_t port = myredis::kDefaultPort;
    bool pipeline = false;
    bool parse_options = true;
    std::vector<std::string> messages;

    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (parse_options && arg == "--") {
            parse_options = false;
            continue;
        }
        if (parse_options && (arg == "-h" || arg == "--help")) {
            print_usage(argv[0]);
            return 0;
        }
        if (parse_options && arg == "--host") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Error: missing value for --host\n");
                print_usage(argv[0]);
                return 1;
            }
            host = argv[++i];
        } else if (parse_options && arg == "--port") {
            if (i + 1 >= argc || !parse_port(argv[i + 1], port)) {
                std::fprintf(stderr, "Error: invalid value for --port\n");
                print_usage(argv[0]);
                return 1;
            }
            ++i;
        } else if (parse_options && arg == "--pipeline") {
            pipeline = true;
        } else if (parse_options && !arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "Error: unknown option '%s'\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        } else {
            messages.emplace_back(argv[i]);
        }
    }

    if (messages.empty()) {
        messages = {"PING", "hello", "pipelined-msg"};
    }

    ScopedFd sock(connect_to_server(host, port));
    if (sock.get() < 0) {
        return 1;
    }

    if (pipeline) {
        // Pipelining 模式：一次性将所有请求帧编码进发送缓冲并连续写出，再按序读取全部响应。
        myredis::Buffer out_buf;
        for (const auto& msg : messages) {
            if (msg.size() > myredis::kMaxMsgSize) {
                std::fprintf(stderr, "Error: message size exceeds kMaxMsgSize\n");
                return 1;
            }
            myredis::encode_frame(out_buf, msg);
        }

        if (!write_all(sock.get(), out_buf.data(), out_buf.size())) {
            return 1;
        }

        for (size_t i = 0; i < messages.size(); ++i) {
            std::string reply;
            if (!read_one_response(sock.get(), reply)) {
                return 1;
            }
            std::printf("[%zu] %.*s\n",
                        i + 1,
                        static_cast<int>(reply.size()),
                        reply.data());
        }
    } else {
        // 串行请求-响应模式：每发送一帧即等待其响应返回。
        for (size_t i = 0; i < messages.size(); ++i) {
            const auto& msg = messages[i];
            if (msg.size() > myredis::kMaxMsgSize) {
                std::fprintf(stderr, "Error: message size exceeds kMaxMsgSize\n");
                return 1;
            }
            myredis::Buffer out_buf;
            myredis::encode_frame(out_buf, msg);
            if (!write_all(sock.get(), out_buf.data(), out_buf.size())) {
                return 1;
            }

            std::string reply;
            if (!read_one_response(sock.get(), reply)) {
                return 1;
            }
            std::printf("[%zu] %.*s\n",
                        i + 1,
                        static_cast<int>(reply.size()),
                        reply.data());
        }
    }

    return 0;
}
