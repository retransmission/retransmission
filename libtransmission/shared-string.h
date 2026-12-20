// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <compare>
#include <cstddef> // size_t
#include <cstdint> // uint64_t
#include <functional> // std::hash
#include <string_view>
#include <utility> // std::exchange(), std::swap()

#include "libtransmission/macros.h"

namespace tr
{

namespace detail
{
struct string_pool_node;

// How many hash buckets the pool has allocated.
// Lets tests check that the pool gives its memory back.
[[nodiscard]] size_t string_pool_bucket_count();
} // namespace detail

/**
 * A reference to a pooled string.
 * Equal strings share a single pooled string,
 * which is freed after the last shared_string sharing it goes away.
 */
// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions): the by-value operator= is both copy and move assignment
class shared_string
{
public:
    shared_string() noexcept = default;
    explicit shared_string(std::string_view sv);
    explicit shared_string(char const* c_str);
    shared_string(shared_string const& that) noexcept;

    shared_string(shared_string&& that) noexcept
        : node_{ std::exchange(that.node_, nullptr) }
    {
    }

    // `that` holds the new node before the old one is released, so assigning
    // a view of this string's own text stays valid throughout, and
    // self-assignment needs no special case.
    shared_string& operator=(shared_string that) noexcept
    {
        std::swap(node_, that.node_);
        return *this;
    }

    shared_string& operator=(char const* c_str);
    shared_string& operator=(std::string_view sv);
    ~shared_string();

    void clear() noexcept;

    [[nodiscard]] bool empty() const noexcept
    {
        return node_ == nullptr;
    }

    [[nodiscard]] char const* c_str() const noexcept TR_LIFETIMEBOUND;
    [[nodiscard]] std::string_view sv() const noexcept TR_LIFETIMEBOUND;

    [[nodiscard]] bool operator==(std::string_view that) const noexcept;

    [[nodiscard]] bool operator==(shared_string const& that) const noexcept
    {
        return node_ == that.node_;
    }
    [[nodiscard]] std::strong_ordering operator<=>(shared_string const& that) const noexcept;

    // The text's hash under the pool's per-process random key.
    // Equal text gives equal hashes from both overloads; the member returns a cached one.
    [[nodiscard]] uint64_t pool_hash() const noexcept;
    [[nodiscard]] static uint64_t pool_hash(std::string_view sv) noexcept;

    // How many distinct strings are currently pooled.
    [[nodiscard]] static size_t pool_size();

private:
    detail::string_pool_node* node_ = nullptr;
};

} // namespace tr

template<>
struct std::hash<tr::shared_string> {
    // Hashes the text, matching std::hash<std::string_view>, so a
    // shared_string and the equal std::string_view agree on their bucket.
    [[nodiscard]] std::size_t operator()(tr::shared_string const& str) const noexcept
    {
        return std::hash<std::string_view>{}(str.sv());
    }
};
