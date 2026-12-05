#include "common/buffer.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace myredis {
namespace {

std::string as_string(const Buffer& buf) {
    return std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
}

TEST(BufferTest, DefaultConstructedIsEmpty) {
    Buffer buf;
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);
    EXPECT_EQ(buf.wasted_prefix(), 0u);
}

TEST(BufferTest, AppendAndConsumeBasic) {
    Buffer buf;
    buf.append(std::string_view("hello"));
    EXPECT_FALSE(buf.empty());
    EXPECT_EQ(buf.size(), 5u);
    EXPECT_EQ(buf.wasted_prefix(), 0u);
    EXPECT_EQ(as_string(buf), "hello");

    buf.append(std::string_view(" world"));
    EXPECT_EQ(buf.size(), 11u);
    EXPECT_EQ(as_string(buf), "hello world");

    // Partial consume advances read cursor
    buf.consume(6);
    EXPECT_FALSE(buf.empty());
    EXPECT_EQ(buf.size(), 5u);
    EXPECT_EQ(buf.wasted_prefix(), 6u);
    EXPECT_EQ(as_string(buf), "world");

    // Consuming zero bytes is a no-op
    buf.consume(0);
    EXPECT_EQ(buf.size(), 5u);
    EXPECT_EQ(buf.wasted_prefix(), 6u);
    EXPECT_EQ(as_string(buf), "world");

    // Consuming all remaining bytes resets both cursors to zero
    buf.consume(5);
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);
    EXPECT_EQ(buf.wasted_prefix(), 0u);

    // Consuming more than size() (and consuming from empty) clamps safely and resets cursors
    buf.consume(100);
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.wasted_prefix(), 0u);

    buf.append(std::string_view("hi"));
    buf.consume(1);
    EXPECT_EQ(buf.wasted_prefix(), 1u);
    buf.consume(999);
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);
    EXPECT_EQ(buf.wasted_prefix(), 0u);
}

TEST(BufferTest, AppendZeroLengthIsSafe) {
    Buffer buf;
    buf.append(nullptr, 0);
    buf.append(std::string_view{});
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);

    buf.append(std::string_view("abc"));
    buf.append(nullptr, 0);
    buf.append(std::string_view{});
    EXPECT_EQ(buf.size(), 3u);
    EXPECT_EQ(as_string(buf), "abc");
}

TEST(BufferTest, AppendRawBytesAndBinarySafety) {
    const uint8_t raw[] = {0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff, 0x00};
    Buffer buf;
    buf.append(raw, sizeof(raw));
    ASSERT_EQ(buf.size(), sizeof(raw));
    EXPECT_EQ(std::memcmp(buf.data(), raw, sizeof(raw)), 0);

    buf.consume(2);
    ASSERT_EQ(buf.size(), sizeof(raw) - 2);
    EXPECT_EQ(std::memcmp(buf.data(), raw + 2, sizeof(raw) - 2), 0);
}

TEST(BufferTest, AppendU32LittleEndian) {
    Buffer buf;
    buf.append_u32_le(0x00000000u);
    buf.append_u32_le(0x12345678u);
    buf.append_u32_le(0x01020304u);
    buf.append_u32_le(0xFFFFFFFFu);

    const uint8_t expected[] = {
        0x00, 0x00, 0x00, 0x00,
        0x78, 0x56, 0x34, 0x12,
        0x04, 0x03, 0x02, 0x01,
        0xFF, 0xFF, 0xFF, 0xFF,
    };
    ASSERT_EQ(buf.size(), sizeof(expected));
    EXPECT_EQ(std::memcmp(buf.data(), expected, sizeof(expected)), 0);
}

TEST(BufferTest, ClearResetsCursorsAndContent) {
    Buffer buf;
    buf.append(std::string_view("abcdefghij"));
    buf.consume(4);
    EXPECT_EQ(buf.size(), 6u);
    EXPECT_EQ(buf.wasted_prefix(), 4u);

    buf.clear();
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);
    EXPECT_EQ(buf.wasted_prefix(), 0u);

    // Reusable after clear
    buf.append(std::string_view("xyz"));
    EXPECT_EQ(buf.size(), 3u);
    EXPECT_EQ(buf.wasted_prefix(), 0u);
    EXPECT_EQ(as_string(buf), "xyz");
}

TEST(BufferTest, CompactionReclaimsWastedPrefixWithoutUnboundedGrowth) {
    Buffer buf;

    // Seed buffer with 16 KiB and leave a small unread tail so cursor cannot
    // simply reset to 0 on empty.
    const std::string seed(16384, 'A');
    buf.append(seed);
    buf.consume(16000);
    ASSERT_EQ(buf.size(), 384u);
    ASSERT_EQ(buf.wasted_prefix(), 16000u);

    // Stream 8 MiB through the buffer while always keeping some unread bytes.
    // Compaction must reclaim the wasted prefix instead of growing indefinitely.
    bool saw_compaction = false;
    const size_t chunk_size = 1024;
    constexpr int kIterations = 8192;
    size_t expected_next_byte = 0;

    // Drain initial 384 'A's as we go.
    size_t initial_remaining = 384;
    size_t write_seq = 0;

    for (int i = 0; i < kIterations; ++i) {
        std::vector<uint8_t> chunk(chunk_size);
        for (size_t j = 0; j < chunk_size; ++j) {
            chunk[j] = static_cast<uint8_t>((write_seq++) & 0xFFu);
        }

        const size_t prev_wasted = buf.wasted_prefix();
        buf.append(chunk.data(), chunk.size());
        if (buf.wasted_prefix() < prev_wasted) {
            saw_compaction = true;
        }

        // Consume chunk_size bytes (leaving 384 unread bytes every iteration).
        ASSERT_GE(buf.size(), chunk_size);
        const uint8_t* p = buf.data();
        for (size_t j = 0; j < chunk_size; ++j) {
            if (initial_remaining > 0) {
                ASSERT_EQ(p[j], static_cast<uint8_t>('A'));
                --initial_remaining;
            } else {
                ASSERT_EQ(p[j], static_cast<uint8_t>((expected_next_byte++) & 0xFFu));
            }
        }
        buf.consume(chunk_size);
    }

    EXPECT_TRUE(saw_compaction);
    // Capacity should stay tightly bounded (far below the 8 MiB streamed).
    EXPECT_LE(buf.capacity(), 256u * 1024u);

    // Verify remaining 384 unread bytes are completely intact.
    ASSERT_EQ(buf.size(), 384u);
    const uint8_t* tail = buf.data();
    for (size_t j = 0; j < 384u; ++j) {
        ASSERT_EQ(tail[j], static_cast<uint8_t>((expected_next_byte++) & 0xFFu));
    }
    buf.consume(384u);
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.wasted_prefix(), 0u);
}

TEST(BufferTest, LargeBlockAppendAndPartialConsume) {
    constexpr size_t kLargeSize = 2u * 1024u * 1024u;  // 2 MiB
    std::vector<uint8_t> payload(kLargeSize);
    for (size_t i = 0; i < kLargeSize; ++i) {
        payload[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    }

    Buffer buf;
    buf.append(payload.data(), payload.size());
    ASSERT_EQ(buf.size(), kLargeSize);
    EXPECT_GE(buf.capacity(), kLargeSize);
    EXPECT_EQ(std::memcmp(buf.data(), payload.data(), kLargeSize), 0);

    // Consume in uneven strides
    size_t offset = 0;
    const size_t strides[] = {1, 4096, 65537, 500000, 1024 * 1024};
    for (size_t stride : strides) {
        ASSERT_EQ(std::memcmp(buf.data(), payload.data() + offset, stride), 0);
        buf.consume(stride);
        offset += stride;
        EXPECT_EQ(buf.size(), kLargeSize - offset);
        EXPECT_EQ(buf.wasted_prefix(), offset);
    }

    // Consume the rest
    const size_t rem = buf.size();
    ASSERT_EQ(std::memcmp(buf.data(), payload.data() + offset, rem), 0);
    buf.consume(rem);
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.wasted_prefix(), 0u);
}

TEST(BufferTest, RepeatedWriteConsumeCyclesVaryingSizes) {
    Buffer buf;
    std::vector<uint8_t> reference;
    size_t ref_head = 0;

    uint32_t rng = 0xC0FFEE11u;
    auto next_u32 = [&rng]() -> uint32_t {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return rng;
    };

    for (int round = 0; round < 2000; ++round) {
        const size_t write_len = (next_u32() % 512u) + 1u;
        std::vector<uint8_t> chunk(write_len);
        for (size_t i = 0; i < write_len; ++i) {
            chunk[i] = static_cast<uint8_t>(next_u32() & 0xFFu);
        }
        buf.append(chunk.data(), chunk.size());
        reference.insert(reference.end(), chunk.begin(), chunk.end());

        const size_t unread = reference.size() - ref_head;
        ASSERT_EQ(buf.size(), unread);

        // Consume a pseudo-random fraction (sometimes all, sometimes 0, sometimes partial)
        size_t consume_len = 0;
        const uint32_t mode = next_u32() % 5u;
        if (mode == 0) {
            consume_len = unread;
        } else if (mode == 1) {
            consume_len = 0;
        } else {
            consume_len = next_u32() % (unread + 1u);
        }

        if (consume_len > 0) {
            ASSERT_EQ(std::memcmp(buf.data(), reference.data() + ref_head, consume_len), 0);
            buf.consume(consume_len);
            ref_head += consume_len;
        }

        if (ref_head == reference.size()) {
            EXPECT_TRUE(buf.empty());
            EXPECT_EQ(buf.wasted_prefix(), 0u);
            reference.clear();
            ref_head = 0;
        }
    }

    // Drain any remaining bytes
    const size_t rem = reference.size() - ref_head;
    ASSERT_EQ(buf.size(), rem);
    if (rem > 0) {
        ASSERT_EQ(std::memcmp(buf.data(), reference.data() + ref_head, rem), 0);
        buf.consume(rem);
    }
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.wasted_prefix(), 0u);
    // Verify capacity did not explode across 2000 rounds (~500 KiB total written)
    EXPECT_LE(buf.capacity(), 64u * 1024u);
}

}  // namespace
}  // namespace myredis
