#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "common/common.h"
#include "net/event_loop.h"

namespace {

std::atomic<myredis::EventLoop*> g_active_loop{nullptr};

void signal_handler(int /*signum*/) {
    myredis::EventLoop* loop = g_active_loop.load(std::memory_order_acquire);
    if (loop != nullptr) {
        loop->stop();
    }
}

void install_signal_handlers() {
    struct sigaction sa{};
    sa.sa_handler = signal_handler;
    ::sigemptyset(&sa.sa_mask);
    // 不设置 SA_RESTART，确保 SIGINT/SIGTERM 可立即中断阻塞中的 poll()。
    sa.sa_flags = 0;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
}

void print_usage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s [--bind <ip>] [--port <0-65535>]\n"
                 "Options:\n"
                 "  --bind <ip>    Bind IPv4 address (default: 0.0.0.0)\n"
                 "  --port <port>  Listen port, 0 for ephemeral port (default: %u)\n"
                 "  -h, --help     Show this help message\n",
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
    out_port = static_cast<uint16_t>(val);
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string bind_ip = "0.0.0.0";
    uint16_t port = myredis::kDefaultPort;

    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "--port") {
            if (i + 1 >= argc || !parse_port(argv[i + 1], port)) {
                std::fprintf(stderr, "Error: invalid value for --port\n");
                print_usage(argv[0]);
                return 1;
            }
            ++i;
        } else if (arg == "--bind") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Error: missing value for --bind\n");
                print_usage(argv[0]);
                return 1;
            }
            bind_ip = argv[++i];
        } else {
            std::fprintf(stderr, "Error: unknown argument '%s'\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    // M1 阶段请求处理器：验证长度前缀帧协议与事件循环端到端连通性。
    // M2（第 7~8 章）将此处直接替换为 KV 命令分发器与渐进式 Rehash 哈希表存储引擎。
    myredis::RequestHandler handler = [](std::string_view request, std::string& response) {
        if (request == "PING") {
            response = "PONG";
        } else {
            response.reserve(6 + request.size());
            response.assign("echo: ");
            response.append(request.data(), request.size());
        }
    };

    myredis::EventLoop loop(std::move(handler));
    if (!loop.listen(port, bind_ip.c_str())) {
        std::fprintf(stderr, "Error: failed to listen on %s:%u\n",
                     bind_ip.c_str(),
                     static_cast<unsigned>(port));
        return 1;
    }

    g_active_loop.store(&loop, std::memory_order_release);
    install_signal_handlers();

    // 固定格式打印监听就绪行并立即刷新 stdout，便于自动化集成测试捕获真实端口与就绪状态。
    std::printf("MyRedis M1 server listening on %s:%u\n",
                bind_ip.c_str(),
                static_cast<unsigned>(loop.bound_port()));
    std::fflush(stdout);

    loop.run();

    g_active_loop.store(nullptr, std::memory_order_release);
    return 0;
}
