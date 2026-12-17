// ============================================================================
// myredis C++17 基准压测客户端（Stage 0 度量衡工具）
//
// 设计原则：
//   1. 仅复用 common.hpp 与 binary_protocol.hpp 中的协议常量，客户端自身的收发缓冲
//      采用独立的 std::vector<uint8_t> + read_pos 游标，不依赖服务端 Buffer 实现，
//      避免后续重构服务端 Buffer 时压测端跟着变或自身退化为 O(K^2)。
//   2. 正式计时前预先编码全部请求帧并执行预热（warmup），再通过 StartBarrier 同步起跑，
//      消除工作线程热循环中的字符串格式化与建连抖动。
//   3. 批收发采用非阻塞 write() + poll() 双向事件驱动，防止大 Pipeline（如 P=64/256）
//      双向写满内核缓冲区时产生死锁。
// ============================================================================

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/common.hpp"
#include "protocol/binary_protocol.hpp"

namespace {

constexpr const char *kZsetKey = "bench:zset";
constexpr size_t kMaxPreEncodedFrames = 200000;
constexpr size_t kMaxLatencySamples = 2000000;
constexpr size_t kCompactThreshold = 65536;

// RAII 管理 socket fd，确保异常路径或线程退出时自动关闭，不泄漏描述符
struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int f = -1) : fd(f) {}
    ~ScopedFd() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
    ScopedFd(ScopedFd &&other) noexcept : fd(other.fd) { other.fd = -1; }
    ScopedFd &operator=(ScopedFd &&other) noexcept {
        if (this != &other) {
            if (fd >= 0) {
                ::close(fd);
            }
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
};

// 线程同步屏障：等全部工作线程完成建连与预热后统一开始计时
class StartBarrier {
public:
    explicit StartBarrier(size_t count) : remaining_(count) {}

    void arrive_and_wait() {
        std::unique_lock<std::mutex> lock(mu_);
        if (--remaining_ == 0) {
            ready_ = true;
            start_time_ = std::chrono::steady_clock::now();
            cv_.notify_all();
        } else {
            cv_.wait(lock, [this] { return ready_; });
        }
    }

    std::chrono::steady_clock::time_point start_time() const { return start_time_; }

private:
    size_t remaining_;
    bool ready_ = false;
    std::chrono::steady_clock::time_point start_time_{};
    std::mutex mu_;
    std::condition_variable cv_;
};

enum class TestMode {
    kSet,
    kGet,
    kMixed,
    kZadd,
    kZquery,
};

struct BenchConfig {
    std::string host = "127.0.0.1";
    uint16_t port = 1234;
    TestMode mode = TestMode::kGet;
    std::string mode_name = "get";
    size_t clients = 16;
    size_t idle_conns = 0;
    size_t requests = 200000;
    size_t pipeline = 1;
    size_t keysize = 24;
    size_t datasize = 64;
    size_t keyspace = 10000;
    size_t warmup = 200;
    bool preload = true;
    bool json = false;
};

struct WorkerResult {
    bool ok = false;
    uint64_t ok_requests = 0;
    uint64_t errors = 0;
    std::vector<uint32_t> latencies_us;
    std::string error_msg;
};

void print_usage(const char *prog) {
    std::printf(
        "用法：%s [选项]\n"
        "\n"
        "选项：\n"
        "  --host <ip>            服务端 IPv4 地址（默认：127.0.0.1）\n"
        "  --port <port>          服务端端口（默认：1234）\n"
        "  --test <mode>          压测场景：set|get|mixed|zadd|zquery（默认：get）\n"
        "  -c, --clients <N>      活跃并发连接数（默认：16）\n"
        "  --idle-conns <N>       额外保持打开的空闲连接数（默认：0）\n"
        "  -n, --requests <N>     总请求数（默认：200000）\n"
        "  -P, --pipeline <N>     每批流水线请求数（默认：1）\n"
        "  --keysize <N>          键/成员字节长度（默认：24）\n"
        "  -d, --datasize <N>     set/mixed 值字节长度（默认：64）\n"
        "  -r, --keyspace <N>     不同键/成员数量（默认：10000）\n"
        "  --warmup <N>           每连接预热请求数（默认：200，0 表示跳过）\n"
        "  --no-preload           跳过 get/mixed/zquery 的自动预写入\n"
        "  --json                 以单行 JSON 输出压测结果\n"
        "  -h, --help             显示本帮助信息\n",
        prog);
}

bool parse_u64(const char *s, uint64_t &out) {
    if (!s || s[0] == '\0' || !std::isdigit(static_cast<unsigned char>(s[0]))) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    const unsigned long long v = std::strtoull(s, &end, 10);
    if (errno == ERANGE || !end || *end != '\0') {
        return false;
    }
    out = static_cast<uint64_t>(v);
    return true;
}

bool parse_mode(const std::string &name, TestMode &out) {
    if (name == "set") {
        out = TestMode::kSet;
        return true;
    }
    if (name == "get") {
        out = TestMode::kGet;
        return true;
    }
    if (name == "mixed") {
        out = TestMode::kMixed;
        return true;
    }
    if (name == "zadd") {
        out = TestMode::kZadd;
        return true;
    }
    if (name == "zquery") {
        out = TestMode::kZquery;
        return true;
    }
    return false;
}

bool parse_args(int argc, char **argv, BenchConfig &cfg, bool &show_help) {
    show_help = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_val = [&](const char *flag) -> const char * {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[bench] 错误：%s 缺少参数值\n", flag);
                return nullptr;
            }
            return argv[++i];
        };

        if (arg == "-h" || arg == "--help") {
            show_help = true;
            return true;
        }
        if (arg == "--host") {
            const char *v = need_val("--host");
            if (!v) return false;
            cfg.host = v;
        } else if (arg == "--port") {
            const char *v = need_val("--port");
            uint64_t n = 0;
            if (!v || !parse_u64(v, n) || n == 0 || n > 65535) {
                std::fprintf(stderr, "[bench] 错误：无效端口号\n");
                return false;
            }
            cfg.port = static_cast<uint16_t>(n);
        } else if (arg == "--test") {
            const char *v = need_val("--test");
            if (!v || !parse_mode(v, cfg.mode)) {
                std::fprintf(stderr, "[bench] 错误：--test 仅支持 set|get|mixed|zadd|zquery\n");
                return false;
            }
            cfg.mode_name = v;
        } else if (arg == "-c" || arg == "--clients") {
            const char *v = need_val(arg.c_str());
            uint64_t n = 0;
            if (!v || !parse_u64(v, n) || n == 0) {
                std::fprintf(stderr, "[bench] 错误：并发连接数必须为正整数\n");
                return false;
            }
            cfg.clients = static_cast<size_t>(n);
        } else if (arg == "--idle-conns") {
            const char *v = need_val("--idle-conns");
            uint64_t n = 0;
            if (!v || !parse_u64(v, n)) {
                std::fprintf(stderr, "[bench] 错误：--idle-conns 必须为非负整数\n");
                return false;
            }
            cfg.idle_conns = static_cast<size_t>(n);
        } else if (arg == "-n" || arg == "--requests") {
            const char *v = need_val(arg.c_str());
            uint64_t n = 0;
            if (!v || !parse_u64(v, n) || n == 0) {
                std::fprintf(stderr, "[bench] 错误：总请求数必须为正整数\n");
                return false;
            }
            cfg.requests = static_cast<size_t>(n);
        } else if (arg == "-P" || arg == "--pipeline") {
            const char *v = need_val(arg.c_str());
            uint64_t n = 0;
            if (!v || !parse_u64(v, n) || n == 0) {
                std::fprintf(stderr, "[bench] 错误：Pipeline 深度必须为正整数\n");
                return false;
            }
            cfg.pipeline = static_cast<size_t>(n);
        } else if (arg == "--keysize") {
            const char *v = need_val("--keysize");
            uint64_t n = 0;
            if (!v || !parse_u64(v, n) || n == 0) {
                std::fprintf(stderr, "[bench] 错误：--keysize 必须为正整数\n");
                return false;
            }
            cfg.keysize = static_cast<size_t>(n);
        } else if (arg == "-d" || arg == "--datasize") {
            const char *v = need_val(arg.c_str());
            uint64_t n = 0;
            if (!v || !parse_u64(v, n)) {
                std::fprintf(stderr, "[bench] 错误：--datasize 必须为非负整数\n");
                return false;
            }
            cfg.datasize = static_cast<size_t>(n);
        } else if (arg == "-r" || arg == "--keyspace") {
            const char *v = need_val(arg.c_str());
            uint64_t n = 0;
            if (!v || !parse_u64(v, n) || n == 0) {
                std::fprintf(stderr, "[bench] 错误：--keyspace 必须为正整数\n");
                return false;
            }
            cfg.keyspace = static_cast<size_t>(n);
        } else if (arg == "--warmup") {
            const char *v = need_val("--warmup");
            uint64_t n = 0;
            if (!v || !parse_u64(v, n)) {
                std::fprintf(stderr, "[bench] 错误：--warmup 必须为非负整数\n");
                return false;
            }
            cfg.warmup = static_cast<size_t>(n);
        } else if (arg == "--no-preload") {
            cfg.preload = false;
        } else if (arg == "--json") {
            cfg.json = true;
        } else {
            std::fprintf(stderr, "[bench] 错误：未知参数 '%s'（使用 --help 查看用法）\n", arg.c_str());
            return false;
        }
    }
    return true;
}

void append_u32_le(std::vector<uint8_t> &buf, uint32_t v) {
    const size_t pos = buf.size();
    buf.resize(pos + sizeof(v));
    std::memcpy(buf.data() + pos, &v, sizeof(v));
}

// 按二进制小端协议编码单条命令：[outer_len: u32][nstr: u32][len1: u32][str1]...
std::vector<uint8_t> encode_cmd(std::initializer_list<std::string_view> args) {
    uint32_t payload_len = 4;
    for (std::string_view a : args) {
        payload_len += static_cast<uint32_t>(4 + a.size());
    }
    std::vector<uint8_t> frame;
    frame.reserve(4 + payload_len);
    append_u32_le(frame, payload_len);
    append_u32_le(frame, static_cast<uint32_t>(args.size()));
    for (std::string_view a : args) {
        append_u32_le(frame, static_cast<uint32_t>(a.size()));
        if (!a.empty()) {
            const auto *p = reinterpret_cast<const uint8_t *>(a.data());
            frame.insert(frame.end(), p, p + a.size());
        }
    }
    return frame;
}

// 构造固定长度的键名或成员名（避免短键全部命中 std::string SSO 掩盖堆分配开销）
std::string make_padded_key(std::string_view prefix, size_t idx, size_t target_len) {
    const std::string suffix = std::to_string(idx);
    std::string out;
    out.reserve(std::max(target_len, suffix.size()));
    if (suffix.size() >= target_len) {
        out = suffix;
        return out;
    }
    const size_t rem = target_len - suffix.size();
    if (prefix.size() <= rem) {
        out.append(prefix);
        out.append(rem - prefix.size(), '0');
    } else {
        out.append(prefix.substr(0, rem));
    }
    out.append(suffix);
    return out;
}

bool set_nonblock(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

ScopedFd connect_socket(const std::string &host, uint16_t port, bool nonblock, std::string &err) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        if (errno == EMFILE || errno == ENFILE) {
            err = "打开文件描述符已达上限（EMFILE/ENFILE），请先提高 ulimit -n（例如 ulimit -n 4096）";
        } else {
            err = std::string("socket() 失败: ") + std::strerror(errno);
        }
        return ScopedFd{-1};
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    const char *ip = (host == "localhost") ? "127.0.0.1" : host.c_str();
    if (::inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        err = "无效的 IPv4 地址: " + host;
        ::close(fd);
        return ScopedFd{-1};
    }

    int nodelay = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    if (::connect(fd, reinterpret_cast<const struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        if (errno == EMFILE || errno == ENFILE) {
            err = "connect() 触发文件描述符上限（EMFILE/ENFILE），请先提高 ulimit -n（例如 ulimit -n 4096）";
        } else {
            err = std::string("connect() 失败: ") + std::strerror(errno);
        }
        ::close(fd);
        return ScopedFd{-1};
    }

    if (nonblock && !set_nonblock(fd)) {
        err = std::string("设置非阻塞失败: ") + std::strerror(errno);
        ::close(fd);
        return ScopedFd{-1};
    }
    return ScopedFd{fd};
}

// 解析 recv_buf 中已到达的完整 TLV 响应帧，使用 recv_pos 游标避免 O(K^2) 左移拷贝
bool consume_replies(std::vector<uint8_t> &recv_buf,
                     size_t &recv_pos,
                     size_t &got,
                     uint64_t &err_count,
                     std::string &err_msg) {
    while (recv_buf.size() - recv_pos >= 4) {
        uint32_t frame_len = 0;
        std::memcpy(&frame_len, recv_buf.data() + recv_pos, 4);
        if (frame_len == 0 || frame_len > k_max_msg) {
            err_msg = "收到非法响应长度头: " + std::to_string(frame_len);
            return false;
        }
        const size_t total = 4 + static_cast<size_t>(frame_len);
        if (recv_buf.size() - recv_pos < total) {
            break;
        }
        const uint8_t tag = recv_buf[recv_pos + 4];
        if (tag == TAG_ERR) {
            ++err_count;
        }
        recv_pos += total;
        ++got;
    }

    if (recv_pos == recv_buf.size()) {
        recv_buf.clear();
        recv_pos = 0;
    } else if (recv_pos > kCompactThreshold && recv_pos * 2 >= recv_buf.size()) {
        const size_t remain = recv_buf.size() - recv_pos;
        std::memmove(recv_buf.data(), recv_buf.data() + recv_pos, remain);
        recv_buf.resize(remain);
        recv_pos = 0;
    }
    return true;
}

// 非阻塞发送一批请求并收齐对应数量的响应；同时监听 POLLOUT/POLLIN 防止大 Pipeline 死锁
bool exchange_batch(int fd,
                    const std::vector<uint8_t> &send_buf,
                    size_t expected_replies,
                    std::vector<uint8_t> &recv_buf,
                    size_t &recv_pos,
                    uint64_t &err_count,
                    std::string &err_msg) {
    size_t sent = 0;
    size_t got = 0;
    uint8_t tmp[64 * 1024];

    // 先做一次乐观非阻塞 write()，中小批次通常无需先陷入 poll()
    while (sent < send_buf.size()) {
        const ssize_t rv = ::write(fd, send_buf.data() + sent, send_buf.size() - sent);
        if (rv > 0) {
            sent += static_cast<size_t>(rv);
            continue;
        }
        if (rv < 0 && errno == EINTR) {
            continue;
        }
        if (rv < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        err_msg = std::string("write() 失败: ") + std::strerror(errno);
        return false;
    }

    while (sent < send_buf.size() || got < expected_replies) {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = 0;
        if (sent < send_buf.size()) {
            pfd.events |= POLLOUT;
        }
        if (got < expected_replies) {
            pfd.events |= POLLIN;
        }

        const int prv = ::poll(&pfd, 1, 30000);
        if (prv < 0) {
            if (errno == EINTR) {
                continue;
            }
            err_msg = std::string("poll() 失败: ") + std::strerror(errno);
            return false;
        }
        if (prv == 0) {
            err_msg = "等待服务端响应超时（30s）";
            return false;
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            err_msg = "socket 发生错误（POLLERR/POLLNVAL）";
            return false;
        }

        if ((pfd.revents & POLLOUT) && sent < send_buf.size()) {
            while (sent < send_buf.size()) {
                const ssize_t rv = ::write(fd, send_buf.data() + sent, send_buf.size() - sent);
                if (rv > 0) {
                    sent += static_cast<size_t>(rv);
                    continue;
                }
                if (rv < 0 && errno == EINTR) {
                    continue;
                }
                if (rv < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    break;
                }
                err_msg = std::string("write() 失败: ") + std::strerror(errno);
                return false;
            }
        }

        if ((pfd.revents & (POLLIN | POLLHUP)) && got < expected_replies) {
            while (got < expected_replies) {
                const ssize_t rv = ::read(fd, tmp, sizeof(tmp));
                if (rv > 0) {
                    recv_buf.insert(recv_buf.end(), tmp, tmp + rv);
                    if (!consume_replies(recv_buf, recv_pos, got, err_count, err_msg)) {
                        return false;
                    }
                    continue;
                }
                if (rv == 0) {
                    err_msg = "服务端提前关闭连接（EOF）";
                    return false;
                }
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                err_msg = std::string("read() 失败: ") + std::strerror(errno);
                return false;
            }
        }
    }
    return true;
}

struct PreEncodedFrames {
    std::vector<std::vector<uint8_t>> primary;   // set / get / zadd / zquery，以及 mixed 中的 get
    std::vector<std::vector<uint8_t>> secondary; // mixed 中的 set
};

PreEncodedFrames build_frames(const BenchConfig &cfg) {
    PreEncodedFrames out;
    const size_t n = std::min(cfg.keyspace, kMaxPreEncodedFrames);
    if (cfg.keyspace > kMaxPreEncodedFrames) {
        std::fprintf(stderr,
                     "[bench] 提示：keyspace=%zu 超过预编码上限 %zu，已按模复用帧数组\n",
                     cfg.keyspace,
                     kMaxPreEncodedFrames);
    }

    const std::string val(cfg.datasize, 'v');
    out.primary.reserve(n);
    if (cfg.mode == TestMode::kMixed) {
        out.secondary.reserve(n);
    }

    for (size_t i = 0; i < n; ++i) {
        if (cfg.mode == TestMode::kSet) {
            const std::string key = make_padded_key("k:", i, cfg.keysize);
            out.primary.push_back(encode_cmd({"set", key, val}));
        } else if (cfg.mode == TestMode::kGet) {
            const std::string key = make_padded_key("k:", i, cfg.keysize);
            out.primary.push_back(encode_cmd({"get", key}));
        } else if (cfg.mode == TestMode::kMixed) {
            const std::string key = make_padded_key("k:", i, cfg.keysize);
            out.primary.push_back(encode_cmd({"get", key}));
            out.secondary.push_back(encode_cmd({"set", key, val}));
        } else if (cfg.mode == TestMode::kZadd) {
            const std::string mem = make_padded_key("m:", i, cfg.keysize);
            const std::string score = std::to_string(i);
            out.primary.push_back(encode_cmd({"zadd", kZsetKey, score, mem}));
        } else {
            const std::string score = std::to_string(i);
            out.primary.push_back(encode_cmd({"zquery", kZsetKey, score, "", "0", "10"}));
        }
    }
    return out;
}

bool preload_data(const BenchConfig &cfg, std::string &err_msg) {
    if (!cfg.preload) {
        return true;
    }
    if (cfg.mode != TestMode::kGet && cfg.mode != TestMode::kMixed && cfg.mode != TestMode::kZquery) {
        return true;
    }

    ScopedFd sock = connect_socket(cfg.host, cfg.port, true, err_msg);
    if (sock.fd < 0) {
        return false;
    }

    const size_t total = std::min(cfg.keyspace, kMaxPreEncodedFrames);
    const size_t batch = 64;
    const std::string val(cfg.datasize, 'v');
    std::vector<uint8_t> send_buf;
    std::vector<uint8_t> recv_buf;
    size_t recv_pos = 0;
    uint64_t errs = 0;

    for (size_t base = 0; base < total; base += batch) {
        const size_t cnt = std::min(batch, total - base);
        send_buf.clear();
        for (size_t j = 0; j < cnt; ++j) {
            const size_t idx = base + j;
            std::vector<uint8_t> frame;
            if (cfg.mode == TestMode::kZquery) {
                const std::string mem = make_padded_key("m:", idx, cfg.keysize);
                const std::string score = std::to_string(idx);
                frame = encode_cmd({"zadd", kZsetKey, score, mem});
            } else {
                const std::string key = make_padded_key("k:", idx, cfg.keysize);
                frame = encode_cmd({"set", key, val});
            }
            send_buf.insert(send_buf.end(), frame.begin(), frame.end());
        }
        if (!exchange_batch(sock.fd, send_buf, cnt, recv_buf, recv_pos, errs, err_msg)) {
            return false;
        }
    }
    if (errs > 0) {
        err_msg = "预加载数据阶段收到 " + std::to_string(errs) + " 个服务端错误响应";
        return false;
    }
    return true;
}

void run_worker(size_t tid,
                size_t my_requests,
                size_t sample_stride,
                const BenchConfig &cfg,
                const PreEncodedFrames &frames,
                StartBarrier &barrier,
                WorkerResult &res) {
    ScopedFd sock = connect_socket(cfg.host, cfg.port, true, res.error_msg);
    if (sock.fd < 0) {
        barrier.arrive_and_wait();
        return;
    }

    std::vector<uint8_t> send_buf;
    std::vector<uint8_t> recv_buf;
    recv_buf.reserve(64 * 1024);
    size_t recv_pos = 0;
    const size_t frame_cnt = frames.primary.size();

    auto fill_batch = [&](size_t &cursor, size_t cnt) {
        send_buf.clear();
        for (size_t j = 0; j < cnt; ++j) {
            const size_t step = cursor++;
            const size_t idx = (step + tid * 997) % frame_cnt;
            const auto &f = (cfg.mode == TestMode::kMixed && (step % 5) == 0)
                                ? frames.secondary[idx]
                                : frames.primary[idx];
            send_buf.insert(send_buf.end(), f.begin(), f.end());
        }
    };

    // 预热阶段：让服务端连接缓冲与 CPU 分支预测/缓存进入稳态
    const size_t warmup_reqs = std::min(cfg.warmup, my_requests);
    size_t warmup_cursor = 0;
    while (warmup_cursor < warmup_reqs) {
        const size_t cnt = std::min(cfg.pipeline, warmup_reqs - warmup_cursor);
        fill_batch(warmup_cursor, cnt);
        uint64_t dummy_err = 0;
        if (!exchange_batch(sock.fd, send_buf, cnt, recv_buf, recv_pos, dummy_err, res.error_msg)) {
            barrier.arrive_and_wait();
            return;
        }
        if (dummy_err > 0) {
            res.error_msg = "预热阶段收到 TAG_ERR 错误响应";
            barrier.arrive_and_wait();
            return;
        }
    }

    // 与所有并发工作线程对齐起跑时间
    barrier.arrive_and_wait();

    const size_t est_batches = (my_requests + cfg.pipeline - 1) / cfg.pipeline;
    res.latencies_us.reserve((est_batches + sample_stride - 1) / sample_stride);

    size_t sent_reqs = 0;
    size_t batch_idx = 0;
    while (sent_reqs < my_requests) {
        const size_t cnt = std::min(cfg.pipeline, my_requests - sent_reqs);
        fill_batch(sent_reqs, cnt);

        const auto t0 = std::chrono::steady_clock::now();
        if (!exchange_batch(sock.fd, send_buf, cnt, recv_buf, recv_pos, res.errors, res.error_msg)) {
            return;
        }
        const auto t1 = std::chrono::steady_clock::now();

        if ((batch_idx % sample_stride) == 0) {
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
            res.latencies_us.push_back(static_cast<uint32_t>(std::max<int64_t>(0, us)));
        }
        res.ok_requests += cnt;
        ++batch_idx;
    }

    res.ok = true;
}

double percentile(const std::vector<uint32_t> &sorted, double p) {
    if (sorted.empty()) {
        return 0.0;
    }
    const size_t idx = std::min(
        sorted.size() - 1,
        static_cast<size_t>(std::ceil(p * static_cast<double>(sorted.size()))) - 1);
    return static_cast<double>(sorted[idx]);
}

} // namespace

int main(int argc, char **argv) {
    struct sigaction sa{};
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    (void)::sigaction(SIGPIPE, &sa, nullptr);

    BenchConfig cfg;
    bool show_help = false;
    if (!parse_args(argc, argv, cfg, show_help)) {
        return 1;
    }
    if (show_help) {
        print_usage(argv[0]);
        return 0;
    }

    if (cfg.clients > cfg.requests) {
        cfg.clients = cfg.requests;
    }

    const PreEncodedFrames frames = build_frames(cfg);

    std::string err_msg;
    if (!preload_data(cfg, err_msg)) {
        std::fprintf(stderr, "[bench] 预加载失败：%s\n", err_msg.c_str());
        return 1;
    }

    // 在正式压测前建立额外的空闲长连接，用于量化 poll / kqueue 的 O(N) 扫描开销
    std::vector<ScopedFd> idle_fds;
    idle_fds.reserve(cfg.idle_conns);
    for (size_t i = 0; i < cfg.idle_conns; ++i) {
        ScopedFd fd = connect_socket(cfg.host, cfg.port, true, err_msg);
        if (fd.fd < 0) {
            std::fprintf(stderr, "[bench] 建立第 %zu 条空闲连接失败：%s\n", i + 1, err_msg.c_str());
            return 1;
        }
        idle_fds.push_back(std::move(fd));
    }

    // 计算延迟采样步长，避免超大规模请求占用过多客户端内存
    const size_t total_batches = (cfg.requests + cfg.pipeline - 1) / cfg.pipeline;
    const size_t sample_stride =
        total_batches > kMaxLatencySamples ? (total_batches + kMaxLatencySamples - 1) / kMaxLatencySamples : 1;

    StartBarrier barrier(cfg.clients);
    std::vector<WorkerResult> results(cfg.clients);
    std::vector<std::thread> threads;
    threads.reserve(cfg.clients);

    const size_t base_reqs = cfg.requests / cfg.clients;
    const size_t rem_reqs = cfg.requests % cfg.clients;
    for (size_t i = 0; i < cfg.clients; ++i) {
        const size_t my_reqs = base_reqs + (i < rem_reqs ? 1 : 0);
        threads.emplace_back(
            run_worker, i, my_reqs, sample_stride, std::cref(cfg), std::cref(frames), std::ref(barrier), std::ref(results[i]));
    }
    for (std::thread &t : threads) {
        t.join();
    }
    const auto end_time = std::chrono::steady_clock::now();

    uint64_t total_ok = 0;
    uint64_t total_err = 0;
    std::vector<uint32_t> all_lat;
    for (size_t i = 0; i < results.size(); ++i) {
        if (!results[i].ok) {
            std::fprintf(stderr, "[bench] 线程 %zu 异常终止：%s\n", i, results[i].error_msg.c_str());
            return 1;
        }
        total_ok += results[i].ok_requests;
        total_err += results[i].errors;
        all_lat.insert(all_lat.end(), results[i].latencies_us.begin(), results[i].latencies_us.end());
    }

    const double elapsed_sec =
        std::max(1e-9, std::chrono::duration<double>(end_time - barrier.start_time()).count());
    const double qps = static_cast<double>(total_ok) / elapsed_sec;

    std::sort(all_lat.begin(), all_lat.end());
    const double sum_us = std::accumulate(all_lat.begin(), all_lat.end(), 0.0);
    const double avg_us = all_lat.empty() ? 0.0 : (sum_us / static_cast<double>(all_lat.size()));
    const double p50_us = percentile(all_lat, 0.50);
    const double p95_us = percentile(all_lat, 0.95);
    const double p99_us = percentile(all_lat, 0.99);
    const char *lat_scope = (cfg.pipeline == 1) ? "request" : "batch";

    if (cfg.json) {
        std::printf(
            "{\"test\":\"%s\",\"clients\":%zu,\"idle_conns\":%zu,\"requests\":%llu,"
            "\"pipeline\":%zu,\"keysize\":%zu,\"datasize\":%zu,\"keyspace\":%zu,"
            "\"elapsed_sec\":%.6f,\"qps\":%.2f,\"errors\":%llu,\"latency_unit\":\"us\","
            "\"latency_scope\":\"%s\",\"avg_us\":%.2f,\"p50_us\":%.2f,\"p95_us\":%.2f,\"p99_us\":%.2f}\n",
            cfg.mode_name.c_str(),
            cfg.clients,
            cfg.idle_conns,
            static_cast<unsigned long long>(total_ok),
            cfg.pipeline,
            cfg.keysize,
            cfg.datasize,
            cfg.keyspace,
            elapsed_sec,
            qps,
            static_cast<unsigned long long>(total_err),
            lat_scope,
            avg_us,
            p50_us,
            p95_us,
            p99_us);
    } else {
        std::printf(
            "[bench] test=%s c=%zu idle=%zu P=%zu n=%llu keysize=%zu datasize=%zu keyspace=%zu\n"
            "  吞吐量: %.0f QPS  (耗时 %.3f s, 错误 %llu)\n"
            "  延迟(%s, μs): avg=%.1f  p50=%.1f  p95=%.1f  p99=%.1f\n",
            cfg.mode_name.c_str(),
            cfg.clients,
            cfg.idle_conns,
            cfg.pipeline,
            static_cast<unsigned long long>(total_ok),
            cfg.keysize,
            cfg.datasize,
            cfg.keyspace,
            qps,
            elapsed_sec,
            static_cast<unsigned long long>(total_err),
            lat_scope,
            avg_us,
            p50_us,
            p95_us,
            p99_us);
    }

    if (total_err > 0) {
        std::fprintf(stderr, "[bench] 错误：共收到 %llu 个 TAG_ERR 错误响应\n", static_cast<unsigned long long>(total_err));
        return 1;
    }
    return 0;
}
