// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cstddef>
#include <exception>
#include <mutex>
#include <span>

#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>

#include "libtransmission/crypto-utils.h"
#include "libtransmission/types.h"

#if !defined(WITH_MBEDTLS)
#error mbedtls module
#endif

namespace
{
int my_rand(void* /*context*/, unsigned char* const buffer, size_t const buffer_size)
{
    // since we're initializing tr_rand_buffer()'s rng, we can't use tr_rand_buffer() here
    try {
        tr_rand_buffer_std(std::as_writable_bytes(std::span{ buffer, buffer_size }));
        return 0;
    } catch (std::exception const&) { // don't unwind through mbedtls' C code
        return -1;
    }
}

[[nodiscard]] mbedtls_ctr_drbg_context* get_rng()
{
    static mbedtls_ctr_drbg_context rng;
    static bool rng_initialized = false;

    if (!rng_initialized) {
#if MBEDTLS_VERSION_NUMBER >= 0x02000000
        mbedtls_ctr_drbg_init(&rng);

        if (mbedtls_ctr_drbg_seed(&rng, my_rand, nullptr, nullptr, 0) != 0)
#else

        if (mbedtls_ctr_drbg_init(&rng, my_rand, nullptr, nullptr, 0) != 0)
#endif
        {
            mbedtls_ctr_drbg_free(&rng);
            return nullptr;
        }

        rng_initialized = true;
    }

    return &rng;
}

std::recursive_mutex rng_mutex_;

} // namespace

// --- sha1

tr_sha1::tr_sha1()
{
    clear();
}

tr_sha1::~tr_sha1() = default;

void tr_sha1::clear()
{
    mbedtls_sha1_init(&handle_);

#if MBEDTLS_VERSION_NUMBER < 0x03000000 && MBEDTLS_VERSION_NUMBER >= 0x02070000
    mbedtls_sha1_starts_ret(&handle_);
#else
    mbedtls_sha1_starts(&handle_);
#endif
}

void tr_sha1::add(std::span<std::byte const> const data)
{
    if (data.empty()) {
        return;
    }

#if MBEDTLS_VERSION_NUMBER < 0x03000000 && MBEDTLS_VERSION_NUMBER >= 0x02070000
    mbedtls_sha1_update_ret(&handle_, reinterpret_cast<unsigned char const*>(data.data()), data.size());
#else
    mbedtls_sha1_update(&handle_, reinterpret_cast<unsigned char const*>(data.data()), data.size());
#endif
}

tr_sha1_digest_t tr_sha1::finish()
{
    auto digest = tr_sha1_digest_t{};
    auto* const digest_as_uchar = reinterpret_cast<unsigned char*>(std::data(digest));
#if MBEDTLS_VERSION_NUMBER < 0x03000000 && MBEDTLS_VERSION_NUMBER >= 0x02070000
    mbedtls_sha1_finish_ret(&handle_, digest_as_uchar);
#else
    mbedtls_sha1_finish(&handle_, digest_as_uchar);
#endif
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
    mbedtls_sha256_init(&handle_);

#if MBEDTLS_VERSION_NUMBER < 0x03000000 && MBEDTLS_VERSION_NUMBER >= 0x02070000
    mbedtls_sha256_starts_ret(&handle_, 0);
#else
    mbedtls_sha256_starts(&handle_, 0);
#endif
}

void tr_sha256::add(std::span<std::byte const> const data)
{
    if (data.empty()) {
        return;
    }

#if MBEDTLS_VERSION_NUMBER < 0x03000000 && MBEDTLS_VERSION_NUMBER >= 0x02070000
    mbedtls_sha256_update_ret(&handle_, reinterpret_cast<unsigned char const*>(data.data()), data.size());
#else
    mbedtls_sha256_update(&handle_, reinterpret_cast<unsigned char const*>(data.data()), data.size());
#endif
}

tr_sha256_digest_t tr_sha256::finish()
{
    auto digest = tr_sha256_digest_t{};
    auto* const digest_as_uchar = reinterpret_cast<unsigned char*>(std::data(digest));
#if MBEDTLS_VERSION_NUMBER < 0x03000000 && MBEDTLS_VERSION_NUMBER >= 0x02070000
    mbedtls_sha256_finish_ret(&handle_, digest_as_uchar);
#else
    mbedtls_sha256_finish(&handle_, digest_as_uchar);
#endif
    clear();
    return digest;
}

// ---

bool tr_rand_buffer_crypto(std::span<std::byte> buffer)
{
    if (buffer.empty()) {
        return true;
    }

    static auto constexpr ChunkSize = size_t{ MBEDTLS_CTR_DRBG_MAX_REQUEST };
    static_assert(ChunkSize > 0U);

    auto const lock = std::scoped_lock{ rng_mutex_ };

    auto* const rng = get_rng();
    if (rng == nullptr) {
        return false;
    }

    while (!buffer.empty()) {
        auto const chunk_size = std::min(ChunkSize, buffer.size());
        if (mbedtls_ctr_drbg_random(rng, reinterpret_cast<unsigned char*>(buffer.data()), chunk_size) != 0) {
            return false;
        }
        buffer = buffer.subspan(chunk_size);
    }

    return true;
}
