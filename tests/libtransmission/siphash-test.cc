// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint64_t
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/crypto-utils.h>
#include <libtransmission/siphash.h>

#include "test-fixtures.h"

using SipHashTest = ::tr::test::TransmissionTest;

TEST_F(SipHashTest, referenceVectors)
{
    static auto constexpr Key = tr::siphash_key{
        .k0 = 0x0706050403020100ULL,
        .k1 = 0x0f0e0d0c0b0a0908ULL,
    };

    // Vectors from `vectors.h` in the SipHash reference implementation, https://github.com/veorq/SipHash
    static auto constexpr Expected = std::array<uint64_t, 64>{
        0x726fdb47dd0e0e31ULL, 0x74f839c593dc67fdULL, 0x0d6c8009d9a94f5aULL, 0x85676696d7fb7e2dULL, 0xcf2794e0277187b7ULL,
        0x18765564cd99a68dULL, 0xcbc9466e58fee3ceULL, 0xab0200f58b01d137ULL, 0x93f5f5799a932462ULL, 0x9e0082df0ba9e4b0ULL,
        0x7a5dbbc594ddb9f3ULL, 0xf4b32f46226bada7ULL, 0x751e8fbc860ee5fbULL, 0x14ea5627c0843d90ULL, 0xf723ca908e7af2eeULL,
        0xa129ca6149be45e5ULL, 0x3f2acc7f57c29bdbULL, 0x699ae9f52cbe4794ULL, 0x4bc1b3f0968dd39cULL, 0xbb6dc91da77961bdULL,
        0xbed65cf21aa2ee98ULL, 0xd0f2cbb02e3b67c7ULL, 0x93536795e3a33e88ULL, 0xa80c038ccd5ccec8ULL, 0xb8ad50c6f649af94ULL,
        0xbce192de8a85b8eaULL, 0x17d835b85bbb15f3ULL, 0x2f2e6163076bcfadULL, 0xde4daaaca71dc9a5ULL, 0xa6a2506687956571ULL,
        0xad87a3535c49ef28ULL, 0x32d892fad841c342ULL, 0x7127512f72f27cceULL, 0xa7f32346f95978e3ULL, 0x12e0b01abb051238ULL,
        0x15e034d40fa197aeULL, 0x314dffbe0815a3b4ULL, 0x027990f029623981ULL, 0xcadcd4e59ef40c4dULL, 0x9abfd8766a33735cULL,
        0x0e3ea96b5304a7d0ULL, 0xad0c42d6fc585992ULL, 0x187306c89bc215a9ULL, 0xd4a60abcf3792b95ULL, 0xf935451de4f21df2ULL,
        0xa9538f0419755787ULL, 0xdb9acddff56ca510ULL, 0xd06c98cd5c0975ebULL, 0xe612a3cb9ecba951ULL, 0xc766e62cfcadaf96ULL,
        0xee64435a9752fe72ULL, 0xa192d576b245165aULL, 0x0a8787bf8ecb74b2ULL, 0x81b3e73d20b49b6fULL, 0x7fa8220ba3b2eceaULL,
        0x245731c13ca42499ULL, 0xb78dbfaf3a8d83bdULL, 0xea1ad565322a1a0bULL, 0x60e61c23a3795013ULL, 0x6606d7e446282b93ULL,
        0x6ca4ecb15c5f91e1ULL, 0x9f626da15c9625f3ULL, 0xe51b38608ef25f57ULL, 0x958a324ceb064572ULL,
    };

    auto input = std::array<char, 64>{};
    for (size_t i = 0U; i < std::size(input); ++i) {
        input[i] = static_cast<char>(static_cast<uint8_t>(i));
    }

    for (size_t len = 0U; len < std::size(Expected); ++len) {
        EXPECT_EQ(Expected[len], tr::siphash24(std::string_view{ std::data(input), len }, Key)) << "len=" << len;
    }
}

TEST_F(SipHashTest, wordOverloadMatchesLittleEndianBytes)
{
    auto const key = tr::make_siphash_key();

    static auto constexpr EdgeWords = std::array<uint64_t, 6>{
        0ULL, 1ULL, 0x0706050403020100ULL, 0x8000000000000000ULL, 0x55555555aaaaaaaaULL, 0xffffffffffffffffULL,
    };

    auto const check_word = [&](uint64_t const word) {
        auto bytes = std::array<char, sizeof(word)>{};
        for (size_t i = 0U; i < sizeof(word); ++i) {
            bytes[i] = static_cast<char>(static_cast<uint8_t>(word >> (i * 8U)));
        }
        EXPECT_EQ(tr::siphash24(std::string_view{ std::data(bytes), std::size(bytes) }, key), tr::siphash24(word, key));
    };

    for (auto const word : EdgeWords) {
        check_word(word);
    }

    for (size_t i = 0U; i < 256U; ++i) {
        check_word(tr_rand_obj<uint64_t>());
    }
}

TEST_F(SipHashTest, keyGeneratorsProduceConsistentProcessKeyAndDistinctFreshKeys)
{
    auto const k1 = tr::make_siphash_key();
    auto const k2 = tr::make_siphash_key();
    EXPECT_FALSE(k1.k0 == 0ULL && k1.k1 == 0ULL);
    EXPECT_FALSE(k1.k0 == k2.k0 && k1.k1 == k2.k1);

    static auto constexpr ThreadCount = size_t{ 8U };
    auto observed = std::array<tr::siphash_key, ThreadCount>{};
    auto threads = std::vector<std::thread>{};
    threads.reserve(ThreadCount);
    for (size_t i = 0U; i < ThreadCount; ++i) {
        threads.emplace_back([&observed, i]() { observed[i] = tr::process_siphash_key(); });
    }
    for (auto& t : threads) {
        t.join();
    }

    auto const expected = tr::process_siphash_key();
    EXPECT_FALSE(expected.k0 == 0ULL && expected.k1 == 0ULL);
    for (auto const& seen : observed) {
        EXPECT_EQ(expected.k0, seen.k0);
        EXPECT_EQ(expected.k1, seen.k1);
    }
}
