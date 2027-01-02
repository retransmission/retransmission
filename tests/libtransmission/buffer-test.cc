// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstddef> // std::byte
#include <cstdint> // uint16_t, uint32_t, uint64_t
#include <limits>
#include <memory>
#include <new> // std::bad_alloc
#include <ratio>
#include <span>
#include <string>
#include <string_view>

#include <libtransmission/crypto-utils.h>
#include <libtransmission/tr-buffer.h>

#include "test-fixtures.h"

using BufferTest = ::tr::test::TransmissionTest;
using namespace std::literals;
using Buffer = tr::StackBuffer<1024, std::byte>;

TEST_F(BufferTest, reserveSpaceCommitsOnlyWrittenBytes)
{
    auto buf = tr::StackBuffer<16>{};
    EXPECT_TRUE(buf.empty());

    auto const first = "payload"sv;
    auto const [head, head_space] = buf.reserve_space(16);
    ASSERT_GE(head_space, first.size());
    EXPECT_TRUE(buf.empty());
    std::copy_n(reinterpret_cast<std::byte const*>(first.data()), first.size(), head);
    buf.commit_space(first.size());
    EXPECT_EQ(first, buf.to_string_view());

    auto const last = "tail"sv;
    auto const [tail, tail_space] = buf.reserve_space(1024);
    ASSERT_GE(tail_space, last.size());
    EXPECT_EQ(first, buf.to_string_view());
    std::copy_n(reinterpret_cast<std::byte const*>(last.data()), last.size(), tail);
    buf.commit_space(last.size());
    EXPECT_EQ("payloadtail"sv, buf.to_string_view());
    buf.drain(first.size());
    EXPECT_EQ(last, buf.to_string_view());
    // The tail has 1020 free bytes, and the drained bytes make up the rest.
    EXPECT_EQ(1025U, buf.reserve_space(1025).second);
    EXPECT_EQ(last, buf.to_string_view());
    buf.clear();
    EXPECT_TRUE(buf.empty());
}

TEST_F(BufferTest, reserveSpaceGrowthKeepsLiveBytes)
{
    auto const live = "live"sv;

    auto buf = tr::StackBuffer<16>{};
    buf.add("drained"sv);
    buf.add(live);
    buf.drain("drained"sv.size());

    // Too large for the free tail plus the drained bytes, so each call grows.
    EXPECT_EQ(64U, buf.reserve_space(64).second);
    EXPECT_EQ(live, buf.to_string_view());
    EXPECT_EQ(4096U, buf.reserve_space(4096).second);
    EXPECT_EQ(live, buf.to_string_view());
}

TEST_F(BufferTest, resetReturnsToInlineStorage)
{
    auto buf = tr::StackBuffer<16>{};
    auto const* const inline_storage = buf.reserve_space(1U).first;

    buf.add(std::string(1024U, 'x'));
    ASSERT_NE(inline_storage, buf.data());

    buf.reset();
    EXPECT_TRUE(buf.empty());
    buf.add("hello"sv);
    EXPECT_EQ("hello"sv, buf.to_string_view());
    EXPECT_EQ(inline_storage, buf.data());
}

// A queue that stays nearly full must not move all its data on every write.
TEST_F(BufferTest, nearlyFullQueueRarelyMovesItsData)
{
    static auto constexpr Chunk = size_t{ 16U };
    static auto constexpr Queued = size_t{ 60U };
    static auto constexpr Writes = size_t{ 1000U };

    auto buf = tr::StackBuffer<Chunk * 64U>{};
    auto const chunk = std::array<std::byte, Chunk>{};
    for (auto i = size_t{}; i < Queued; ++i) {
        buf.add(chunk);
    }

    auto n_moves = size_t{};
    for (auto i = size_t{}; i < Writes; ++i) {
        buf.drain(Chunk);
        auto const* const before = buf.data();
        buf.add(chunk);
        n_moves += buf.data() != before ? 1U : 0U;
    }

    EXPECT_EQ(Queued * Chunk, std::size(buf));
    // A move frees at least a quarter of the buffer, so at least a third of what it holds.
    EXPECT_LE(n_moves, Writes / (Queued / 3U));
}

TEST_F(BufferTest, startsWithInSingleSegment)
{
    auto constexpr Hello = "Hello, "sv;
    auto constexpr World = "World"sv;
    auto constexpr Bang = "!"sv;

    auto buf = Buffer{};
    buf.add(Hello);
    EXPECT_TRUE(buf.starts_with(Hello));

    buf.add(World);
    EXPECT_TRUE(buf.starts_with(Hello));
    EXPECT_TRUE(buf.starts_with("Hello, Worl"sv));
    EXPECT_TRUE(buf.starts_with("Hello, World"sv));
    EXPECT_FALSE(buf.starts_with("Hello, World!"sv));
    EXPECT_FALSE(buf.starts_with("Hello!"sv));

    buf.add(Bang);
    EXPECT_FALSE(buf.starts_with("Hello!"));
    EXPECT_TRUE(buf.starts_with(Hello));
    EXPECT_TRUE(buf.starts_with("Hello, Worl"sv));
    EXPECT_TRUE(buf.starts_with("Hello, World"sv));
    EXPECT_TRUE(buf.starts_with("Hello, World!"sv));
}
TEST_F(BufferTest, startsWithInMultiSegment)
{
    auto constexpr Hello = "Hello, "sv;
    auto constexpr World = "World"sv;
    auto constexpr Bang = "!"sv;

    auto buf = std::make_unique<Buffer>();
    buf->add(Buffer{ Hello });
    EXPECT_TRUE(buf->starts_with(Hello));

    buf->add(Buffer{ World });
    EXPECT_TRUE(buf->starts_with(Hello));
    EXPECT_TRUE(buf->starts_with("Hello, Worl"sv));
    EXPECT_TRUE(buf->starts_with("Hello, World"sv));
    EXPECT_FALSE(buf->starts_with("Hello, World!"sv));
    EXPECT_FALSE(buf->starts_with("Hello!"sv));

    buf->add(Buffer{ Bang });
    EXPECT_FALSE(buf->starts_with("Hello!"));
    EXPECT_TRUE(buf->starts_with(Hello));
    EXPECT_TRUE(buf->starts_with("Hello, Worl"sv));
    EXPECT_TRUE(buf->starts_with("Hello, World"sv));
    EXPECT_TRUE(buf->starts_with("Hello, World!"sv));
}

TEST_F(BufferTest, Numbers)
{
    for (auto i = 0; i < 100; ++i) {
        auto const expected_u8 = tr_rand_obj<uint8_t>();
        auto const expected_u16 = tr_rand_obj<uint16_t>();
        auto const expected_u32 = tr_rand_obj<uint32_t>();
        auto const expected_u64 = tr_rand_obj<uint64_t>();

        auto buf = Buffer{};

        buf.add_uint8(expected_u8);
        buf.add_uint16(expected_u16);
        buf.add_uint32(expected_u32);
        buf.add_uint64(expected_u64);

        EXPECT_EQ(expected_u8, buf.to_uint8());
        EXPECT_EQ(expected_u16, buf.to_uint16());
        EXPECT_EQ(expected_u32, buf.to_uint32());
        EXPECT_EQ(expected_u64, buf.to_uint64());

        buf.add_uint64(expected_u64);
        buf.add_uint32(expected_u32);
        buf.add_uint16(expected_u16);
        buf.add_uint8(expected_u8);

        EXPECT_EQ(expected_u64, buf.to_uint64());
        EXPECT_EQ(expected_u32, buf.to_uint32());
        EXPECT_EQ(expected_u16, buf.to_uint16());
        EXPECT_EQ(expected_u8, buf.to_uint8());
    }
}

namespace
{
using Ring = tr::RingBuffer<16, char>;

template<size_t N, typename GrowthFactor>
[[nodiscard]] std::string peekBytes(
    tr::RingBuffer<N, char, GrowthFactor> const& ring,
    size_t const max = std::numeric_limits<size_t>::max())
{
    auto out = std::string{};
    for (auto const span : ring.peek(max)) {
        out.append(std::data(span), std::size(span));
    }
    return out;
}

template<size_t N, typename GrowthFactor>
[[nodiscard]] std::string drainBytes(
    tr::RingBuffer<N, char, GrowthFactor>& ring,
    size_t const max = std::numeric_limits<size_t>::max())
{
    auto out = peekBytes(ring, max);
    ring.drain(std::size(out));
    return out;
}
} // namespace

TEST_F(BufferTest, ringWrapsWithoutMovingOrGrowing)
{
    auto ring = Ring{};
    ring.add("0123456789ab"sv);
    ring.drain(8U);
    EXPECT_TRUE(ring.peek()[1].empty());
    EXPECT_EQ("89ab", peekBytes(ring));

    // 4 bytes fit at the end, 2 wrap to the front: no growth and two spans
    ring.add("cdefgh"sv);
    EXPECT_EQ(16U, ring.capacity());
    EXPECT_EQ(10U, ring.size());
    auto const [first, second] = ring.peek();
    EXPECT_EQ("89abcdef"sv, (std::string_view{ std::data(first), std::size(first) }));
    EXPECT_EQ("gh"sv, (std::string_view{ std::data(second), std::size(second) }));

    // draining across the wrap boundary leaves only the tail of piece 2
    ring.drain(9U);
    EXPECT_EQ(1U, ring.size());
    EXPECT_TRUE(ring.peek()[1].empty());
    EXPECT_EQ("h", drainBytes(ring));
    EXPECT_TRUE(ring.empty());
}

TEST_F(BufferTest, ringFillsExactCapacityWithoutGrowing)
{
    auto ring = Ring{};
    ring.add("0123456789ab"sv);
    ring.drain(11U); // 1 byte left near the end: 4 bytes free at end, 11 at front

    ring.add("cdefghijklmnopq"sv); // 15 bytes: fills all 16 without growing
    EXPECT_EQ(16U, ring.capacity());
    EXPECT_EQ(16U, ring.size());
    EXPECT_EQ("bcdefghijklmnopq", drainBytes(ring));
}

TEST_F(BufferTest, ringGrowsKeepingBothPiecesInOrder)
{
    auto ring = Ring{};
    ring.add("0123456789ab"sv);
    ring.drain(8U);
    ring.add("cdefgh"sv); // wrapped: [89abcdef][gh]

    ring.add("ijklmnop"sv); // total 18 > 16
    EXPECT_EQ(24U, ring.capacity());
    EXPECT_TRUE(ring.peek()[1].empty());
    EXPECT_EQ("89abcdefghijklmnop", drainBytes(ring));
}

TEST_F(BufferTest, ringPeekClampsAcrossBothPieces)
{
    auto ring = Ring{};
    ring.add("0123456789ab"sv);
    ring.drain(8U);
    ring.add("cdefgh"sv); // wrapped: [89abcdef][gh]

    EXPECT_TRUE(ring.peek(0U)[0].empty());
    EXPECT_TRUE(ring.peek(0U)[1].empty());
    EXPECT_TRUE(ring.peek(5U)[1].empty());
    EXPECT_EQ("89abc", peekBytes(ring, 5U));
    EXPECT_TRUE(ring.peek(8U)[1].empty());
    EXPECT_EQ("89abcdef", peekBytes(ring, 8U));
    EXPECT_FALSE(ring.peek(9U)[1].empty());
    EXPECT_EQ("89abcdefg", peekBytes(ring, 9U));
    EXPECT_EQ("89abcdefgh", peekBytes(ring, 99U));
}

TEST_F(BufferTest, ringClearDropsBothPieces)
{
    auto ring = Ring{};
    ring.add("0123456789ab"sv);
    ring.drain(8U);
    ring.add("cdefgh"sv);

    ring.clear();
    EXPECT_TRUE(ring.empty());
    EXPECT_EQ(0U, ring.size());
    EXPECT_TRUE(ring.peek()[0].empty());
    EXPECT_TRUE(ring.peek()[1].empty());
    ring.add("xyz"sv);
    EXPECT_TRUE(ring.peek()[1].empty());
    EXPECT_EQ("xyz", drainBytes(ring));
}

TEST_F(BufferTest, ringWriteSpansWrapBoundary)
{
    auto ring = Ring{};
    ring.add("0123456789ab"sv);
    ring.drain(8U); // 4 bytes free at end, 8 at front

    auto n_spans = size_t{};
    auto next = 'A';
    ring.write(10U, [&](std::span<char> const dst) noexcept {
        ++n_spans;
        for (auto& ch : dst) {
            ch = next++;
        }
    });

    EXPECT_EQ(2U, n_spans);
    EXPECT_EQ(16U, ring.capacity());
    EXPECT_EQ("89abABCDEFGHIJ", drainBytes(ring));
}

TEST_F(BufferTest, ringKeepsTheStreamOverManyWraps)
{
    auto ring = tr::RingBuffer<64, char>{};
    auto expected = std::string{};
    auto got = std::string{};
    auto chunk = std::string{};
    char next = 'a';
    for (size_t i = 0; i < 2000U; ++i) {
        auto const n_add = 1U + ((i * 7U) % 41U);
        chunk.resize(n_add);
        for (auto& ch : chunk) {
            ch = next;
            next = next == 'z' ? 'a' : static_cast<char>(next + 1);
        }
        expected += chunk;
        ring.add(chunk);
        got += drainBytes(ring, (i * 5U) % 47U);
    }
    got += drainBytes(ring);
    EXPECT_EQ(expected, got);
    EXPECT_GE(256U, ring.capacity());
}

TEST_F(BufferTest, overflowSizeThrowsBadAlloc)
{
    auto ring = Ring{};
    ring.add("abcd"sv);
    EXPECT_THROW(ring.write(std::numeric_limits<size_t>::max(), [](std::span<char>) noexcept {}), std::bad_alloc);
    EXPECT_EQ("abcd", drainBytes(ring));

    auto stack = tr::StackBuffer<16, char>{};
    stack.add("abcd"sv);
    EXPECT_THROW((void)stack.reserve_space(std::numeric_limits<size_t>::max()), std::bad_alloc);
    EXPECT_EQ("abcd"sv, stack.to_string_view());
}

TEST_F(BufferTest, smallGrowthFactorStrictlyGrows)
{
    auto ring = tr::RingBuffer<8, char, std::ratio<11, 10>>{};
    ring.add("01234567"sv);
    ring.add("8"sv);
    EXPECT_GT(ring.capacity(), 8U);
    EXPECT_EQ("012345678", drainBytes(ring));

    auto stack = tr::StackBuffer<8, char, std::ratio<11, 10>>{};
    stack.add("01234567"sv);
    stack.drain(1U);
    stack.add("8"sv);
    EXPECT_EQ("12345678"sv, stack.to_string_view());

    auto zero_inline = tr::RingBuffer<0, char>{};
    EXPECT_TRUE(zero_inline.empty());
    EXPECT_TRUE(zero_inline.peek()[0].empty());
    EXPECT_TRUE(zero_inline.peek()[1].empty());
    zero_inline.add("hi"sv);
    EXPECT_EQ("hi", drainBytes(zero_inline));
}
