// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonRandom.h>

#include "libtransmission/crypto-utils.h"
#include "libtransmission/types.h"

// --- sha1

tr_sha1::tr_sha1()
{
    clear();
}

tr_sha1::~tr_sha1()
{
}

void tr_sha1::clear()
{
    CC_SHA1_Init(&handle_);
}

void tr_sha1::add(std::span<std::byte const> const data)
{
    if (data.empty()) {
        return;
    }

    CC_SHA1_Update(&handle_, data.data(), data.size());
}

tr_sha1_digest_t tr_sha1::finish()
{
    auto digest = tr_sha1_digest_t{};
    CC_SHA1_Final(reinterpret_cast<unsigned char*>(std::data(digest)), &handle_);
    clear();
    return digest;
}

// --- sha256

tr_sha256::tr_sha256()
{
    clear();
}

tr_sha256::~tr_sha256()
{
}

void tr_sha256::clear()
{
    CC_SHA256_Init(&handle_);
}

void tr_sha256::add(std::span<std::byte const> const data)
{
    if (data.empty()) {
        return;
    }

    CC_SHA256_Update(&handle_, data.data(), data.size());
}

tr_sha256_digest_t tr_sha256::finish()
{
    auto digest = tr_sha256_digest_t{};
    CC_SHA256_Final(reinterpret_cast<unsigned char*>(std::data(digest)), &handle_);
    clear();
    return digest;
}

// ---

bool tr_rand_buffer_crypto(std::span<std::byte> const buffer)
{
    if (buffer.empty()) {
        return true;
    }

    return CCRandomGenerateBytes(buffer.data(), buffer.size()) == kCCSuccess;
}
