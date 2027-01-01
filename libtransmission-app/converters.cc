// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <utility>

#include "libtransmission/values.h"
#include "libtransmission/variant.h"

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/converters.h"

namespace tr::app::detail
{
namespace
{
template<typename T, size_t N>
using LookupTable = std::array<std::pair<std::string_view, T>, N>;

// NOLINTBEGIN(modernize-avoid-c-arrays)
template<typename T, size_t N>
[[nodiscard]] consteval LookupTable<std::remove_cv_t<T>, N> to_lookup(std::pair<std::string_view, T> (&&a)[N])
{
    return std::to_array(std::move(a));
}
// NOLINTEND(modernize-avoid-c-arrays)

auto constexpr ShowKeys = to_lookup<ShowMode>({
    { "show_active", ShowMode::ShowActive },
    { "show_all", ShowMode::ShowAll },
    { "show_downloading", ShowMode::ShowDownloading },
    { "show_error", ShowMode::ShowError },
    { "show_finished", ShowMode::ShowFinished },
    { "show_paused", ShowMode::ShowPaused },
    { "show_seeding", ShowMode::ShowSeeding },
    { "show_verifying", ShowMode::ShowVerifying },
});
static_assert(ShowKeys.size() == ShowModeCount);

auto constexpr SortKeys = to_lookup<SortMode>({
    { "sort_by_activity", SortMode::SortByActivity },
    { "sort_by_age", SortMode::SortByAge },
    { "sort_by_eta", SortMode::SortByEta },
    { "sort_by_id", SortMode::SortById },
    { "sort_by_name", SortMode::SortByName },
    { "sort_by_progress", SortMode::SortByProgress },
    { "sort_by_queue", SortMode::SortByQueue },
    { "sort_by_ratio", SortMode::SortByRatio },
    { "sort_by_size", SortMode::SortBySize },
    { "sort_by_state", SortMode::SortByState },
});
static_assert(SortKeys.size() == SortModeCount);

auto constexpr StatsKeys = to_lookup<StatsMode>({
    { "session_ratio", StatsMode::SessionRatio },
    { "session_transfer", StatsMode::SessionTransfer },
    { "total_ratio", StatsMode::TotalRatio },
    { "total_transfer", StatsMode::TotalTransfer },
});
static_assert(StatsKeys.size() == StatsModeCount);

template<typename T, size_t N>
[[nodiscard]] bool to_mode(LookupTable<T, N> const& keys, tr_variant const& src, T* const tgt)
{
    if (auto const str = src.value_if<std::string_view>()) {
        for (auto const& [key, val] : keys) {
            if (str == key) {
                *tgt = val;
                return true;
            }
        }
    }

    return false;
}

template<typename T, size_t N>
[[nodiscard]] tr_variant from_mode(LookupTable<T, N> const& keys, T const src, T const fallback)
{
    auto name = std::string_view{};
    for (auto const& [key, val] : keys) {
        if (val == src) {
            return tr_variant::unmanaged_string(key);
        }
        if (val == fallback) {
            name = key;
        }
    }

    return tr_variant::unmanaged_string(name);
}

template<typename T>
[[nodiscard]] bool to_quantity(tr_variant const& src, T* const tgt, typename T::Units const base_unit)
{
    if (auto const val = src.value_if<uint64_t>()) {
        *tgt = T{ *val, base_unit };
        return true;
    }

    return false;
}

} // unnamed namespace

} // namespace tr::app::detail

namespace tr::serializer
{
namespace ad = tr::app::detail;

// NOLINTBEGIN(bugprone-macro-parentheses)
#define TR_DEFINE_MODE_CONVERTER(T, Keys, Fallback) \
    tr_variant Converter<T>::to_variant(T const& src) \
    { \
        return ad::from_mode(ad::Keys, src, Fallback); \
    } \
    bool Converter<T>::to_value(tr_variant const& src, T* const tgt) \
    { \
        return ad::to_mode(ad::Keys, src, tgt); \
    }

#define TR_DEFINE_QUANTITY_CONVERTER(T, BaseUnit) \
    tr_variant Converter<T>::to_variant(T const& src) \
    { \
        return src.base_quantity(); \
    } \
    bool Converter<T>::to_value(tr_variant const& src, T* const tgt) \
    { \
        return ad::to_quantity(src, tgt, T::Units::BaseUnit); \
    }
// NOLINTEND(bugprone-macro-parentheses)

TR_DEFINE_MODE_CONVERTER(tr::app::ShowMode, ShowKeys, tr::app::DefaultShowMode)
TR_DEFINE_MODE_CONVERTER(tr::app::SortMode, SortKeys, tr::app::DefaultSortMode)
TR_DEFINE_MODE_CONVERTER(tr::app::StatsMode, StatsKeys, tr::app::DefaultStatsMode)
TR_DEFINE_QUANTITY_CONVERTER(tr::Values::Storage, Bytes)
TR_DEFINE_QUANTITY_CONVERTER(tr::Values::Speed, Byps)

#undef TR_DEFINE_MODE_CONVERTER
#undef TR_DEFINE_QUANTITY_CONVERTER

} // namespace tr::serializer
