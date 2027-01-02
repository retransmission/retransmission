// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <string_view>

[[noreturn]] void tr_assert_report(std::string_view file, long line, std::string_view message);

#if !defined(NDEBUG) || defined(TR_FORCE_ASSERTIONS)

#define TR_ASSERT(x) ((x) ? (void)0 : tr_assert_report(__FILE__, __LINE__, #x))
#define TR_ASSERT_MSG(x, message) ((x) ? (void)0 : tr_assert_report(__FILE__, __LINE__, message))

#define TR_ENABLE_ASSERTS

#else

#define TR_ASSERT(x) ((void)0)
#define TR_ASSERT_MSG(x, ...) ((void)0)

#undef TR_ENABLE_ASSERTS

#endif
