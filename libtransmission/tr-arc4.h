// This file Copyright © Mike Gelfand
// It may be used under the 3-clause BSD (SPDX: BSD-3-Clause).
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <bit> // std::byteswap, std::endian
#include <cstddef> // size_t, std::byte
#include <cstdint> // uint8_t, uint32_t, uint64_t
#include <cstring> // std::memcpy
#include <numeric> // std::iota
#include <span>
#include <type_traits> // std::is_constant_evaluated
#include <utility> // std::swap

#include "libtransmission/tr-assert.h"

// process() calls next() once per byte. Those calls must be inlined
// whatever the surrounding translation unit looks like: when the inliner
// declines, every keystream byte becomes a call through reference
// parameters, which halves throughput.
#if defined(__GNUC__) || defined(__clang__)
#define TR_ARC4_ALWAYS_INLINE [[gnu::always_inline]] inline
#elif defined(_MSC_VER)
#define TR_ARC4_ALWAYS_INLINE __forceinline
#else
#define TR_ARC4_ALWAYS_INLINE inline
#endif

/**
 * This is a tiny and reusable implementation of alleged RC4 cipher.
 * https://en.wikipedia.org/wiki/RC4
 *
 * The use of RC4 is declining due to security concerns.
 * Popular cryptographic libraries have deprecated or removed it:
 *
 *  - OpenSSL: disabled by default in 1.1, moved to "legacy" in 3.0
 *  - WolfSSL (CyaSSL): disabled by default in 3.4.6
 *  - MbedTLS (PolarSSL): removed in 3.0
 *
 * Nonetheless it's still used in BitTorrent Protocol Encryption
 * https://en.wikipedia.org/wiki/BitTorrent_protocol_encryption,
 * so this header file provides an implementation.
 */
class tr_arc4
{
public:
    // key must not be empty: the schedule below indexes it modulo its size
    constexpr void init(std::span<std::byte const> key)
    {
        TR_ASSERT(!std::empty(key));

        // NOLINTNEXTLINE(modernize-use-ranges): TODO(c++23) P2440, gcc 13.1, clang 23
        std::iota(std::begin(s_), std::end(s_), uint32_t{ 0 });

        for (size_t i = 0, j = 0; i < 256; ++i) {
            j = static_cast<uint8_t>(j + s_[i] + std::to_integer<uint8_t>(key[i % std::size(key)]));
            std::swap(s_[i], s_[j]);
        }
    }

    // tgt must hold at least std::size(src) bytes; src and tgt may be equal
    constexpr void process(std::span<std::byte const> src, std::span<std::byte> tgt)
    {
        // the loops below write through a raw pointer, so nothing else checks this
        TR_ASSERT(std::size(tgt) >= std::size(src));

        auto const* in = std::data(src);
        auto* out = std::data(tgt);
        auto remaining = std::size(src);
        auto* const s = std::data(s_);
        auto i = i_;
        auto j = uint32_t{ j_ };

        // Eight steps share one output store. That store may alias
        // the table, and would hold the next table loads behind it.
        // Written out: -O2 would not unroll a counted loop.
        while (remaining >= 8U) {
            auto keystream = uint64_t{ next(s, i, j) };
            keystream |= uint64_t{ next(s, i, j) } << 8U;
            keystream |= uint64_t{ next(s, i, j) } << 16U;
            keystream |= uint64_t{ next(s, i, j) } << 24U;
            keystream |= uint64_t{ next(s, i, j) } << 32U;
            keystream |= uint64_t{ next(s, i, j) } << 40U;
            keystream |= uint64_t{ next(s, i, j) } << 48U;
            keystream |= uint64_t{ next(s, i, j) } << 56U;
            xor_eight(in, out, keystream);
            in += 8U;
            out += 8U;
            remaining -= 8U;
        }
        while (remaining > 0U) {
            *out++ = *in++ ^ static_cast<std::byte>(next(s, i, j));
            --remaining;
        }

        i_ = i;
        j_ = static_cast<uint8_t>(j);
    }

    constexpr void discard(size_t length)
    {
        while (length-- > 0) {
            advance(i_, j_);
        }
    }

private:
    // One keystream byte: advances i and j and swaps their entries.
    // j is a running sum. Only its low byte is an index.
    [[nodiscard]] TR_ARC4_ALWAYS_INLINE static constexpr uint32_t next(uint32_t* const s, uint8_t& i, uint32_t& j) noexcept
    {
        i = static_cast<uint8_t>(i + 1U);
        auto const x = s[i];
        j += x;
        auto const y = s[static_cast<uint8_t>(j)];
        s[i] = y;
        s[static_cast<uint8_t>(j)] = x;
        return s[static_cast<uint8_t>(x + y)];
    }

    // out[k] = in[k] ^ byte k of keystream, lowest first
    static constexpr void xor_eight(std::byte const* const in, std::byte* const out, uint64_t keystream) noexcept
    {
        // std::memcpy() is not constexpr
        if (std::is_constant_evaluated()) {
            for (size_t k = 0; k < 8U; ++k) {
                out[k] = in[k] ^ static_cast<std::byte>(keystream >> (8U * k));
            }
            return;
        }

        // the keystream's bytes, in memory order
        if constexpr (std::endian::native == std::endian::big) {
            keystream = std::byteswap(keystream);
        }
        auto word = uint64_t{};
        std::memcpy(&word, in, sizeof(word));
        word ^= keystream;
        std::memcpy(out, &word, sizeof(word));
    }

    // Advances the state past one byte without producing its keystream value.
    constexpr void advance(uint8_t& i, uint8_t& j) noexcept
    {
        i += 1;
        auto const x = s_[i];
        j = static_cast<uint8_t>(j + x);
        auto const y = s_[j];

        // x and y are already loaded, so store them back directly
        s_[i] = y;
        s_[j] = x;
    }

    // Entries remain in [0, 255]. Word-sized slots make the hot loop
    // faster without changing the byte-sized indices or the keystream.
    std::array<uint32_t, 256> s_ = {};
    uint8_t i_ = 0;
    uint8_t j_ = 0;
};

#undef TR_ARC4_ALWAYS_INLINE
