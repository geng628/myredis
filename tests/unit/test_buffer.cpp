// ============================================================================
// Stage 1 单元测试：游标 Buffer（src/common/buffer.hpp）
//
// 校验核心不变式与边界行为：
//   1. 空缓冲状态、零长追加与 prepare_write 未 commit 不改变可读长度
//   2. 游标推进与复用：反复 append + 完整 consume 后容量稳定不膨胀
//   3. 按需 compact（read_pos > 0）与带死区扩容后内容逐字节无错乱
//   4. 相对偏移回填不变式：存在前置未读字节且 read_pos > 0 时，
//      调用 response_begin / out_begin_arr / 触发 compact 与扩容 / out_end_arr / response_end
//   5. truncate 回退（含回退至 0 遵守迟滞缩容）不破坏前置未读字节
//   6. 空闲大缓冲迟滞缩容（持续大包不抖动、连续低水位读空后缩回 kShrinkTarget、大包重置计数）
//   7. 移动构造与移动赋值语义完整
// ============================================================================

#include "common/buffer.hpp"
#include "protocol/binary_protocol.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr const char *kHint =
    "提示：请检查 src/common/buffer.hpp [Stage 1] 的游标偏移、compact 与缩容逻辑。";

struct TestFailure {
    std::string message;
};

void fail_test(const char *case_name, int line, const std::string &detail) {
    std::ostringstream oss;
    oss << "[FAIL] test_buffer :: " << case_name << " (line " << line << ")\n"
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

void test_empty_and_prepare() {
    Buffer buf;
    CHECK_TRUE("empty_and_prepare", buf.empty() && buf.size() == 0, "新构造 Buffer 必须为空");
    CHECK_TRUE("empty_and_prepare", buf.data() == nullptr, "新构造 Buffer data() 应为 nullptr");

    buf.append(nullptr, 0);
    CHECK_TRUE("empty_and_prepare", buf.empty(), "append(nullptr, 0) 后仍应为空");

    uint8_t *dst = buf.prepare_write(128);
    CHECK_TRUE("empty_and_prepare", dst != nullptr, "prepare_write(128) 必须返回有效指针");
    CHECK_TRUE("empty_and_prepare", buf.empty() && buf.size() == 0, "未 commit_write 前 size 必须仍为 0");

    std::memset(dst, 0x5A, 10);
    buf.commit_write(10);
    CHECK_TRUE("empty_and_prepare", buf.size() == 10, "commit_write(10) 后 size 应为 10");
    for (size_t i = 0; i < 10; ++i) {
        CHECK_TRUE("empty_and_prepare", buf[i] == 0x5A, "字节内容不匹配 idx=" << i);
    }
    buf.consume(10);
    CHECK_TRUE("empty_and_prepare", buf.empty(), "consume(10) 后应为空");
}

void test_reuse_no_growth() {
    Buffer buf;
    const std::string chunk(100, 'a');
    buf_append(buf, reinterpret_cast<const uint8_t *>(chunk.data()), chunk.size());
    buf_consume(buf, chunk.size());
    const size_t cap_after_first = buf.capacity();

    for (int i = 0; i < 1000; ++i) {
        buf_append(buf, reinterpret_cast<const uint8_t *>(chunk.data()), chunk.size());
        CHECK_TRUE("reuse_no_growth", buf.size() == chunk.size(), "第 " << i << " 轮 size 异常");
        buf_consume(buf, chunk.size());
        CHECK_TRUE("reuse_no_growth", buf.empty(), "第 " << i << " 轮消费后未归零");
    }
    CHECK_TRUE("reuse_no_growth",
               buf.capacity() == cap_after_first,
               "反复消费归零后 capacity 不应膨胀: " << buf.capacity() << " vs " << cap_after_first);
}

void test_compact_and_grow_with_dead_prefix() {
    Buffer buf;
    // 写入 200 字节后消费 150 字节，制造 read_pos_ = 150 死区
    std::vector<uint8_t> init_data(200);
    for (size_t i = 0; i < init_data.size(); ++i) {
        init_data[i] = static_cast<uint8_t>(i & 0xFF);
    }
    buf_append(buf, init_data.data(), init_data.size());
    buf_consume(buf, 150);
    CHECK_TRUE("compact_and_grow", buf.size() == 50, "部分消费后 size 应为 50");

    // 触发 compact（此时 capacity=256，readable=50<=128，追加 120 字节可在原地紧缩）
    const size_t cap_before_compact = buf.capacity();
    std::vector<uint8_t> extra(120);
    for (size_t i = 0; i < extra.size(); ++i) {
        extra[i] = static_cast<uint8_t>((i + 200) & 0xFF);
    }
    buf_append(buf, extra.data(), extra.size());
    CHECK_TRUE("compact_and_grow",
               buf.capacity() == cap_before_compact,
               "满足紧缩条件时不应无谓扩容");
    CHECK_TRUE("compact_and_grow", buf.size() == 170, "紧缩追加后 size 应为 170");
    for (size_t i = 0; i < 170; ++i) {
        const auto expect = static_cast<uint8_t>((150 + i) & 0xFF);
        CHECK_TRUE("compact_and_grow", buf[i] == expect, "紧缩后字节错位 idx=" << i);
    }

    // 再次制造死区后直接触发带死区扩容
    buf_consume(buf, 100);
    std::vector<uint8_t> big(1024);
    for (size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFF);
    }
    buf_append(buf, big.data(), big.size());
    CHECK_TRUE("compact_and_grow", buf.size() == 70 + big.size(), "带死区扩容后 size 错误");
    for (size_t i = 0; i < 70; ++i) {
        const auto expect = static_cast<uint8_t>((250 + i) & 0xFF);
        CHECK_TRUE("compact_and_grow", buf[i] == expect, "扩容后旧字节错位 idx=" << i);
    }
    for (size_t i = 0; i < big.size(); ++i) {
        CHECK_TRUE("compact_and_grow", buf[70 + i] == big[i], "扩容后新字节错位 idx=" << i);
    }
}

void test_relative_offset_backfill() {
    Buffer out;
    // 构造前置已消费死区 + 未读前置数据，确保 read_pos_ > 0 且前置数据不得被破坏
    const std::string dead_prefix(120, 'X');
    const std::string live_prefix = "KEEP_ME_PREFIX";
    buf_append(out, reinterpret_cast<const uint8_t *>(dead_prefix.data()), dead_prefix.size());
    buf_append(out, reinterpret_cast<const uint8_t *>(live_prefix.data()), live_prefix.size());
    buf_consume(out, dead_prefix.size());

    // 在前置未读数据后开始编码 TLV 数组响应，并写入足够多元素触发扩容
    size_t header_pos = 0;
    response_begin(out, &header_pos);
    CHECK_TRUE("relative_offset_backfill",
               header_pos == live_prefix.size(),
               "response_begin 返回的偏移必须相对于 read_pos_");

    const size_t arr_ctx = out_begin_arr(out);
    constexpr uint32_t kItems = 120;
    for (uint32_t i = 0; i < kItems; ++i) {
        out_str(out, std::string(32, static_cast<char>('a' + (i % 26))));
    }
    out_end_arr(out, arr_ctx, kItems);
    response_end(out, header_pos);

    // 校验前置未读数据完好
    CHECK_TRUE("relative_offset_backfill",
               std::memcmp(out.data(), live_prefix.data(), live_prefix.size()) == 0,
               "前置未读数据在 compact/扩容与回填后被破坏");

    // 校验外层长度头与数组元素个数回填精确
    const uint8_t *resp_ptr = out.data() + live_prefix.size();
    uint32_t outer_len = 0;
    std::memcpy(&outer_len, resp_ptr, 4);
    const size_t expect_outer = out.size() - live_prefix.size() - 4;
    CHECK_TRUE("relative_offset_backfill",
               outer_len == expect_outer,
               "外层长度回填错误: " << outer_len << " vs " << expect_outer);
    CHECK_TRUE("relative_offset_backfill",
               resp_ptr[4] == TAG_ARR,
               "响应 tag 应为 TAG_ARR");
    uint32_t arr_n = 0;
    std::memcpy(&arr_n, resp_ptr + 5, 4);
    CHECK_TRUE("relative_offset_backfill",
               arr_n == kItems,
               "数组长度回填错误: " << arr_n << " vs " << kItems);
}

void test_truncate_and_shrink() {
    Buffer buf;
    const std::string dead(80, 'd');
    const std::string head = "header";
    const std::string tail = "tail_to_drop";
    buf_append(buf, reinterpret_cast<const uint8_t *>(dead.data()), dead.size());
    buf_append(buf, reinterpret_cast<const uint8_t *>(head.data()), head.size());
    buf_append(buf, reinterpret_cast<const uint8_t *>(tail.data()), tail.size());
    buf_consume(buf, dead.size());

    buf.truncate(head.size());
    CHECK_TRUE("truncate_and_shrink",
               buf.size() == head.size() && std::memcmp(buf.data(), head.data(), head.size()) == 0,
               "truncate 保留前缀内容不匹配");

    // 1. 持续大包不缩容（防抖动回归）：反复写入 512KB 并读空，容量应保持热复用不缩回
    std::vector<uint8_t> huge(512 * 1024, 0xAB);
    buf_append(buf, huge.data(), huge.size());
    const size_t cap_huge = buf.capacity();
    CHECK_TRUE("truncate_and_shrink",
               cap_huge > Buffer::kShrinkThreshold,
               "写入 512KB 后 capacity 应大于缩容阈值");
    buf_consume(buf, buf.size());
    CHECK_TRUE("truncate_and_shrink",
               buf.empty() && buf.capacity() == cap_huge,
               "单次大包读空后不应立即缩容: capacity=" << buf.capacity());

    for (uint32_t i = 0; i < Buffer::kShrinkIdleDrains * 2; ++i) {
        buf_append(buf, huge.data(), huge.size());
        buf_consume(buf, buf.size());
        CHECK_TRUE("truncate_and_shrink",
                   buf.capacity() == cap_huge,
                   "持续大包第 " << i << " 轮发生无谓缩容: capacity=" << buf.capacity());
    }

    // 2. 连续低水位（<= cap_/4）读空达到 kShrinkIdleDrains 次后才缩回 kShrinkTarget
    const std::vector<uint8_t> small(100, 0xCD);
    for (uint32_t i = 1; i < Buffer::kShrinkIdleDrains; ++i) {
        buf_append(buf, small.data(), small.size());
        buf_consume(buf, buf.size());
        CHECK_TRUE("truncate_and_shrink",
                   buf.capacity() > Buffer::kShrinkThreshold,
                   "低水位读空未满阈值就提前缩容 i=" << i << " capacity=" << buf.capacity());
    }
    buf_append(buf, small.data(), small.size());
    buf_consume(buf, buf.size());
    CHECK_TRUE("truncate_and_shrink",
               buf.empty() && buf.capacity() == Buffer::kShrinkTarget,
               "连续低水位读空满阈值后未缩回 kShrinkTarget: capacity=" << buf.capacity());

    // 3. 单次大包会重置连续低水位计数
    buf_append(buf, huge.data(), huge.size());
    buf_consume(buf, buf.size());
    for (uint32_t i = 1; i < Buffer::kShrinkIdleDrains; ++i) {
        buf_append(buf, small.data(), small.size());
        buf_consume(buf, buf.size());
    }
    CHECK_TRUE("truncate_and_shrink",
               buf.capacity() > Buffer::kShrinkThreshold,
               "重置计数前不应缩容");
    buf_append(buf, huge.data(), huge.size());
    buf_consume(buf, buf.size());
    for (uint32_t i = 1; i < Buffer::kShrinkIdleDrains; ++i) {
        buf_append(buf, small.data(), small.size());
        buf_consume(buf, buf.size());
        CHECK_TRUE("truncate_and_shrink",
                   buf.capacity() > Buffer::kShrinkThreshold,
                   "大包重置计数后提前缩容 i=" << i << " capacity=" << buf.capacity());
    }
    buf_append(buf, small.data(), small.size());
    buf_consume(buf, buf.size());
    CHECK_TRUE("truncate_and_shrink",
               buf.empty() && buf.capacity() == Buffer::kShrinkTarget,
               "重置后再满低水位阈值后未缩回 kShrinkTarget: capacity=" << buf.capacity());

    // 4. truncate(0) 同样遵守迟滞缩容（首轮大包不缩容，连续低水位后缩回 kShrinkTarget）
    buf_append(buf, huge.data(), huge.size());
    buf.truncate(0);
    CHECK_TRUE("truncate_and_shrink",
               buf.empty() && buf.capacity() > Buffer::kShrinkThreshold,
               "大包 truncate(0) 后不应立即缩容: capacity=" << buf.capacity());
    const std::vector<uint8_t> tiny(16, 0xEF);
    for (uint32_t i = 0; i < Buffer::kShrinkIdleDrains - 1; ++i) {
        buf_append(buf, tiny.data(), tiny.size());
        buf.truncate(0);
    }
    CHECK_TRUE("truncate_and_shrink",
               buf.capacity() > Buffer::kShrinkThreshold,
               "truncate(0) 低水位未满阈值前不应缩容: capacity=" << buf.capacity());
    buf_append(buf, tiny.data(), tiny.size());
    buf.truncate(0);
    CHECK_TRUE("truncate_and_shrink",
               buf.empty() && buf.capacity() == Buffer::kShrinkTarget,
               "truncate(0) 连续低水位满阈值后未缩回 kShrinkTarget: capacity=" << buf.capacity());
}

void test_move_semantics() {
    Buffer a;
    const std::string msg = "hello_move_buffer";
    buf_append(a, reinterpret_cast<const uint8_t *>(msg.data()), msg.size());

    Buffer b(std::move(a));
    CHECK_TRUE("move_semantics", a.empty() && a.capacity() == 0, "移动构造后源对象必须为空");
    CHECK_TRUE("move_semantics",
               b.size() == msg.size() && std::memcmp(b.data(), msg.data(), msg.size()) == 0,
               "移动构造后目标对象数据不匹配");

    Buffer c;
    c = std::move(b);
    CHECK_TRUE("move_semantics", b.empty() && b.capacity() == 0, "移动赋值后源对象必须为空");
    CHECK_TRUE("move_semantics",
               c.size() == msg.size() && std::memcmp(c.data(), msg.data(), msg.size()) == 0,
               "移动赋值后目标对象数据不匹配");
}

} // namespace

int main() {
    try {
        test_empty_and_prepare();
        test_reuse_no_growth();
        test_compact_and_grow_with_dead_prefix();
        test_relative_offset_backfill();
        test_truncate_and_shrink();
        test_move_semantics();
        std::cout << "[PASS] test_buffer 全部 6 组用例通过！\n";
        return 0;
    } catch (const TestFailure &e) {
        std::cerr << e.message << "\n";
        return 1;
    }
}
