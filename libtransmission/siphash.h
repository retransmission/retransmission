// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <bit> // std::rotl()
#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint64_t
#include <string_view>

namespace tr
{

struct siphash_key {
    uint64_t k0;
    uint64_t k1;
};

namespace detail
{

[[nodiscard]] constexpr uint64_t siphash_load_le64(char const* const p) noexcept
{
    return static_cast<uint64_t>(static_cast<uint8_t>(p[0])) |
        (static_cast<uint64_t>(static_cast<uint8_t>(p[1])) << 8U) |
        (static_cast<uint64_t>(static_cast<uint8_t>(p[2])) << 16U) |
        (static_cast<uint64_t>(static_cast<uint8_t>(p[3])) << 24U) |
        (static_cast<uint64_t>(static_cast<uint8_t>(p[4])) << 32U) |
        (static_cast<uint64_t>(static_cast<uint8_t>(p[5])) << 40U) |
        (static_cast<uint64_t>(static_cast<uint8_t>(p[6])) << 48U) |
        (static_cast<uint64_t>(static_cast<uint8_t>(p[7])) << 56U);
}

constexpr void sip_round(uint64_t& v0, uint64_t& v1, uint64_t& v2, uint64_t& v3) noexcept
{
    v0 += v1;
    v1 = std::rotl(v1, 13);
    v1 ^= v0;
    v0 = std::rotl(v0, 32);
    v2 += v3;
    v3 = std::rotl(v3, 16);
    v3 ^= v2;
    v0 += v3;
    v3 = std::rotl(v3, 21);
    v3 ^= v0;
    v2 += v1;
    v1 = std::rotl(v1, 17);
    v1 ^= v2;
    v2 = std::rotl(v2, 32);
}

struct siphash_state {
    uint64_t v0;
    uint64_t v1;
    uint64_t v2;
    uint64_t v3;

    explicit constexpr siphash_state(siphash_key const key) noexcept
        : v0{ uint64_t{ 0x736f6d6570736575ULL } ^ key.k0 }
        , v1{ uint64_t{ 0x646f72616e646f6dULL } ^ key.k1 }
        , v2{ uint64_t{ 0x6c7967656e657261ULL } ^ key.k0 }
        , v3{ uint64_t{ 0x7465646279746573ULL } ^ key.k1 }
    {
    }

    constexpr void compress(uint64_t const block) noexcept
    {
        v3 ^= block;
        sip_round(v0, v1, v2, v3);
        sip_round(v0, v1, v2, v3);
        v0 ^= block;
    }

    [[nodiscard]] constexpr uint64_t finish(uint64_t const tail) noexcept
    {
        compress(tail);
        v2 ^= 0xffU;
        sip_round(v0, v1, v2, v3);
        sip_round(v0, v1, v2, v3);
        sip_round(v0, v1, v2, v3);
        sip_round(v0, v1, v2, v3);
        return v0 ^ v1 ^ v2 ^ v3;
    }
};

} // namespace detail

// SipHash-2-4 keyed PRF over an arbitrary byte string.
// Hash untrusted keys with this instead of the unseeded `std::hash`: without
// the secret key, a peer can't choose inputs that collide in one bucket.
[[nodiscard]] constexpr uint64_t siphash24(std::string_view const data, siphash_key const key) noexcept
{
    auto state = detail::siphash_state{ key };

    auto const len = std::size(data);
    auto const* ptr = std::data(data);
    auto const* const end = ptr + (len & ~size_t{ 7U });

    for (; ptr != end; ptr += 8) {
        state.compress(detail::siphash_load_le64(ptr));
    }

    uint64_t tail = static_cast<uint64_t>(len) << 56U;
    for (size_t i = 0U; i < (len & 7U); ++i) {
        tail |= static_cast<uint64_t>(static_cast<uint8_t>(ptr[i])) << (8U * i);
    }

    return state.finish(tail);
}

// SipHash-2-4 over a single 64-bit word (equivalent to hashing its 8 little-endian bytes).
[[nodiscard]] constexpr uint64_t siphash24(uint64_t const word, siphash_key const key) noexcept
{
    static auto constexpr Tail = uint64_t{ sizeof(word) } << 56U;

    auto state = detail::siphash_state{ key };
    state.compress(word);
    return state.finish(Tail);
}

// Generates a fresh random 128-bit SipHash key, falling back to ASLR + clock entropy if std::random_device fails.
[[nodiscard]] siphash_key make_siphash_key() noexcept;

// Returns a lazily initialized per-process random SipHash key.
[[nodiscard]] siphash_key process_siphash_key() noexcept;

// Vectors from `vectors.h` in the SipHash reference implementation, https://github.com/veorq/SipHash
static_assert(
    siphash24(std::string_view{}, siphash_key{ .k0 = 0x0706050403020100ULL, .k1 = 0x0f0e0d0c0b0a0908ULL }) ==
    0x726fdb47dd0e0e31ULL);
static_assert(
    siphash24(
        std::string_view{ "\x00\x01\x02\x03\x04\x05\x06\x07", 8U },
        siphash_key{ .k0 = 0x0706050403020100ULL, .k1 = 0x0f0e0d0c0b0a0908ULL }) == 0x93f5f5799a932462ULL);
static_assert(
    siphash24(uint64_t{ 0x0706050403020100ULL }, siphash_key{ .k0 = 0x0706050403020100ULL, .k1 = 0x0f0e0d0c0b0a0908ULL }) ==
    0x93f5f5799a932462ULL);
static_assert(
    siphash24(
        std::string_view{ "\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e", 15U },
        siphash_key{ .k0 = 0x0706050403020100ULL, .k1 = 0x0f0e0d0c0b0a0908ULL }) == 0xa129ca6149be45e5ULL);

} // namespace tr
