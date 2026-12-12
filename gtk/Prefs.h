// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#pragma once

#include <libtransmission-app/prefs.h> // IWYU pragma: export

#include <libtransmission/converters.h>

#include <glibmm/ustring.h>

#include <string>
#include <string_view>

namespace tr::serializer
{
TR_DECLARE_CONVERTER(Glib::ustring)
} // namespace tr::serializer
