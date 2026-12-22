// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <span>

#include <wolfssl/options.h>
#include <wolfssl/wolfcrypt/random.h>
#include <wolfssl/wolfcrypt/sha.h>
#include <wolfssl/wolfcrypt/sha256.h>
#include <wolfssl/version.h>

#include "libtransmission/crypto-utils.h"
#include "libtransmission/types.h"

#ifndef WITH_WOLFSSL
#error wolfssl module
#endif

#if LIBWOLFSSL_VERSION_HEX >= 0x04000000 // 4.0.0
using TR_WC_RNG = WC_RNG;
#else
using TR_WC_RNG = RNG;
#endif

namespace
{
std::mutex rng_mutex;
TR_WC_RNG rng;
bool rng_ready = false;

// The caller must hold `rng_mutex`.
[[nodiscard]] bool generate_block(std::span<std::byte> const block)
{
    if (!rng_ready) {
        if (wc_InitRng(&rng) != 0) {
            return false;
        }

        rng_ready = true;
    }

    if (wc_RNG_GenerateBlock(&rng, reinterpret_cast<byte*>(block.data()), block.size()) == 0) {
        return true;
    }

    // A WC_RNG that has failed once fails forever, so let the next call make a new one.
    wc_FreeRng(&rng);
    rng_ready = false;
    return false;
}

} // namespace

// --- sha1

tr_sha1::tr_sha1()
{
    clear();
}

tr_sha1::~tr_sha1() = default;

void tr_sha1::clear()
{
    wc_InitSha(&handle_);
}

void tr_sha1::add(std::span<std::byte const> const data)
{
    if (!data.empty()) {
        wc_ShaUpdate(&handle_, reinterpret_cast<byte const*>(data.data()), data.size());
    }
}

tr_sha1_digest_t tr_sha1::finish()
{
    auto digest = tr_sha1_digest_t{};
    wc_ShaFinal(&handle_, reinterpret_cast<byte*>(std::data(digest)));
    clear();
    return digest;
}

// --- sha256

tr_sha256::tr_sha256()
{
    clear();
}

tr_sha256::~tr_sha256() = default;

void tr_sha256::clear()
{
    wc_InitSha256(&handle_);
}

void tr_sha256::add(std::span<std::byte const> const data)
{
    if (!data.empty()) {
        wc_Sha256Update(&handle_, reinterpret_cast<byte const*>(data.data()), data.size());
    }
}

tr_sha256_digest_t tr_sha256::finish()
{
    auto digest = tr_sha256_digest_t{};
    wc_Sha256Final(&handle_, reinterpret_cast<byte*>(std::data(digest)));
    clear();
    return digest;
}

// ---

bool tr_rand_buffer_crypto(std::span<std::byte> buffer)
{
    // wc_RNG_GenerateBlock() rejects larger requests
    static auto constexpr MaxBlockSize = size_t{ 64U * 1024U };

    auto const lock = std::scoped_lock{ rng_mutex };

    while (!buffer.empty()) {
        auto const block = buffer.first(std::min(MaxBlockSize, buffer.size()));
        if (!generate_block(block)) {
            return false;
        }
        buffer = buffer.subspan(block.size());
    }

    return true;
}
