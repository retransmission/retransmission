// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <functional>
#include <string>
#include <string_view>

struct tr_error;

namespace tr::app
{

// returns false when the trash can refuses, with the reason in `why`
using TrashFunc = std::function<bool(std::string_view path, std::string& why)>;

// Deletes `path` when the trash can refuses; fits tr_sessionInit()'s remove func.
// A refused folder is deleted whole, without following symlinks, so tr_torrent_files::remove()'s
// bottom-up pass finds it empty: one trash try and one warning per refused folder.
// A failed delete goes into `error`, or into the log when `error` is null.
[[nodiscard]] bool trash_or_remove(std::string_view path, tr_error* error, TrashFunc const& trash);

} // namespace tr::app
