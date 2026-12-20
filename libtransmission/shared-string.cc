// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm> // std::max()
#include <array>
#include <atomic>
#include <bit> // std::bit_ceil(), std::countr_zero(), std::has_single_bit()
#include <compare>
#include <cstddef> // size_t
#include <cstdint> // uint64_t
#include <mutex>
#include <new> // std::bad_alloc, placement new, ::operator new()
#include <string_view>
#include <utility> // std::exchange(), std::swap()
#include <vector>

#include "libtransmission/shared-string.h"
#include "libtransmission/siphash.h"

namespace tr::detail
{

/**
 * One pooled string, its cached pool hash, its bucket link, and its refcount.
 *
 * The characters sit right after this header in the same heap block —
 * create() over-allocates to make room — and `next` threads the node
 * directly into its shard's bucket chain, so a pooled string costs a
 * single allocation. Storing `hash` on the node lets remove_ref() locate
 * the owning shard and bucket without hashing the text.
 */
struct string_pool_node {
    [[nodiscard]] static string_pool_node* create(std::string_view const key, uint64_t const hash_in)
    {
        // The plain ::operator new() / ::operator delete() pair used here and
        // in destroy() is only correct up to this alignment; anything stricter
        // needs the std::align_val_t overloads.
        static_assert(alignof(string_pool_node) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);

        return new (::operator new(sizeof(string_pool_node) + std::size(key) + 1U)) string_pool_node{ key, hash_in };
    }

    static void destroy(string_pool_node* const node) noexcept
    {
        node->~string_pool_node();
        ::operator delete(node);
    }

    [[nodiscard]] std::string_view sv() const noexcept
    {
        return { c_str(), size_ };
    }

    [[nodiscard]] char const* c_str() const noexcept
    {
        return reinterpret_cast<char const*>(this + 1);
    }

    uint64_t const hash;
    std::atomic<size_t> refcount = 1U;
    string_pool_node* next = nullptr; // guarded by the owning shard's mutex

private:
    string_pool_node(std::string_view const key, uint64_t const hash_in)
        : hash{ hash_in }
        , size_{ std::size(key) }
    {
        auto* const chars = reinterpret_cast<char*>(this + 1);
        key.copy(chars, size_);
        chars[size_] = '\0'; // so c_str() can return the buffer as-is
    }

    // Private so a stray `delete`, which would not know about the
    // trailing characters, cannot compile; destroy() is the only
    // teardown path.
    ~string_pool_node() = default;

    size_t const size_;
};

} // namespace tr::detail

namespace
{

using Node = tr::detail::string_pool_node;

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignment specifier
#endif

// Aligned to 128 bytes (one cache line on Apple Silicon, two 64-byte lines
// covering an x86 spatial-prefetcher pair) so shards do not false-share.
struct alignas(128) pool_shard {
    static auto constexpr MinBuckets = size_t{ 32U };
    static_assert(MinBuckets >= 8U && std::has_single_bit(MinBuckets));

    std::mutex mutex;
    std::vector<Node*> buckets;
    size_t size = 0U;

    [[nodiscard]] Node*& bucket_head(uint64_t const hash) noexcept
    {
        return buckets[static_cast<size_t>(hash) & (std::size(buckets) - 1U)];
    }

    [[nodiscard]] std::vector<Node*> rehash(size_t const new_bucket_count)
    {
        auto old_buckets = std::exchange(buckets, std::vector<Node*>(new_bucket_count));
        for (auto* node : old_buckets) {
            while (node != nullptr) {
                auto* const next = node->next;
                node->next = std::exchange(bucket_head(node->hash), node);
                node = next;
            }
        }
        return old_buckets;
    }

    [[nodiscard]] std::vector<Node*> grow_if_needed()
    {
        auto const bucket_count = std::size(buckets);
        if (size < bucket_count) {
            return {};
        }

        return rehash(bucket_count == 0U ? MinBuckets : bucket_count * 2U);
    }

    [[nodiscard]] std::vector<Node*> shrink_if_sparse() noexcept
    {
        auto const bucket_count = std::size(buckets);
        if (bucket_count <= MinBuckets || size >= bucket_count / 8U) {
            return {};
        }

        try {
            return rehash(std::max(MinBuckets, std::bit_ceil(size * 2U)));
        } catch (std::bad_alloc const&) {
            return {};
        }
    }
};

/**
 * The strings shared by every tr::shared_string in the process.
 *
 * The pool's own reference to a string is weak: the string is destroyed
 * and its entry unlinked once the last shared_string naming it is gone.
 * That is the difference from a tr_quark, which lives as long as the
 * process does.
 *
 * Copying and destroying a shared_string is lock-free; interning a
 * string, and dropping the last reference to one, lock that key's shard.
 */
struct string_pool {
    static auto constexpr NumShards = size_t{ 64U };
    static_assert(NumShards > 1U && std::has_single_bit(NumShards));
    // High bits pick the shard so the low bits remain independent for bucket indexing.
    static auto constexpr ShardShift = 64U - static_cast<unsigned>(std::countr_zero(NumShards));

    std::array<pool_shard, NumShards> shards;
    tr::siphash_key const seed = tr::make_siphash_key();

    [[nodiscard]] uint64_t hash(std::string_view const key) const noexcept
    {
        return tr::siphash24(key, seed);
    }

    [[nodiscard]] pool_shard& shard_for(uint64_t const h) noexcept
    {
        return shards[static_cast<size_t>(h >> ShardShift)];
    }

    [[nodiscard]] static string_pool& instance()
    {
        // Leaked on purpose: a shared_string destroyed during static
        // destruction must not reach a pool that has already been torn down.
        static auto* const pool = new string_pool{};
        return *pool;
    }
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

// Interns `key` and returns its node, with one reference held.
[[nodiscard]] Node* acquire_node(std::string_view const key)
{
    auto& pool = string_pool::instance();
    uint64_t const hash = pool.hash(key);
    auto& shard = pool.shard_for(hash);
    auto retired_buckets = std::vector<Node*>{};
    auto const lock = std::scoped_lock{ shard.mutex };

    if (!std::empty(shard.buckets)) {
        for (auto** link = &shard.bucket_head(hash); *link != nullptr; link = &(*link)->next) {
            auto* const node = *link;
            if (node->hash != hash || node->sv() != key) {
                continue;
            }

            if (node->refcount.fetch_add(1U, std::memory_order_acquire) != 0U) {
                return node;
            }

            // A zero count means the remove_ref() call that zeroed it owns the
            // node: it destroys the node once it has taken this lock to unlink
            // it, and never reads the count again, so the stray increment above
            // is harmless. Unlink the node now so a fresh one can take the key.
            *link = node->next;
            --shard.size;
            break;
        }
    }

    retired_buckets = shard.grow_if_needed();
    auto* const node = Node::create(key, hash);
    auto& head = shard.bucket_head(hash);
    node->next = head;
    head = node;
    ++shard.size;
    return node;
}

void add_ref(Node* const node) noexcept
{
    if (node != nullptr) {
        node->refcount.fetch_add(1U, std::memory_order_relaxed);
    }
}

// Taking the lock below can throw if the mutex is broken, but this runs
// from ~shared_string(), which must not propagate; terminating is the
// correct behavior here.
// NOLINTNEXTLINE(bugprone-exception-escape)
void evict_node(Node* const node) noexcept
{
    // The count hit zero, and acquire_node() never hands out a node whose
    // count was zero, so this call owns the node. acquire_node() may have
    // already unlinked it and pooled an equal replacement, though, so
    // unlink only the entry that still points at this node.
    auto& pool = string_pool::instance();
    auto& shard = pool.shard_for(node->hash);
    auto retired_buckets = std::vector<Node*>{};
    {
        auto const lock = std::scoped_lock{ shard.mutex };
        for (auto** link = &shard.bucket_head(node->hash); *link != nullptr; link = &(*link)->next) {
            if (*link == node) {
                *link = node->next;
                --shard.size;
                retired_buckets = shard.shrink_if_sparse();
                break;
            }
        }
    }

    Node::destroy(node);
}

void remove_ref(Node* const node) noexcept
{
    if (node != nullptr && node->refcount.fetch_sub(1U, std::memory_order_acq_rel) == 1U) [[unlikely]] {
        evict_node(node);
    }
}

} // namespace

namespace tr
{

static_assert(sizeof(shared_string) == sizeof(void*));

shared_string::shared_string(std::string_view const sv)
{
    if (!std::empty(sv)) {
        node_ = acquire_node(sv);
    }
}

shared_string::shared_string(char const* const c_str)
    : shared_string{ std::string_view{ c_str != nullptr ? c_str : "" } }
{
}

shared_string::shared_string(shared_string const& that) noexcept
    : node_{ that.node_ }
{
    add_ref(node_);
}

shared_string::shared_string(shared_string&& that) noexcept
    : node_{ std::exchange(that.node_, nullptr) }
{
}

// `that` holds the new node before the old one is released, so assigning
// a view of this string's own text stays valid throughout, and
// self-assignment needs no special case.
shared_string& shared_string::operator=(shared_string that) noexcept
{
    std::swap(node_, that.node_);
    return *this;
}

shared_string::~shared_string()
{
    remove_ref(node_);
}

shared_string& shared_string::operator=(std::string_view const sv)
{
    return *this = shared_string{ sv };
}

shared_string& shared_string::operator=(char const* const c_str)
{
    return *this = shared_string{ c_str };
}

void shared_string::clear() noexcept
{
    remove_ref(node_);
    node_ = nullptr;
}

std::string_view shared_string::sv() const noexcept
{
    return node_ != nullptr ? node_->sv() : std::string_view{};
}

char const* shared_string::c_str() const noexcept
{
    return node_ != nullptr ? node_->c_str() : "";
}

bool shared_string::empty() const noexcept
{
    return node_ == nullptr;
}

bool shared_string::operator==(shared_string const& that) const noexcept
{
    return node_ == that.node_;
}

std::strong_ordering shared_string::operator<=>(shared_string const& that) const noexcept
{
    return sv() <=> that.sv();
}

bool shared_string::operator==(std::string_view const that) const noexcept
{
    return sv() == that;
}

size_t shared_string::pool_size()
{
    size_t total = 0U;
    for (auto& shard : string_pool::instance().shards) {
        auto const lock = std::scoped_lock{ shard.mutex };
        total += shard.size;
    }
    return total;
}

size_t detail::string_pool_bucket_count()
{
    size_t total = 0U;
    for (auto& shard : string_pool::instance().shards) {
        auto const lock = std::scoped_lock{ shard.mutex };
        total += std::size(shard.buckets);
    }
    return total;
}

} // namespace tr
