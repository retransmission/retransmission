// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
[[nodiscard]] std::string tr_win32_format_message(uint32_t code);
[[nodiscard]] std::string tr_win32_native_to_utf8(std::wstring_view);
[[nodiscard]] std::wstring tr_win32_utf8_to_native(std::string_view);
#endif

#include "libtransmission/macros.h"

/** @brief Convenience wrapper around `strerorr()` guaranteed to not return nullptr
    @param errnum the error number to describe */
[[nodiscard]] char const* tr_strerror(int errnum);

[[nodiscard]] constexpr bool tr_ascii_isspace(char const ch) noexcept
{
    return ch == ' ' || (ch >= '\t' && ch <= '\r');
}

template <typename T> [[nodiscard]] constexpr std::string tr_strlower(T in)
{
    auto out = std::string{ std::move(in) };
    std::ranges::for_each(out, [](char& ch) { ch = 'A' <= ch && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch; });
    return out;
}

template <typename T> [[nodiscard]] constexpr std::string tr_strupper(T in)
{
    auto out = std::string{ std::move(in) };
    std::ranges::for_each(out, [](char& ch) { ch = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch; });
    return out;
}

/**
 * @brief Shell-style pattern matching for `?`, `\`, `[]`, and `*` characters,
 *        e.g. `tr_wildmat("foo.torrent", "*.torrent")` returns true.
 */
[[nodiscard]] bool tr_wildmat(std::string_view text, std::string_view pattern);

template <typename... Args> constexpr std::string_view tr_strv_sep(std::string_view* sv, Args&&... args)
{
    auto const pos = sv->find_first_of(std::forward<Args>(args)...);
    auto const ret = sv->substr(0, pos);
    sv->remove_prefix(pos != std::string_view::npos ? pos + 1 : std::size(*sv));
    return ret;
}

template <typename... Args> constexpr bool tr_strv_sep(std::string_view* sv, std::string_view* token, Args&&... args)
{
    if (std::empty(*sv)) {
        return false;
    }

    *token = tr_strv_sep(sv, std::forward<Args>(args)...);
    return true;
}

[[nodiscard]] constexpr bool tr_strv_is_empty_or_blank(std::string_view sv) noexcept
{
    return sv.empty() || std::ranges::all_of(sv, tr_ascii_isspace);
}

[[nodiscard]] std::string_view tr_strv_strip(std::string_view str TR_LIFETIMEBOUND);

[[nodiscard]] bool tr_strv_is_valid_utf8(std::string_view sv);
[[nodiscard]] std::string tr_strv_to_utf8_string(std::string_view sv, bool terminating_nul = true);

#ifdef __APPLE__
#ifdef __OBJC__
@class NSString;
[[nodiscard]] std::string tr_strv_to_utf8_string(NSString* str, bool terminating_nul = true);
[[nodiscard]] NSString* tr_strv_to_utf8_nsstring(std::string_view sv);
[[nodiscard]] NSString* tr_strv_to_utf8_nsstring(std::string_view sv, NSString* key, NSString* comment);
#endif
#endif

[[nodiscard]] std::string tr_strv_replace_invalid(std::string_view sv, bool terminating_nul, char32_t replacement = 0xFFFD /*�*/);
