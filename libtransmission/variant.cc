// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <bit> // std::bit_ceil, std::has_single_bit
#include <cerrno> // EILSEQ
#include <cstddef> // ptrdiff_t, size_t
#include <cstdint> // uint64_t
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/api-compat.h"
#include "libtransmission/error.h"
#include "libtransmission/file-utils.h"
#include "libtransmission/log.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/utils.h"
#include "libtransmission/variant.h"

// Open-addressed side table mapping key hashes to `vec_` positions.
// Stores only positions, so keys live in one place (`vec_`).
struct tr_variant::Map::Index {
    static auto constexpr Empty = std::numeric_limits<size_t>::max();
    static auto constexpr MinBuckets = size_t{ 256U };
    static auto constexpr ShrinkThreshold = SmallMapThreshold / 2U;
    static_assert(MinBuckets >= std::bit_ceil((SmallMapThreshold + 1U) * 2U));

    struct BucketLookup {
        size_t bucket;
        bool found;
    };

    std::vector<size_t> slots;

    [[nodiscard]] static constexpr size_t buckets_for(size_t const count) noexcept
    {
        return count <= MinBuckets / 2U ? MinBuckets : std::bit_ceil(count * 2U);
    }

    [[nodiscard]] static uint64_t hash(Key const& key) noexcept
    {
        return key.pool_hash();
    }

    [[nodiscard]] static uint64_t hash(std::string_view const key) noexcept
    {
        return Key::pool_hash(key);
    }

    [[nodiscard]] constexpr size_t mask() const noexcept
    {
        return std::size(slots) - 1U;
    }

    [[nodiscard]] constexpr size_t max_load() const noexcept
    {
        return std::size(slots) / 2U;
    }

    [[nodiscard]] size_t find_empty_bucket(uint64_t const key_hash) const noexcept
    {
        auto const m = mask();
        auto bucket = static_cast<size_t>(key_hash) & m;
        while (slots[bucket] != Empty) {
            bucket = (bucket + 1U) & m;
        }
        return bucket;
    }

    void rehash(EntryVector const& vec, size_t const bucket_count)
    {
        TR_ASSERT(std::has_single_bit(bucket_count));
        TR_ASSERT(std::size(vec) <= bucket_count / 2U);

        slots = std::vector<size_t>(bucket_count, Empty);
        for (size_t pos = 0U, n = std::size(vec); pos < n; ++pos) {
            slots[find_empty_bucket(hash(vec[pos].first))] = pos;
        }
    }

    template<typename LookupKey>
    [[nodiscard]] BucketLookup find_bucket(EntryVector const& vec, LookupKey const& key, uint64_t const key_hash) const noexcept
    {
        auto const m = mask();
        auto bucket = static_cast<size_t>(key_hash) & m;
        for (;;) {
            auto const pos = slots[bucket];
            if (pos == Empty) {
                return { .bucket = bucket, .found = false };
            }
            if (vec[pos].first == key) {
                return { .bucket = bucket, .found = true };
            }
            bucket = (bucket + 1U) & m;
        }
    }

    template<typename LookupKey>
    [[nodiscard]] BucketLookup find_bucket(EntryVector const& vec, LookupKey const& key) const noexcept
    {
        return find_bucket(vec, key, hash(key));
    }

    template<typename LookupKey>
    [[nodiscard]] size_t find_pos(EntryVector const& vec, LookupKey const& key) const noexcept
    {
        auto const [bucket, found] = find_bucket(vec, key);
        return found ? slots[bucket] : std::size(vec);
    }

    // Backward-shift deletion: moves displaced slots back into the hole, so lookups need no tombstones.
    void erase_bucket(EntryVector const& vec, size_t hole) noexcept
    {
        auto const m = mask();
        auto cur = (hole + 1U) & m;
        while (slots[cur] != Empty) {
            auto const ideal = static_cast<size_t>(hash(vec[slots[cur]].first)) & m;
            if (((hole - ideal) & m) < ((cur - ideal) & m)) {
                slots[hole] = slots[cur];
                hole = cur;
            }
            cur = (cur + 1U) & m;
        }
        slots[hole] = Empty;
    }

    [[nodiscard]] static IndexPtr build(EntryVector const& vec, size_t const min_entries)
    {
        auto index = IndexPtr{ new Index{} };
        index->rehash(vec, buckets_for(min_entries));
        return index;
    }

    [[nodiscard]] IndexPtr clone() const
    {
        return IndexPtr{ new Index{ *this } };
    }
};

void tr_variant::Map::IndexDeleter::operator()(Index* const index) const noexcept
{
    delete index;
}

void tr_variant::Map::reserve_indexed(size_t const new_cap)
{
    if (auto const wanted = Index::buckets_for(new_cap); wanted > std::size(index_->slots)) {
        index_->rehash(vec_, wanted);
    }
}

size_t tr_variant::Map::find_indexed(Key const& key) const noexcept
{
    return index_->find_pos(vec_, key);
}

size_t tr_variant::Map::find_indexed(std::string_view const key) const noexcept
{
    return index_->find_pos(vec_, key);
}

tr_variant::Map::PreparedInsert tr_variant::Map::prepare_slow_insert(Key const& key)
{
    static_assert(std::is_nothrow_move_constructible_v<Entry>);

    if (index_) {
        auto const key_hash = Index::hash(key);
        auto [bucket, found] = index_->find_bucket(vec_, key, key_hash);
        if (found) {
            return { .index = index_->slots[bucket], .found = true };
        }

        if (std::size(vec_) >= index_->max_load()) {
            index_->rehash(vec_, std::size(index_->slots) * 2U);
            bucket = index_->find_empty_bucket(key_hash);
        }

        return { .index = bucket, .found = false };
    }

    TR_ASSERT(find_linear(vec_, key) == std::end(vec_));
    index_ = Index::build(vec_, std::size(vec_) + 1U);
    return { .index = index_->find_empty_bucket(Index::hash(key)), .found = false };
}

void tr_variant::Map::commit_indexed_insert(size_t const bucket) noexcept
{
    index_->slots[bucket] = std::size(vec_) - 1U;
}

size_t tr_variant::Map::erase_indexed(Key const& key)
{
    auto const [bucket, found] = index_->find_bucket(vec_, key);
    if (!found) {
        return 0U;
    }

    auto const erased_pos = index_->slots[bucket];

    if (std::size(vec_) - 1U <= Index::ShrinkThreshold) {
        index_.reset();
    } else {
        index_->erase_bucket(vec_, bucket);
        for (auto& slot : index_->slots) {
            if (slot > erased_pos && slot != Index::Empty) {
                --slot;
            }
        }
    }

    vec_.erase(std::begin(vec_) + static_cast<ptrdiff_t>(erased_pos));
    return 1U;
}

bool tr_variant::Map::replace_key_indexed(Key const& old_key, Key const& new_key) noexcept
{
    auto const new_hash = Index::hash(new_key);
    if (index_->find_bucket(vec_, new_key, new_hash).found) {
        return false;
    }

    auto const [old_bucket, found] = index_->find_bucket(vec_, old_key);
    if (!found) {
        return false;
    }

    auto const pos = index_->slots[old_bucket];
    index_->erase_bucket(vec_, old_bucket);
    vec_[pos].first = new_key;
    index_->slots[index_->find_empty_bucket(new_hash)] = pos;
    return true;
}

std::optional<double> tr_variant::parse_double(std::string_view const str) noexcept
{
    return tr_num_parse<double>(str);
}

// ---

tr_variant tr_variant::clone() const
{
    return visit([](auto const& val) -> tr_variant {
        using ValueType = std::remove_cvref_t<decltype(val)>;

        if constexpr (std::is_same_v<ValueType, Vector>) {
            auto vec = Vector{};
            vec.reserve(std::size(val));
            for (auto const& child : val) {
                vec.emplace_back(child.clone());
            }
            return vec;
        } else if constexpr (std::is_same_v<ValueType, Map>) {
            return val.clone();
        } else {
            // operator=() copies a std::string_view into an owned std::string
            return val;
        }
    });
}

tr_variant::Map tr_variant::Map::clone() const
{
    auto ret = Map{ size() };
    for (auto const& [key, child] : vec_) {
        ret.vec_.emplace_back(key, child.clone());
    }
    if (size() > SmallMapThreshold) {
        TR_ASSERT(index_ != nullptr);
        ret.index_ = index_->clone();
    }
    return ret;
}

tr_variant::Map& tr_variant::Map::merge(Map const& that)
{
    if (this == &that || std::empty(that)) {
        return *this;
    }

    if (empty()) {
        *this = that.clone();
        return *this;
    }

    reserve(size() + that.size());
    for (auto const& [key, child] : that) {
        if (!contains(key)) {
            try_emplace(key, child.clone());
        }
    }
    return *this;
}

tr_variant::Map& tr_variant::Map::merge(Map&& that)
{
    if (this == &that || std::empty(that)) {
        return *this;
    }

    auto src = std::move(that);
    if (empty()) {
        *this = std::move(src);
        return *this;
    }

    reserve(size() + src.size());
    for (auto& [key, child] : src) {
        try_emplace(std::move(key), std::move(child));
    }
    return *this;
}

// ---

std::optional<tr_variant> tr_variant_serde::parse(std::string_view input)
{
    error_ = {};
    return type_ == Type::Json ? parse_json(input) : parse_benc(input);
}

std::optional<tr_variant> tr_variant_serde::parse_file(std::string_view const filename)
{
    return read_and_parse(filename, false);
}

std::optional<tr_variant> tr_variant_serde::parse_file_optional(std::string_view const filename)
{
    return read_and_parse(filename, true);
}

std::optional<tr_variant> tr_variant_serde::read_and_parse(std::string_view const filename, bool const optional)
{
    TR_ASSERT_MSG(!parse_inplace_, "inplace() is not supported when parsing files");
    parse_inplace_ = false;
    error_ = {};

    auto buf = std::vector<char>{};
    if (optional ? tr_file_read_optional(filename, buf, &error_) : tr_file_read(filename, buf, &error_)) {
        return parse(buf);
    }

    return {};
}

std::string tr_variant_serde::to_string(tr_variant const& var) const
{
    return type_ == Type::Json ? to_json_string(var) : to_benc_string(var);
}

bool tr_variant_serde::to_file(tr_variant const& var, std::string_view filename)
{
    if (!tr_file_save(filename, to_string(var), &error_)) {
        tr_logAddError(
            fmt::format(
                "Couldn't save '{path}': {error} ({error_code})",
                fmt::arg("path", filename),
                fmt::arg("error", error_.message()),
                fmt::arg("error_code", error_.code())));
        return false;
    }

    return true;
}

namespace tr::settings
{

Settings parse(std::string_view const json, tr_error& error)
{
    auto serde = tr_variant_serde::json();
    auto var = serde.parse(json);
    if (!var) {
        error = std::move(serde.error_);
        return {};
    }

    auto* const settings = var->get_if<tr_variant::Map>();
    if (settings == nullptr) {
        error.set(EILSEQ, "Not a JSON object");
        return {};
    }

    // e.g. a stray '}' ended the object early
    auto const end = static_cast<size_t>(serde.end() - std::data(json));
    if (auto const pos = json.find_first_not_of(" \t\r\n", end); pos != std::string_view::npos) {
        error.set(EILSEQ, fmt::format("Unexpected text at position {:d}", pos));
    }

    tr::api_compat::convert_incoming_data(*settings);
    return std::move(*settings);
}

Settings load(std::string_view const filename)
{
    auto contents = std::vector<char>{};
    if (!tr_file_read_optional(filename, contents)) {
        return {};
    }

    auto error = tr_error{};
    return parse({ std::data(contents), std::size(contents) }, error);
}

bool save(std::string_view filename, Settings const& settings)
{
    auto copy = settings.clone();
    tr::api_compat::convert_outgoing_data(copy);

    return tr_variant_serde::json().to_file(tr_variant{ std::move(copy) }, filename);
}

} // namespace tr::settings
