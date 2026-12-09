// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <glibmm/refptr.h>

namespace tr::app
{
struct Notice;
} // namespace tr::app

class Session;

void gtr_notify_init();

// Shows `notice`. Picking its action runs it on `core`.
void gtr_notify(Glib::RefPtr<Session> const& core, tr::app::Notice const& notice);
