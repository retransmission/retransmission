// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm> // std::max, std::ranges::find
#include <concepts> // std::integral
#include <cstddef> // size_t
#include <cstdint> // int64_t
#include <memory> // std::unique_ptr
#include <optional>
#include <string>
#include <string_view>
#include <tuple> // std::forward_as_tuple
#include <type_traits> // std::is_same_v
#include <utility> // std::in_range, std::pair, std::piecewise_construct
#include <variant>
#include <vector>

#include "libtransmission/error.h"
#include "libtransmission/macros.h"
#include "libtransmission/quark.h"

/**
 * A variant that holds typical benc/json types: bool, int,
 * double, string, vectors of variants, and maps of variants.
 * Useful when serializing / deserializing benc/json data.
 *
 * @see tr_variant_serde
 */
struct tr_variant {
public:
    enum Type : uint8_t {
        NoneIndex,
        NullIndex,
        BoolIndex,
        IntIndex,
        DoubleIndex,
        StringIndex,
        StringViewIndex,
        VectorIndex,
        MapIndex,
    };

    using Vector = std::vector<tr_variant>;

    class Map
    {
    public:
        using Key = tr_quark;

        Map() = default;

        explicit Map(size_t const n_reserve)
        {
            vec_.reserve(n_reserve);
        }

        ~Map() = default;
        Map(Map const&) = delete;
        Map& operator=(Map const&) = delete;
        Map(Map&&) noexcept = default;

        Map& operator=(Map&& that) noexcept
        {
            if (this != &that) {
                // `that` may live inside `vec_`, so detach it before the old `vec_` is destroyed.
                auto tmp = std::move(that);
                vec_.swap(tmp.vec_);
                index_.swap(tmp.index_);
            }
            return *this;
        }

        [[nodiscard]] constexpr auto begin() noexcept
        {
            return std::begin(vec_);
        }

        [[nodiscard]] constexpr auto begin() const noexcept
        {
            return std::cbegin(vec_);
        }

        [[nodiscard]] constexpr auto end() noexcept
        {
            return std::end(vec_);
        }

        [[nodiscard]] constexpr auto end() const noexcept
        {
            return std::cend(vec_);
        }

        [[nodiscard]] auto find(Key const key) noexcept
        {
            if (index_) [[unlikely]] {
                return std::begin(vec_) + static_cast<ptrdiff_t>(find_indexed(key));
            }

            return std::ranges::find(vec_, key, &Entry::first);
        }

        [[nodiscard]] auto find(Key const key) const noexcept
        {
            if (index_) [[unlikely]] {
                return std::cbegin(vec_) + static_cast<ptrdiff_t>(find_indexed(key));
            }

            return std::ranges::find(vec_, key, &Entry::first);
        }

        [[nodiscard]] auto contains(Key const key) const noexcept
        {
            return find(key) != end(); // NOLINT(readability-container-contains)
        }

        [[nodiscard]] constexpr auto size() const noexcept
        {
            return std::size(vec_);
        }

        [[nodiscard]] constexpr auto empty() const noexcept
        {
            return std::empty(vec_);
        }

        void reserve(size_t const new_cap)
        {
            vec_.reserve(std::max(new_cap, size_t{ 16U }));
            if (index_) {
                reserve_indexed(new_cap);
            }
        }

        size_t erase(Key const key)
        {
            if (index_) {
                return erase_indexed(key);
            }

            if (auto const iter = std::ranges::find(vec_, key, &Entry::first); iter != end()) {
                vec_.erase(iter);
                return 1U;
            }

            return 0U;
        }

        bool replace_key(Key const old_key, Key const new_key) noexcept
        {
            if (old_key == new_key) {
                return false;
            }

            if (index_) {
                return replace_key_indexed(old_key, new_key);
            }

            if (std::ranges::find(vec_, new_key, &Entry::first) != end()) {
                return false;
            }

            auto const iter = std::ranges::find(vec_, old_key, &Entry::first);
            if (iter == end()) {
                return false;
            }

            iter->first = new_key;
            return true;
        }

        [[nodiscard]] tr_variant& operator[](Key const key)
        {
            return try_emplace(key).first;
        }

        template<typename... Args>
        std::pair<tr_variant&, bool> try_emplace(Key const key, Args&&... args)
        {
            if (!index_) [[likely]] {
                if (auto const iter = std::ranges::find(vec_, key, &Entry::first); iter != end()) {
                    return { iter->second, false };
                }
                if (size() < SmallMapThreshold) [[likely]] {
                    auto& entry = vec_.emplace_back(
                        std::piecewise_construct,
                        std::forward_as_tuple(key),
                        std::forward_as_tuple(std::forward<Args>(args)...));
                    return { entry.second, true };
                }
            }

            return try_emplace_slow(key, std::forward<Args>(args)...);
        }

        template<typename Val>
        std::pair<tr_variant&, bool> insert_or_assign(Key const key, Val&& val)
        {
            auto res = try_emplace(key, std::forward<Val>(val));
            if (!res.second) {
                res.first = std::forward<Val>(val);
            }
            return res;
        }

        // --- custom functions

        template<typename Val>
        [[nodiscard]] auto* find_if(Key const key) noexcept
        {
            auto const iter = find(key);
            return iter != end() ? iter->second.get_if<Val>() : nullptr;
        }

        template<typename Val>
        [[nodiscard]] auto const* find_if(Key const key) const noexcept
        {
            return const_cast<Map*>(this)->find_if<Val>(key);
        }

        template<typename Val>
        [[nodiscard]] std::optional<Val> value_if(Key const key) const noexcept
        {
            if (auto const it = find(key); it != end()) {
                return it->second.value_if<Val>();
            }

            return std::nullopt;
        }

        // adds the entries of `that` whose keys aren't in this map
        Map& merge(Map const& that);
        Map& merge(Map&& that);
        [[nodiscard]] Map clone() const;

    private:
        // Maps keep `index_` null until growing past this size.
        static auto constexpr SmallMapThreshold = size_t{ 96U };

        struct Index;
        struct IndexDeleter {
            void operator()(Index* index) const noexcept;
        };
        using IndexPtr = std::unique_ptr<Index, IndexDeleter>;
        static_assert(sizeof(IndexPtr) == sizeof(Index*));

        struct PreparedInsert {
            // Existing `vec_` index when `found` is true; empty `index_` bucket when `found` is false.
            size_t index;
            bool found;
        };

        using Entry = std::pair<Key, tr_variant>;
        using EntryVector = std::vector<Entry>;

        template<typename... Args>
        std::pair<tr_variant&, bool> try_emplace_slow(Key const key, Args&&... args)
        {
            auto const [index, found] = prepare_slow_insert(key);
            if (found) {
                return { vec_[index].second, false };
            }

            auto& entry = vec_.emplace_back(
                std::piecewise_construct,
                std::forward_as_tuple(key),
                std::forward_as_tuple(std::forward<Args>(args)...));
            commit_indexed_insert(index);
            return { entry.second, true };
        }

        void reserve_indexed(size_t new_cap);
        [[nodiscard]] size_t find_indexed(Key key) const noexcept;
        [[nodiscard]] PreparedInsert prepare_slow_insert(Key key);
        void commit_indexed_insert(size_t bucket) noexcept;
        size_t erase_indexed(Key key);
        bool replace_key_indexed(Key old_key, Key new_key) noexcept;

        EntryVector vec_;
        IndexPtr index_;
    };

    constexpr tr_variant() noexcept = default;
    ~tr_variant() = default;
    tr_variant(tr_variant&& that) noexcept = default;
    tr_variant& operator=(tr_variant&& that) noexcept = default;

    // Copying a variant is potentially expensive, so copy assignment
    // and copy construct are deleted here to prevent accidental copies.
    // Use clone() instead.
    tr_variant(tr_variant const&) = delete;
    tr_variant& operator=(tr_variant const&) = delete;

    template<typename Val>
    tr_variant(Val&& value) // NOLINT(bugprone-forwarding-reference-overload, misc-explicit-constructor)
    {
        *this = std::forward<Val>(value);
    }

    [[nodiscard]] static auto make_map(size_t const n_reserve = 0U)
    {
        auto ret = tr_variant{};
        ret.val_.emplace<Map>(n_reserve);
        return ret;
    }

    [[nodiscard]] static auto make_vector(size_t const n_reserve = 0U)
    {
        auto ret = tr_variant{};
        ret.val_.emplace<Vector>().reserve(n_reserve);
        return ret;
    }

    [[nodiscard]] static auto make_raw(void const* value, size_t n_bytes)
    {
        return tr_variant{ std::string_view{ static_cast<char const*>(value), n_bytes } };
    }

    template<typename CharSpan>
    [[nodiscard]] static auto make_raw(CharSpan const& value)
    {
        static_assert(sizeof(typename CharSpan::value_type) == 1U);
        return make_raw(std::data(value), std::size(value));
    }

    [[nodiscard]] static tr_variant unmanaged_string(std::string_view val TR_LIFETIMEBOUND)
    {
        auto ret = tr_variant{};
        ret.val_.emplace<std::string_view>(val);
        return ret;
    }

    [[nodiscard]] static tr_variant unmanaged_string(tr_quark const key)
    {
        return unmanaged_string(tr_quark_get_string_view(key));
    }

    template<typename Val>
    tr_variant& operator=(Val value)
    {
        if constexpr (std::is_same_v<Val, std::string_view>) {
            // Note: std::string_view assignment takes ownership by copying.
            // Use unmanaged_string() if you want the variant to hold a shallow copy.
            // Copy before replacing `val_`: `value` may point into it.
            val_ = std::string{ value };
        } else if constexpr (std::is_same_v<Val, char const*> || std::is_same_v<Val, char*>) {
            val_ = std::string{ value != nullptr ? value : "" };
        }
        // note: std::is_integral_v<bool> is true, so this check
        // must come first to prevent bools from being stored as ints
        else if constexpr (std::is_same_v<Val, bool>) {
            val_.emplace<bool>(value);
        } else if constexpr (std::is_integral_v<Val> || std::is_enum_v<Val>) {
            val_ = static_cast<int64_t>(value);
        } else {
            val_ = std::move(value);
        }
        return *this;
    }

    [[nodiscard]] constexpr auto index() const noexcept
    {
        return val_.index();
    }

    [[nodiscard]] constexpr auto has_value() const noexcept
    {
        return index() != NoneIndex;
    }

    template<typename Val>
    [[nodiscard]] constexpr auto* get_if() noexcept
    {
        static_assert(
            !std::is_same_v<std::remove_cvref_t<Val>, std::string> &&
                !std::is_same_v<std::remove_cvref_t<Val>, std::string_view>,
            "not supported -- use value_if<std::string_view>() instead.");
        return std::get_if<Val>(&val_);
    }

    template<typename Val>
    [[nodiscard]] constexpr auto const* get_if() const noexcept
    {
        return const_cast<tr_variant*>(this)->get_if<Val>();
    }

    template<typename Val>
    [[nodiscard]] constexpr std::optional<Val> value_if() const noexcept
    {
        if constexpr (std::is_same_v<Val, std::string_view>) {
            switch (index()) {
            case StringIndex:
                return *std::get_if<std::string>(&val_);

            case StringViewIndex:
                return *std::get_if<std::string_view>(&val_);

            default:
                break;
            }
        } else if constexpr (std::is_same_v<Val, bool>) {
            // checked before std::integral<Val>, which is also true for bool
            switch (index()) {
            case BoolIndex:
                return *get_if<bool>();

            case IntIndex:
                if (auto const val = *get_if<int64_t>(); val == 0 || val == 1) {
                    return val != 0;
                }
                break;

            case StringIndex:
            case StringViewIndex:
                if (auto const val = value_if<std::string_view>(); val == "true") {
                    return true;
                } else if (val == "false") {
                    return false;
                }
                break;

            default:
                break;
            }
        } else if constexpr (std::is_same_v<Val, int64_t>) {
            switch (index()) {
            case IntIndex:
                return *get_if<int64_t>();

            case BoolIndex:
                return *get_if<bool>() ? 1 : 0;

            default:
                break;
            }
        } else if constexpr (std::integral<Val>) {
            if (auto const val = value_if<int64_t>(); val && std::in_range<Val>(*val)) {
                return static_cast<Val>(*val);
            }
        } else if constexpr (std::is_same_v<Val, double>) {
            switch (index()) {
            case DoubleIndex:
                return *get_if<double>();

            case IntIndex:
                return static_cast<double>(*get_if<int64_t>());

            case StringIndex:
            case StringViewIndex:
                if (auto const sv = value_if<std::string_view>()) {
                    return parse_double(*sv);
                }
                break;

            default:
                break;
            }
        } else {
            if (auto const* const val = get_if<Val>()) {
                return *val;
            }
        }

        return {};
    }

    template<typename Val>
    [[nodiscard]] constexpr bool holds_alternative() const noexcept
    {
        if constexpr (std::is_same_v<Val, std::string_view>) {
            return std::holds_alternative<std::string>(val_) || std::holds_alternative<std::string_view>(val_);
        } else {
            return std::holds_alternative<Val>(val_);
        }
    }

    void clear()
    {
        val_.emplace<std::monostate>();
    }

    template<typename Visitor>
    [[nodiscard]] constexpr decltype(auto) visit(Visitor&& visitor)
    {
        return std::visit(std::forward<Visitor>(visitor), val_);
    }

    template<typename Visitor>
    [[nodiscard]] constexpr decltype(auto) visit(Visitor&& visitor) const
    {
        return std::visit(std::forward<Visitor>(visitor), val_);
    }

    // Returns a new copy of `this`.
    // Any unmanaged strings in `this` are copied so the new variant owns its copy.
    [[nodiscard]] tr_variant clone() const;

private:
    // out of line to keep utils.h out of this header
    [[nodiscard]] static std::optional<double> parse_double(std::string_view str) noexcept;

    std::variant<std::monostate, std::nullptr_t, bool, int64_t, double, std::string, std::string_view, Vector, Map> val_;
};

/**
 * Helper class for serializing and deserializing benc/json data.
 *
 * @see tr_variant
 */
class tr_variant_serde
{
public:
    [[nodiscard]] static tr_variant_serde benc() noexcept
    {
        return tr_variant_serde{ Type::Benc };
    }

    [[nodiscard]] static tr_variant_serde json() noexcept
    {
        return tr_variant_serde{ Type::Json };
    }

    // Serialize data as compactly as possible, e.g.
    // omit pretty-printing JSON whitespace
    constexpr tr_variant_serde& compact() noexcept
    {
        compact_ = true;
        return *this;
    }

    // When set, assumes that the `input` passed to parse() is valid
    // for the lifespan of the variant and we can use string_views of
    // `input` instead of cloning new strings.
    // Only the benc parser can do this; the JSON parser always copies
    // because it unescapes strings into a scratch buffer.
    constexpr tr_variant_serde& inplace() noexcept
    {
        parse_inplace_ = true;
        return *this;
    }

    // ---

    [[nodiscard]] std::optional<tr_variant> parse(std::string_view input);

    template<typename CharSpan>
    [[nodiscard]] std::optional<tr_variant> parse(CharSpan const& input)
    {
        return parse(std::string_view{ std::data(input), std::size(input) });
    }

    [[nodiscard]] std::optional<tr_variant> parse_file(std::string_view filename);

    // like parse_file(), but quiet if `filename` can't be looked up
    [[nodiscard]] std::optional<tr_variant> parse_file_optional(std::string_view filename);

    [[nodiscard]] constexpr char const* end() const noexcept
    {
        return end_;
    }

    // ---

    [[nodiscard]] std::string to_string(tr_variant const& var) const;

    bool to_file(tr_variant const& var, std::string_view filename);

    // ---

    // Tracks errors when parsing / saving
    tr_error error_;

private:
    enum class Type : uint8_t { Benc, Json };

    explicit tr_variant_serde(Type type)
        : type_{ type }
    {
    }

    [[nodiscard]] std::optional<tr_variant> read_and_parse(std::string_view filename, bool optional);
    [[nodiscard]] std::optional<tr_variant> parse_json(std::string_view input);
    [[nodiscard]] std::optional<tr_variant> parse_benc(std::string_view input);

    [[nodiscard]] std::string to_json_string(tr_variant const& var) const;
    [[nodiscard]] static std::string to_benc_string(tr_variant const& var);

    Type type_;

    bool compact_ = false;

    bool parse_inplace_ = false;

    // This is set to the first unparsed character after `parse()`.
    char const* end_ = nullptr;
};

namespace tr
{
using Settings = tr_variant::Map;

namespace settings
{
[[nodiscard]] Settings load(std::string_view filename);
bool save(std::string_view filename, Settings const& settings);
} // namespace settings
} // namespace tr
