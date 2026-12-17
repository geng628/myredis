// ============================================================================
// myredis 服务端程序入口（Ch.1 - Ch.6 可运行底座装配与优雅退出）
//
// 职责：
//   1. 解析命令行参数（监听地址、端口、Ch.12 空闲连接超时阈值）；
//   2. 按依赖顺序装配 KVStore（存储引擎）、BinaryProtocol（协议层）与 EventLoop（网络层）；
//   3. 注册 SIGINT / SIGTERM 信号处理，实现 Ctrl-C 或 kill 时的零泄漏优雅退出。
// ============================================================================

#include <signal.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "common/common.hpp"
#include "net/event_loop.hpp"
#include "protocol/binary_protocol.hpp"
#include "protocol/resp_protocol.hpp"
#include "storage/kv_store.hpp"

namespace {

// 供 POSIX 信号处理函数访问的全局事件循环指针。
// 为何需要 volatile？
//   信号处理函数由内核异步触发，编译器在静态分析 main() 时看不到它的调用路径；
//   加上 volatile 可防止编译器把对该指针的读写优化掉或缓存在寄存器中，
//   确保主线程赋值/清零与信号上下文读取之间的可见性。
EventLoop *volatile g_event_loop = nullptr;

// SIGINT（Ctrl-C）/ SIGTERM（默认 kill）信号回调。
// 注意：POSIX 规定信号处理函数内只能调用 async-signal-safe（异步信号安全）的操作，
// 严禁调用 printf/malloc/delete/std::mutex 等不可重入函数；
// EventLoop::stop() 仅修改 volatile sig_atomic_t 标志并向非阻塞管道写 1 字节，完全安全。
void on_shutdown_signal(int /*sig*/) {
    if (EventLoop *loop = g_event_loop) {
        loop->stop();
    }
}

void print_usage(const char *prog) {
    std::printf(
        "用法：%s [选项]\n"
        "\n"
        "选项：\n"
        "  --host <ip>               监听的 IPv4 地址（默认：127.0.0.1）\n"
        "  --port <port>             监听端口，范围 1-65535（默认：1234）\n"
        "  --idle-timeout-ms <ms>    空闲连接超时毫秒数（默认：%llu，Ch.12 生效）\n"
        "  --io-threads <N>          总 I/O 线程数（含主线程，范围 1-64，默认：1）\n"
        "  --protocol <name>         通信协议：binary 或 resp（默认：binary）\n"
        "  -h, --help                显示本帮助信息\n",
        prog,
        static_cast<unsigned long long>(k_default_idle_timeout_ms));
}

// 严格解析非负 64 位无符号十进制整数：
//   - 拦截空串、前导负号或空白（std::strtoull 会静默把 "-1" 回绕成 UINT64_MAX，必须提前拒绝）；
//   - 拦截溢出（errno == ERANGE）以及数字后的非法尾随字符（例如 "123abc"）。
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

// 注册优雅退出信号处理（优先使用 POSIX sigaction 而非行为因平台而异的 signal()）
bool register_signal_handlers() {
    struct sigaction sa{};
    sa.sa_handler = on_shutdown_signal;
    sigemptyset(&sa.sa_mask);
    // 明确不设置 SA_RESTART，保证阻塞中的系统调用在收到退出信号时可及时以 EINTR 返回，
    // 再配合 EventLoop 内部的 self-pipe 机制彻底消除“检查标志后、进入 poll() 前”的信号竞态窗口。
    sa.sa_flags = 0;

    if (::sigaction(SIGINT, &sa, nullptr) < 0) {
        std::fprintf(stderr, "[myredis] 注册 SIGINT 信号处理失败: %s\n", std::strerror(errno));
        return false;
    }
    if (::sigaction(SIGTERM, &sa, nullptr) < 0) {
        std::fprintf(stderr, "[myredis] 注册 SIGTERM 信号处理失败: %s\n", std::strerror(errno));
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    ServerConfig config;
    std::string protocol_name = "binary";

    // 1. 解析命令行配置参数并做合法性校验
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "--host") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[myredis] 错误：--host 缺少参数值\n");
                return 1;
            }
            config.host = argv[++i];
            continue;
        }
        if (arg == "--port") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[myredis] 错误：--port 缺少参数值\n");
                return 1;
            }
            uint64_t port_val = 0;
            // 端口号为 16 位无符号整数，禁止 0 与 >65535
            if (!parse_u64(argv[++i], port_val) || port_val == 0 || port_val > 65535) {
                std::fprintf(stderr, "[myredis] 错误：无效端口号（必须为 1-65535 整数）\n");
                return 1;
            }
            config.port = static_cast<uint16_t>(port_val);
            continue;
        }
        if (arg == "--idle-timeout-ms") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[myredis] 错误：--idle-timeout-ms 缺少参数值\n");
                return 1;
            }
            uint64_t timeout_val = 0;
            if (!parse_u64(argv[++i], timeout_val)) {
                std::fprintf(stderr, "[myredis] 错误：无效的 --idle-timeout-ms 数值\n");
                return 1;
            }
            config.idle_timeout_ms = timeout_val;
            continue;
        }
        if (arg == "--io-threads") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[myredis] 错误：--io-threads 缺少参数值\n");
                return 1;
            }
            uint64_t threads_val = 0;
            if (!parse_u64(argv[++i], threads_val) || threads_val == 0 || threads_val > 64) {
                std::fprintf(stderr, "[myredis] 错误：无效的 --io-threads 数值（必须为 1-64 整数）\n");
                return 1;
            }
            config.io_threads = static_cast<size_t>(threads_val);
            continue;
        }
        if (arg == "--protocol") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[myredis] 错误：--protocol 缺少参数值\n");
                return 1;
            }
            protocol_name = argv[++i];
            if (protocol_name != "binary" && protocol_name != "resp" && protocol_name != "resp2") {
                std::fprintf(stderr,
                             "[myredis] 错误：无效协议 '%s'（仅支持 binary 或 resp）\n",
                             protocol_name.c_str());
                return 1;
            }
            continue;
        }

        std::fprintf(stderr, "[myredis] 错误：未知参数 '%s'（使用 --help 查看帮助）\n", arg.c_str());
        return 1;
    }

    // 2. 按“底层存储 -> 协议适配器 -> 事件循环”的依赖顺序构造核心组件（依赖注入）。
    //    C++ 局部对象按声明的逆序析构：退出时先析构 EventLoop（关闭所有连接），
    //    再析构 protocol，最后析构 store（清理键值与线程池），彻底避免悬空引用。
    //    后续若扩展 RESP2 协议，只需把 BinaryProtocol 替换为 RespProtocol 即可。
    KVStore store;
    std::unique_ptr<IProtocol> protocol;
    if (protocol_name == "resp" || protocol_name == "resp2") {
        protocol = std::make_unique<RespProtocol>();
    } else {
        protocol = std::make_unique<BinaryProtocol>();
    }
    EventLoop loop(config, *protocol, store);

    // 3. 初始化监听 socket（socket -> SO_REUSEADDR -> bind -> nonblock -> listen）
    if (!loop.init()) {
        return 1;
    }

    // 4. 在进入主循环前暴露全局指针并安装 SIGINT / SIGTERM 信号处理器
    g_event_loop = &loop;
    if (!register_signal_handlers()) {
        g_event_loop = nullptr;
        return 1;
    }

    // 5. 打印启动就绪日志并立即 fflush(stdout)：
    //    当 stdout 重定向到管道（例如自动化测试脚本 tests/test_redis.py 拉起子进程）时，
    //    C 标准库会从“行缓冲”退化为“4KB 全缓冲”；若不显式 fflush，测试脚本会一直卡在等待启动日志。
    std::printf("[myredis] listening on %s:%u (protocol=%s, poller=%s, io_threads=%zu, idle_timeout_ms=%llu)\n",
                config.host.c_str(),
                static_cast<unsigned>(config.port),
                protocol->name(),
                loop.poller_name(),
                loop.io_threads(),
                static_cast<unsigned long long>(config.idle_timeout_ms));
    std::fflush(stdout);

    // 6. 阻塞运行单线程事件循环，直至收到退出信号后安全清理全部连接与 fd 并返回
    loop.run();

    // 7. 主循环退出后先置空全局指针，防止收尾阶段再触发信号时访问已析构对象
    g_event_loop = nullptr;
    return 0;
}
