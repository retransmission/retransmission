// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint> // int64_t, uint32_t, uint64_t
#include <cstdio> // stderr
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <fmt/format.h>

#include <small/set.hpp>
#include <small/vector.hpp>

#include "libtransmission/crypto-utils.h" // tr_sha1_from_string()
#include "libtransmission/digest.h" // tr_sha1_digest_t, tr_sha1_string
#include "libtransmission/log.h" // for tr_log_level
#include "libtransmission/macros.h"
#include "libtransmission/peer-mgr.h" // tr_pex
#include "libtransmission/converters.h"
#include "libtransmission/session-settings.h" // Converter<small::max_size_vector<...>>
#include "libtransmission/shared-string.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/utils.h" // for tr_strv_strip(), tr_strlower()
#include "libtransmission/variant.h"
#include "libtransmission/types.h"

using namespace std::literals;

namespace tr::serializer
{
namespace detail
{
void warn_unexpected_coercion(std::string_view const target_category, std::string_view const source_type)
{
    fmt::print(
        stderr,
        "[" TR_PROJ_APPNAME
        "] serializer: coerced a '{:s}' value into a '{:s}' during (de)serialization; "
        "this is not an expected benc/json conversion and may indicate a type-mismatch bug\n",
        source_type,
        target_category);
}

std::string_view variant_type_name(size_t const index) noexcept
{
    switch (index) {
    case tr_variant::NoneIndex:
        return "empty";
    case tr_variant::NullIndex:
        return "null";
    case tr_variant::BoolIndex:
        return "bool";
    case tr_variant::IntIndex:
        return "int";
    case tr_variant::DoubleIndex:
        return "double";
    case tr_variant::StringIndex:
    case tr_variant::StringViewIndex:
        return "string";
    case tr_variant::VectorIndex:
        return "list";
    case tr_variant::MapIndex:
        return "map";
    default:
        return "unknown";
    }
}
} // namespace detail

namespace
{
template<typename T, size_t N>
using LookupTable = std::array<std::pair<std::string_view, T>, N>;

// NOLINTBEGIN(modernize-avoid-c-arrays)
template<typename T, size_t N>
consteval LookupTable<std::remove_cv_t<T>, N> to_lookup(std::pair<std::string_view, T> (&&a)[N])
{
    return std::to_array(std::move(a));
}
// NOLINTEND(modernize-avoid-c-arrays)

template<typename T, size_t N>
[[nodiscard]] tr_variant from_enum_or_integral_with_lookup(LookupTable<T, N> const& rows, T const src)
{
    static_assert(std::is_enum_v<T> || std::is_integral_v<T>);

    for (auto const& [key, value] : rows) {
        if (value == src) {
            return tr_variant::unmanaged_string(key);
        }
    }

    return static_cast<int64_t>(src);
}

template<typename T, size_t N>
[[nodiscard]] bool to_enum_or_integral_with_lookup(LookupTable<T, N> const& rows, tr_variant const& src, T* tgt)
{
    static_assert(std::is_enum_v<T> || std::is_integral_v<T>);

    if (tgt == nullptr) {
        return false;
    }

    if (auto const val = src.value_if<std::string_view>()) {
        auto const needle = tr_strlower(tr_strv_strip(*val));

        for (auto const& [key, value] : rows) {
            if (key == needle) {
                *tgt = value;
                return true;
            }
        }
    }

    if (auto const val = src.value_if<int64_t>()) {
        for (auto const& [key, value] : rows) {
            if (static_cast<int64_t>(value) == *val) {
                *tgt = value;
                return true;
            }
        }
    }

    return false;
}

// ---

[[nodiscard]] bool to_bool(tr_variant const& src, bool* tgt)
{
    if (auto val = src.value_if<bool>()) {
        *tgt = *val;
        return true;
    }

    return false;
}

[[nodiscard]] tr_variant from_bool(bool const& val)
{
    return val;
}

// ---

[[nodiscard]] bool to_double(tr_variant const& src, double* tgt)
{
    if (auto val = src.value_if<double>()) {
        *tgt = *val;
        return true;
    }

    return false;
}

[[nodiscard]] tr_variant from_double(double const& val)
{
    return val;
}

// ---

// (Integer Converter<T> specializations are inline in serializer.h.)

// ---

auto constexpr EncryptionKeys = to_lookup<tr_encryption_mode>({
    { "required", TR_ENCRYPTION_REQUIRED },
    { "preferred", TR_ENCRYPTION_PREFERRED },
    { "allowed", TR_CLEAR_PREFERRED },
});

[[nodiscard]] bool to_encryption_mode(tr_variant const& src, tr_encryption_mode* tgt)
{
    return to_enum_or_integral_with_lookup(EncryptionKeys, src, tgt);
}

[[nodiscard]] tr_variant from_encryption_mode(tr_encryption_mode const& val)
{
    return from_enum_or_integral_with_lookup(EncryptionKeys, val);
}

// ---

auto constexpr LogKeys = to_lookup<tr_log_level>({
    { "critical", TR_LOG_CRITICAL },
    { "debug", TR_LOG_DEBUG },
    { "error", TR_LOG_ERROR },
    { "info", TR_LOG_INFO },
    { "off", TR_LOG_OFF },
    { "trace", TR_LOG_TRACE },
    { "warn", TR_LOG_WARN },
});

[[nodiscard]] bool to_log_level(tr_variant const& src, tr_log_level* tgt)
{
    return to_enum_or_integral_with_lookup(LogKeys, src, tgt);
}

[[nodiscard]] tr_variant from_log_level(tr_log_level const& val)
{
    return static_cast<int64_t>(val);
}

// ---

[[nodiscard]] bool to_mode_t(tr_variant const& src, tr_mode_t* tgt)
{
    if (auto const val = src.value_if<std::string_view>()) {
        if (auto const mode = tr_num_parse<uint32_t>(*val, nullptr, 8); mode) {
            *tgt = static_cast<tr_mode_t>(*mode);
            return true;
        }
    }

    if (auto const val = src.value_if<tr_mode_t::value_type>()) {
        *tgt = tr_mode_t{ *val };
        return true;
    }

    return false;
}

[[nodiscard]] tr_variant from_mode_t(tr_mode_t const& val)
{
    return fmt::format("{:#03o}", val);
}

// ---

[[nodiscard]] bool to_sched_day(tr_variant const& src, tr_sched_day* tgt)
{
    if (auto const val = src.value_if<int64_t>()) {
        switch (*val) {
        case TR_SCHED_SUN:
            *tgt = TR_SCHED_SUN;
            return true;

        case TR_SCHED_MON:
            *tgt = TR_SCHED_MON;
            return true;

        case TR_SCHED_TUES:
            *tgt = TR_SCHED_TUES;
            return true;

        case TR_SCHED_WED:
            *tgt = TR_SCHED_WED;
            return true;

        case TR_SCHED_THURS:
            *tgt = TR_SCHED_THURS;
            return true;

        case TR_SCHED_FRI:
            *tgt = TR_SCHED_FRI;
            return true;

        case TR_SCHED_SAT:
            *tgt = TR_SCHED_SAT;
            return true;

        case TR_SCHED_WEEKDAY:
            *tgt = TR_SCHED_WEEKDAY;
            return true;

        case TR_SCHED_WEEKEND:
            *tgt = TR_SCHED_WEEKEND;
            return true;

        case TR_SCHED_ALL:
            *tgt = TR_SCHED_ALL;
            return true;

        default:
            tr_logAddWarn(fmt::format("Invalid tr_sched_days value {val}", fmt::arg("val", *val)));
            break;
        }
    }

    return false;
}

[[nodiscard]] tr_variant from_sched_day(tr_sched_day const& val)
{
    return val;
}

// ---

[[nodiscard]] bool to_msec(tr_variant const& src, std::chrono::milliseconds* tgt)
{
    if (auto val = src.value_if<int64_t>()) {
        *tgt = std::chrono::milliseconds(*val);
        return true;
    }

    return false;
}

[[nodiscard]] tr_variant from_msec(std::chrono::milliseconds const& src)
{
    return src.count();
}

// ---

[[nodiscard]] bool to_port(tr_variant const& src, tr_port* tgt)
{
    if (auto const val = src.value_if<uint16_t>()) {
        *tgt = tr_port::from_host(*val);
        return true;
    }

    return false;
}

[[nodiscard]] tr_variant from_port(tr_port const& val)
{
    return val.host();
}

// ---

auto constexpr PreallocationKeys = to_lookup<tr_file_preallocation>({
    { "off", tr_file_preallocation::None },
    { "none", tr_file_preallocation::None },
    { "fast", tr_file_preallocation::Fast },
    { "sparse", tr_file_preallocation::Fast },
    { "full", tr_file_preallocation::Full },
});

[[nodiscard]] bool to_preallocation_mode(tr_variant const& src, tr_file_preallocation* tgt)
{
    return to_enum_or_integral_with_lookup(PreallocationKeys, src, tgt);
}

[[nodiscard]] tr_variant from_preallocation_mode(tr_file_preallocation const& val)
{
    return static_cast<int64_t>(val);
}

// ---

auto constexpr PreferredTransportKeys = to_lookup<tr_transport_protocol>({
    { "utp", tr_transport_protocol::UTP },
    { "tcp", tr_transport_protocol::TCP },
});
static_assert(PreferredTransportKeys.size() == TransportProtocolCount);

[[nodiscard]] bool to_preferred_transport(
    tr_variant const& src,
    small::max_size_vector<tr_transport_protocol, TransportProtocolCount>* tgt)
{
    static auto constexpr LoadSingle = [](tr_variant const& var) -> std::optional<tr_transport_protocol> {
        auto tmp = tr_transport_protocol{};
        return to_enum_or_integral_with_lookup(PreferredTransportKeys, var, &tmp) ? std::make_optional(tmp) : std::nullopt;
    };

    if (auto* const l = src.get_if<tr_variant::Vector>(); l != nullptr) {
        auto tmp = small::max_size_unordered_set<tr_transport_protocol, TransportProtocolCount>{};
        tmp.reserve(tmp.max_size());

        for (size_t i = 0, n = std::min(std::size(*l), tmp.max_size()); i < n; ++i) {
            auto const value = LoadSingle((*l)[i]);
            if (!value || !tmp.insert(*value).second) {
                return false;
            }
        }

        // N.B. As of small 0.2.2, small::max_size_unordered_set preserves insertion order,
        // so we can directly copy the elements
        tgt->assign(std::begin(tmp), std::end(tmp));
        return true;
    }

    auto const preferred = LoadSingle(src);
    if (!preferred) {
        return false;
    }

    tgt->assign(1U, *preferred);
    return true;
}

[[nodiscard]] tr_variant from_preferred_transport(
    small::max_size_vector<tr_transport_protocol, TransportProtocolCount> const& val)
{
    static auto constexpr SaveSingle = [](tr_transport_protocol const ele) -> tr_variant {
        return from_enum_or_integral_with_lookup(PreferredTransportKeys, ele);
    };

    auto ret = tr_variant::Vector{};
    ret.reserve(std::size(val));
    for (auto const ele : val) {
        ret.emplace_back(SaveSingle(ele));
    }

    return ret;
}

// ---

[[nodiscard]] bool to_string(tr_variant const& src, std::string* tgt)
{
    if (auto const val = src.value_if<std::string_view>()) {
        *tgt = std::string{ *val };
        return true;
    }

    return false;
}

[[nodiscard]] tr_variant from_string(std::string const& val)
{
    return val;
}

// ---

// RFCs 2474, 3246, 4594 & 8622
// Service class names are defined in RFC 4594, RFC 5865, and RFC 8622.
// Not all platforms have these IPTOS_ definitions, so hardcode them here
auto constexpr DiffServKeys = to_lookup<int>({
    { "cs0", 0x00 }, // IPTOS_CLASS_CS0
    { "le", 0x04 },
    { "cs1", 0x20 }, // IPTOS_CLASS_CS1
    { "af11", 0x28 }, // IPTOS_DSCP_AF11
    { "af12", 0x30 }, // IPTOS_DSCP_AF12
    { "af13", 0x38 }, // IPTOS_DSCP_AF13
    { "cs2", 0x40 }, // IPTOS_CLASS_CS2
    { "af21", 0x48 }, // IPTOS_DSCP_AF21
    { "af22", 0x50 }, // IPTOS_DSCP_AF22
    { "af23", 0x58 }, // IPTOS_DSCP_AF23
    { "cs3", 0x60 }, // IPTOS_CLASS_CS3
    { "af31", 0x68 }, // IPTOS_DSCP_AF31
    { "af32", 0x70 }, // IPTOS_DSCP_AF32
    { "af33", 0x78 }, // IPTOS_DSCP_AF33
    { "cs4", 0x80 }, // IPTOS_CLASS_CS4
    { "af41", 0x88 }, // IPTOS_DSCP_AF41
    { "af42", 0x90 }, // IPTOS_DSCP_AF42
    { "af43", 0x98 }, // IPTOS_DSCP_AF43
    { "cs5", 0xa0 }, // IPTOS_CLASS_CS5
    { "ef", 0xb8 }, // IPTOS_DSCP_EF
    { "cs6", 0xc0 }, // IPTOS_CLASS_CS6
    { "cs7", 0xe0 }, // IPTOS_CLASS_CS7

    // <netinet/ip.h> lists these TOS names as deprecated,
    // but keep them defined here for backward compatibility
    { "routine", 0x00 }, // IPTOS_PREC_ROUTINE
    { "lowcost", 0x02 }, // IPTOS_LOWCOST
    { "mincost", 0x02 }, // IPTOS_MINCOST
    { "reliable", 0x04 }, // IPTOS_RELIABILITY
    { "throughput", 0x08 }, // IPTOS_THROUGHPUT
    { "lowdelay", 0x10 }, // IPTOS_LOWDELAY
});

[[nodiscard]] bool to_diffserv_t(tr_variant const& src, tr_diffserv_t* tgt)
{
    auto tmp = int{};
    if (!to_enum_or_integral_with_lookup(DiffServKeys, src, &tmp)) {
        return false;
    }

    *tgt = tr_diffserv_t{ tmp };
    return true;
}

[[nodiscard]] tr_variant from_diffserv_t(tr_diffserv_t const& val)
{
    return from_enum_or_integral_with_lookup(DiffServKeys, static_cast<int>(val));
}

// ---

auto constexpr VerifyModeKeys = to_lookup<tr_verify_added_mode>({
    { "fast", TR_VERIFY_ADDED_FAST },
    { "full", TR_VERIFY_ADDED_FULL },
});

[[nodiscard]] bool to_verify_added_mode(tr_variant const& src, tr_verify_added_mode* tgt)
{
    return to_enum_or_integral_with_lookup(VerifyModeKeys, src, tgt);
}

[[nodiscard]] tr_variant from_verify_added_mode(tr_verify_added_mode const& val)
{
    return from_enum_or_integral_with_lookup(VerifyModeKeys, val);
}

// ---

[[nodiscard]] bool to_pex(tr_variant const& src, tr_pex* tgt)
{
    auto* const map = src.get_if<tr_variant::Map>();
    if (map == nullptr) {
        return false;
    }

    auto const sockaddr = map->value_if<std::string_view>(TR_KEY_socket_address);
    if (!sockaddr) {
        return false;
    }

    auto pex = tr_pex{};
    auto* const compact = reinterpret_cast<std::byte const*>(std::data(*sockaddr));
    switch (std::size(*sockaddr)) {
    case tr_socket_address::CompactSockAddrBytes[TR_AF_INET]:
        pex.socket_address = tr_socket_address::from_compact_ipv4(compact).first;
        break;

    case tr_socket_address::CompactSockAddrBytes[TR_AF_INET6]:
        pex.socket_address = tr_socket_address::from_compact_ipv6(compact).first;
        break;

    default:
        return false;
    }

    pex.flags = map->value_if<uint8_t>(TR_KEY_flags).value_or(0U);

    *tgt = std::move(pex);
    return true;
}

[[nodiscard]] tr_variant from_pex(tr_pex const& val)
{
    auto pex = tr_variant::Map{ 2U };

    auto buf = std::array<char, tr_socket_address::CompactSockAddrMaxBytes>{};
    auto* const buf_data = std::data(buf);
    auto* const begin = reinterpret_cast<std::byte*>(buf_data);
    auto const* const end = val.to_compact(begin);

    pex.try_emplace(TR_KEY_socket_address, std::string_view{ buf_data, static_cast<size_t>(end - begin) });
    pex.try_emplace(TR_KEY_flags, val.flags);

    return pex;
}

// ---

// An integer-backed enum whose values are contiguous in [Min..Max].
template<typename Enum, Enum Min, Enum Max>
[[nodiscard]] bool to_enum(tr_variant const& src, Enum* tgt)
{
    if (auto const val = src.value_if<int64_t>();
        val && *val >= static_cast<int64_t>(Min) && *val <= static_cast<int64_t>(Max)) {
        *tgt = static_cast<Enum>(*val);
        return true;
    }

    return false;
}

// Any kind that fits the type: a newer session may send one this build doesn't name.
[[nodiscard]] bool to_stat_error(tr_variant const& src, tr_stat::Error* tgt)
{
    if (auto const val = src.value_if<std::underlying_type_t<tr_stat::Error>>()) {
        *tgt = static_cast<tr_stat::Error>(*val);
        return true;
    }

    return false;
}

template<typename Enum>
[[nodiscard]] tr_variant from_enum(Enum const& src)
{
    return static_cast<int64_t>(src);
}

// ---

[[nodiscard]] bool to_sha1_digest(tr_variant const& src, tr_sha1_digest_t* tgt)
{
    if (auto const val = src.value_if<std::string_view>()) {
        if (auto const digest = tr_sha1_from_string(*val)) {
            *tgt = *digest;
            return true;
        }
    }

    return false;
}

[[nodiscard]] tr_variant from_sha1_digest(tr_sha1_digest_t const& src)
{
    return tr_sha1_string{ src }.sv();
}

// ---

[[nodiscard]] bool to_shared_string(tr_variant const& src, tr::shared_string* tgt)
{
    if (auto const val = src.value_if<std::string_view>()) {
        *tgt = *val;
        return true;
    }

    return false;
}

[[nodiscard]] tr_variant from_shared_string(tr::shared_string const& src)
{
    return src.sv();
}

// ---

[[nodiscard]] bool to_ratio(tr_variant const& src, tr::Values::Ratio* tgt)
{
    if (auto const val = src.value_if<double>()) {
        *tgt = tr::Values::Ratio::from_double(*val);
        return true;
    }

    return false;
}

[[nodiscard]] tr_variant from_ratio(tr::Values::Ratio const& src)
{
    return src.quotient().value_or(src.is_infinite() ? tr::Values::Ratio::WireInfinite : tr::Values::Ratio::WireNone);
}

} // unnamed namespace

// ---
// `Converter<T>` out-of-line definitions for libtransmission's built-in
// types. Each one is a thin forwarder to the matching helper in the
// unnamed namespace above. Adding a new type is just three lines here
// plus three in `serializer.h`.

// NOLINTBEGIN(bugprone-macro-parentheses)
#define TR_DEFINE_CONVERTER(T, to_fn, from_fn) \
    tr_variant Converter<T>::to_variant(T const& src) \
    { \
        return from_fn(src); \
    } \
    bool Converter<T>::to_value(tr_variant const& src, T* tgt) \
    { \
        return to_fn(src, tgt); \
    }
// NOLINTEND(bugprone-macro-parentheses)

TR_DEFINE_CONVERTER(bool, to_bool, from_bool)
TR_DEFINE_CONVERTER(double, to_double, from_double)
TR_DEFINE_CONVERTER(std::string, to_string, from_string)
TR_DEFINE_CONVERTER(std::chrono::milliseconds, to_msec, from_msec)
TR_DEFINE_CONVERTER(tr::shared_string, to_shared_string, from_shared_string)
TR_DEFINE_CONVERTER(tr::Values::Ratio, to_ratio, from_ratio)
TR_DEFINE_CONVERTER(tr_diffserv_t, to_diffserv_t, from_diffserv_t)
TR_DEFINE_CONVERTER(tr_encryption_mode, to_encryption_mode, from_encryption_mode)
TR_DEFINE_CONVERTER(tr_file_preallocation, to_preallocation_mode, from_preallocation_mode)
TR_DEFINE_CONVERTER(tr_idlelimit, (to_enum<tr_idlelimit, TR_IDLELIMIT_GLOBAL, TR_IDLELIMIT_UNLIMITED>), from_enum)
TR_DEFINE_CONVERTER(tr_log_level, to_log_level, from_log_level)
TR_DEFINE_CONVERTER(tr_mode_t, to_mode_t, from_mode_t)
TR_DEFINE_CONVERTER(tr_pex, to_pex, from_pex)
TR_DEFINE_CONVERTER(tr_port, to_port, from_port)
TR_DEFINE_CONVERTER(tr_priority_t, (to_enum<tr_priority_t, TR_PRI_LOW, TR_PRI_HIGH>), from_enum)
TR_DEFINE_CONVERTER(tr_ratiolimit, (to_enum<tr_ratiolimit, TR_RATIOLIMIT_GLOBAL, TR_RATIOLIMIT_UNLIMITED>), from_enum)
TR_DEFINE_CONVERTER(tr_sched_day, to_sched_day, from_sched_day)
TR_DEFINE_CONVERTER(tr_sha1_digest_t, to_sha1_digest, from_sha1_digest)
TR_DEFINE_CONVERTER(tr_stat::Error, to_stat_error, from_enum)
TR_DEFINE_CONVERTER(tr_torrent_activity, (to_enum<tr_torrent_activity, TR_STATUS_STOPPED, TR_STATUS_SEED>), from_enum)
TR_DEFINE_CONVERTER(tr_tracker_state, (to_enum<tr_tracker_state, TR_TRACKER_INACTIVE, TR_TRACKER_ACTIVE>), from_enum)
TR_DEFINE_CONVERTER(tr_verify_added_mode, to_verify_added_mode, from_verify_added_mode)

// `small::max_size_vector<tr_transport_protocol, ...>` Converter is declared
// in `session-settings.h`, where the type itself is used.
TR_DEFINE_CONVERTER(PreferredTransports, to_preferred_transport, from_preferred_transport)

#undef TR_DEFINE_CONVERTER

} // namespace tr::serializer
