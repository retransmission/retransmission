// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <mutex>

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
TR_WC_RNG* get_rng()
{
    static TR_WC_RNG rng;
    static bool rng_initialized = false;

    if (!rng_initialized) {
        if (wc_InitRng(&rng) != 0) {
            return nullptr;
        }

        rng_initialized = true;
    }

    return &rng;
}

std::mutex rng_mutex_;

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

bool tr_rand_buffer_crypto(std::span<std::byte> const buffer)
{
    if (buffer.empty()) {
        return true;
    }

    auto const lock = std::scoped_lock{ rng_mutex_ };
    return wc_RNG_GenerateBlock(get_rng(), reinterpret_cast<byte*>(buffer.data()), buffer.size()) == 0;
}
