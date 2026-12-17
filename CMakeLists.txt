# ============================================================================
# myredis 构建配置（支持 macOS Apple Clang 与 Linux GCC/Clang）
#
# 目录目标划分：
#   - myredis_core : 核心静态库（网络/协议/数据结构/线程池/存储），被 server、client 与单测复用
#   - server       : 服务端可执行文件（src/main.cpp）
#   - client       : 命令行调试客户端（src/client.cpp）
#   - test_*       : 5 个独立数据结构与线程池单元测试（tests/unit/test_*.cpp）
# ============================================================================

cmake_minimum_required(VERSION 3.16)
project(myredis LANGUAGES CXX)

# 强制使用纯 ISO C++17，禁用编译器私有扩展，保证 macOS 与 Linux 跨平台一致性
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 生成 build/compile_commands.json，供 clangd / VS Code / CLion 提供精确跳转与静态检查
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 手写第 8-14 章侵入式指针与手动内存管理时，强烈建议开启此选项：
#   - AddressSanitizer (ASan)  : 捕获越界读写、释放后使用（UAF）、重复释放与内存泄漏
#   - UndefinedBehaviorSanitizer (UBSan) : 捕获空指针解引用、有符号溢出、未对齐访问等未定义行为
option(ENABLE_ASAN "启用 AddressSanitizer 与 UndefinedBehaviorSanitizer（推荐开发与排错时开启）" OFF)
option(ENABLE_LTO "在 Release 构建下启用链接期优化 (LTO)" OFF)

# 统一编译告警与调试选项（INTERFACE 库只向链接它的目标传递编译选项，本身不产出库文件）
add_library(myredis_options INTERFACE)
target_compile_options(myredis_options INTERFACE
    -Wall       # 开启常用告警
    -Wextra     # 开启额外告警（如未使用的参数、有符号/无符号混比）
    -Wpedantic  # 严格遵循 ISO C++ 标准，拦截非标准编译器扩展（如零长数组）
    -g          # 保留完整调试符号，便于 lldb / gdb 断点调试与 ASan / sample 还原函数名
    $<$<CONFIG:Debug>:-O0>       # Debug 模式下关闭优化，防止变量被优化掉导致无法查看
    $<$<CONFIG:Release>:-O3>     # Release 模式下开启最高级别性能优化，用于真实基准压测
    $<$<CONFIG:Release>:-DNDEBUG> # Release 模式下关闭 assert 断言开销
)

if(ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT lto_ok OUTPUT lto_err)
    if(lto_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
    else()
        message(WARNING "当前工具链不支持 LTO（已忽略 ENABLE_LTO）：${lto_err}")
    endif()
endif()

if(ENABLE_ASAN)
    # -fno-omit-frame-pointer 保留栈帧指针，确保 ASan 报错时能打印完整清晰的调用栈
    target_compile_options(myredis_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(myredis_options INTERFACE -fsanitize=address,undefined)
endif()

# 查找系统 POSIX 线程库（Ch.14 线程池需要链接 pthread）
find_package(Threads REQUIRED)

# 核心库：按模块拆分，方便 server 与单元测试分别链接
add_library(myredis_core STATIC
    src/net/poller.cpp
    src/net/io_thread_pool.cpp
    src/net/event_loop.cpp
    src/protocol/binary_protocol.cpp
    src/protocol/resp_protocol.cpp
    src/ds/hashtable.cpp
    src/ds/avl.cpp
    src/ds/zset.cpp
    src/ds/heap.cpp
    src/runtime/thread_pool.cpp
    src/storage/kv_store.cpp
)

# PUBLIC 表示所有链接 myredis_core 的可执行文件也能自动获得 src/ 头文件搜索路径
target_include_directories(myredis_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# 将告警选项与线程库通过 PUBLIC 传递出去，确保 server / client / 单测采用一致的编译规范
target_link_libraries(myredis_core PUBLIC
    myredis_options
    Threads::Threads
)

# 服务端可执行文件
add_executable(server src/main.cpp)
target_link_libraries(server PRIVATE myredis_core)

# 命令行调试客户端（支持 Ch.6 Echo / Ch.7-8 V1 / Ch.9-14 TLV）
add_executable(client src/client.cpp)
target_link_libraries(client PRIVATE myredis_core)

# C++17 基准压测客户端（用于量化每次性能优化前后的 QPS 与 P50/P95/P99 延迟）
add_executable(bench_redis tests/bench_redis.cpp)
target_link_libraries(bench_redis PRIVATE myredis_core)

# 数据结构与运行时独立单元测试（每写完一章即可单独运行验证，配合 ENABLE_ASAN=ON 效果最佳）
enable_testing()

function(add_unit_test target_name source_file)
    add_executable(${target_name} ${source_file})
    target_link_libraries(${target_name} PRIVATE myredis_core)
    add_test(NAME ${target_name} COMMAND ${target_name})
endfunction()

add_unit_test(test_buffer      tests/unit/test_buffer.cpp)
add_unit_test(test_resp        tests/unit/test_resp.cpp)
add_unit_test(test_poller      tests/unit/test_poller.cpp)
add_unit_test(test_io_threads  tests/unit/test_io_threads.cpp)
add_unit_test(test_hashtable   tests/unit/test_hashtable.cpp)
add_unit_test(test_avl         tests/unit/test_avl.cpp)
add_unit_test(test_zset        tests/unit/test_zset.cpp)
add_unit_test(test_heap        tests/unit/test_heap.cpp)
add_unit_test(test_thread_pool tests/unit/test_thread_pool.cpp)
