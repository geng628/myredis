#include "common/buffer.h"
#include "common/common.h"
#include "protocol/codec.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace myredis {
namespace {

TEST(ProtocolTest, SingleFrameEncodeDecodeRoundTrip) {
    Buffer buf;
    encode_frame(buf, "PING");

    // Wire format: 4-byte little-endian length (4) + "PING"
    ASSERT_EQ(buf.size(), 8u);
    const uint8_t expected_hdr[4] = {0x04, 0x00, 0x00, 0x00};
    EXPECT_EQ(std::memcmp(buf.data(), expected_hdr, 4), 0);
    EXPECT_EQ(std::memcmp(buf.data() + 4, "PING", 4), 0);

    FrameDecodeResult res = try_decode_frame(buf);
    EXPECT_EQ(res.status, ParseStatus::kOk);
    EXPECT_EQ(res.payload, "PING");
    EXPECT_TRUE(res.error_msg.empty());
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.wasted_prefix(), 0u);
}

TEST(ProtocolTest, EmptyPayloadFrame) {
    Buffer buf;
    encode_frame(buf, "");

    ASSERT_EQ(buf.size(), 4u);
    const uint8_t expected_hdr[4] = {0x00, 0x00, 0x00, 0x00};
    EXPECT_EQ(std::memcmp(buf.data(), expected_hdr, 4), 0);

    FrameDecodeResult res = try_decode_frame(buf);
    EXPECT_EQ(res.status, ParseStatus::kOk);
    EXPECT_TRUE(res.payload.empty());
    EXPECT_TRUE(buf.empty());
}

TEST(ProtocolTest, BinaryPayloadWithNullBytes) {
    std::string binary;
    binary.reserve(256);
    for (int i = 0; i < 256; ++i) {
        binary.push_back(static_cast<char>(i));
    }

    Buffer buf;
    encode_frame(buf, binary);
    ASSERT_EQ(buf.size(), 4u + 256u);

    FrameDecodeResult res = try_decode_frame(buf);
    EXPECT_EQ(res.status, ParseStatus::kOk);
    EXPECT_EQ(res.payload.size(), 256u);
    EXPECT_EQ(res.payload, binary);
    EXPECT_TRUE(buf.empty());
}

TEST(ProtocolTest, ExplicitLittleEndianHeaderDecoding) {
    Buffer buf;
    const uint8_t frame[] = {0x05, 0x00, 0x00, 0x00, 'h', 'e', 'l', 'l', 'o'};
    buf.append(frame, sizeof(frame));

    FrameDecodeResult res = try_decode_frame(buf);
    EXPECT_EQ(res.status, ParseStatus::kOk);
    EXPECT_EQ(res.payload, "hello");
    EXPECT_TRUE(buf.empty());
}

TEST(ProtocolTest, IncompleteHeaderReturnsNeedMoreWithoutMutatingBuffer) {
    Buffer wire;
    encode_frame(wire, "hello");
    ASSERT_EQ(wire.size(), 9u);

    // 0 bytes -> kNeedMore
    Buffer in;
    {
        FrameDecodeResult res = try_decode_frame(in);
        EXPECT_EQ(res.status, ParseStatus::kNeedMore);
        EXPECT_EQ(in.size(), 0u);
    }

    // 1, 2, 3 bytes -> kNeedMore and buffer must remain intact
    for (size_t n = 1; n <= 3; ++n) {
        in.append(wire.data() + (n - 1), 1);
        ASSERT_EQ(in.size(), n);

        FrameDecodeResult res = try_decode_frame(in);
        EXPECT_EQ(res.status, ParseStatus::kNeedMore);
        EXPECT_EQ(in.size(), n);
        EXPECT_EQ(std::memcmp(in.data(), wire.data(), n), 0);
    }

    // Append remaining 6 bytes (last header byte + 5-byte payload) -> kOk
    in.append(wire.data() + 3, wire.size() - 3);
    FrameDecodeResult res = try_decode_frame(in);
    EXPECT_EQ(res.status, ParseStatus::kOk);
    EXPECT_EQ(res.payload, "hello");
    EXPECT_TRUE(in.empty());
}

TEST(ProtocolTest, IncompleteBodyHalfPacketReturnsNeedMoreWithoutMutatingBuffer) {
    const std::string payload(100, 'X');
    Buffer wire;
    encode_frame(wire, payload);
    ASSERT_EQ(wire.size(), 104u);

    Buffer in;
    // Feed header only (4 bytes, 0 payload bytes)
    in.append(wire.data(), 4);
    {
        FrameDecodeResult res = try_decode_frame(in);
        EXPECT_EQ(res.status, ParseStatus::kNeedMore);
        EXPECT_EQ(in.size(), 4u);
        EXPECT_EQ(std::memcmp(in.data(), wire.data(), 4), 0);
    }

    // Feed 50 bytes of payload (54 total)
    in.append(wire.data() + 4, 50);
    {
        FrameDecodeResult res = try_decode_frame(in);
        EXPECT_EQ(res.status, ParseStatus::kNeedMore);
        EXPECT_EQ(in.size(), 54u);
        EXPECT_EQ(std::memcmp(in.data(), wire.data(), 54), 0);
    }

    // Feed up to 99 bytes of payload (103 total, 1 byte short)
    in.append(wire.data() + 54, 49);
    {
        FrameDecodeResult res = try_decode_frame(in);
        EXPECT_EQ(res.status, ParseStatus::kNeedMore);
        EXPECT_EQ(in.size(), 103u);
        EXPECT_EQ(std::memcmp(in.data(), wire.data(), 103), 0);
    }

    // Feed final byte -> kOk
    in.append(wire.data() + 103, 1);
    {
        FrameDecodeResult res = try_decode_frame(in);
        EXPECT_EQ(res.status, ParseStatus::kOk);
        EXPECT_EQ(res.payload, payload);
        EXPECT_TRUE(in.empty());
    }
}

TEST(ProtocolTest, StickyPacketsPipeliningAndTrailingPartialFrame) {
    std::vector<std::string> messages;
    messages.push_back("");
    messages.push_back("PING");
    for (int i = 0; i < 100; ++i) {
        messages.push_back("msg-" + std::to_string(i) + "-" + std::string(static_cast<size_t>(i % 17), 'z'));
    }

    Buffer stream;
    for (const auto& msg : messages) {
        encode_frame(stream, msg);
    }

    // Append a partial trailing frame (header + half payload)
    Buffer trailing_wire;
    encode_frame(trailing_wire, "trailing-frame-data");
    const size_t partial_len = 9;  // 4-byte header + 5 bytes of payload
    stream.append(trailing_wire.data(), partial_len);

    // Decode all complete pipelined frames
    std::vector<std::string> decoded;
    while (true) {
        FrameDecodeResult res = try_decode_frame(stream);
        if (res.status == ParseStatus::kNeedMore) {
            break;
        }
        ASSERT_EQ(res.status, ParseStatus::kOk);
        decoded.push_back(std::move(res.payload));
    }

    ASSERT_EQ(decoded.size(), messages.size());
    EXPECT_EQ(decoded, messages);

    // Trailing partial frame must remain untouched and buffer has non-zero wasted prefix
    EXPECT_EQ(stream.size(), partial_len);
    EXPECT_GT(stream.wasted_prefix(), 0u);
    EXPECT_EQ(std::memcmp(stream.data(), trailing_wire.data(), partial_len), 0);

    // Complete the trailing frame (also tests decoding when read_pos_ > 0)
    stream.append(trailing_wire.data() + partial_len, trailing_wire.size() - partial_len);
    FrameDecodeResult final_res = try_decode_frame(stream);
    EXPECT_EQ(final_res.status, ParseStatus::kOk);
    EXPECT_EQ(final_res.payload, "trailing-frame-data");
    EXPECT_TRUE(stream.empty());
}

TEST(ProtocolTest, ByteByByteTrickleMultipleFrames) {
    const std::vector<std::string> expected = {"", "A", "PING", "second message"};
    Buffer wire;
    for (const auto& s : expected) {
        encode_frame(wire, s);
    }

    Buffer in;
    std::vector<std::string> decoded;
    for (size_t i = 0; i < wire.size(); ++i) {
        in.append(wire.data() + i, 1);
        while (true) {
            FrameDecodeResult res = try_decode_frame(in);
            if (res.status == ParseStatus::kNeedMore) {
                break;
            }
            ASSERT_EQ(res.status, ParseStatus::kOk);
            decoded.push_back(std::move(res.payload));
        }
    }

    EXPECT_EQ(decoded, expected);
    EXPECT_TRUE(in.empty());
}

TEST(ProtocolTest, OversizedFrameReturnsError) {
    // Exactly kMaxMsgSize + 1 -> kError
    {
        Buffer buf;
        buf.append_u32_le(static_cast<uint32_t>(kMaxMsgSize + 1));
        buf.append(std::string_view("abcd"));

        FrameDecodeResult res = try_decode_frame(buf);
        EXPECT_EQ(res.status, ParseStatus::kError);
        EXPECT_FALSE(res.error_msg.empty());
    }

    // Max uint32 (0xFFFFFFFF) -> kError (also checks against uint32_t overflow in 4 + len)
    {
        Buffer buf;
        buf.append_u32_le(0xFFFFFFFFu);

        FrameDecodeResult res = try_decode_frame(buf);
        EXPECT_EQ(res.status, ParseStatus::kError);
        EXPECT_FALSE(res.error_msg.empty());
    }

    // Exact boundary kMaxMsgSize with incomplete body -> kNeedMore (NOT kError)
    {
        Buffer buf;
        buf.append_u32_le(static_cast<uint32_t>(kMaxMsgSize));
        buf.append(std::string_view("partial"));

        FrameDecodeResult res = try_decode_frame(buf);
        EXPECT_EQ(res.status, ParseStatus::kNeedMore);
        EXPECT_EQ(buf.size(), 11u);
    }
}

TEST(ProtocolTest, EncodeOversizedFrameThrowsWithoutModifyingOutput) {
    Buffer out;
    out.append(std::string_view("existing"));
    const size_t before_size = out.size();

    std::string oversized(kMaxMsgSize + 1, 'A');
    EXPECT_THROW(encode_frame(out, oversized), std::length_error);

    EXPECT_EQ(out.size(), before_size);
    EXPECT_EQ(std::memcmp(out.data(), "existing", before_size), 0);
}

}  // namespace
}  // namespace myredis
