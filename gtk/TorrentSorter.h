// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "SorterBase.h"
#include "Torrent.h"

#include <libtransmission-app/torrent-sort.h>

#include <glibmm/refptr.h>

#include <sigslot/signal.hpp>

namespace tr::app
{
class Prefs;
} // namespace tr::app

// The main window's order: `tr::app::TorrentSorter`, which reads the
// sort mode and its direction from the prefs.
class TorrentSorter : public SorterBase<Torrent>
{
public:
    // SorterBase<Torrent>
    int compare(Torrent const& lhs, Torrent const& rhs) const override;

    // re-sorts if the changed `fields` can move a torrent
    void update(Torrent::Fields const& fields);

    [[nodiscard]] static Glib::RefPtr<TorrentSorter> create(tr::app::Prefs const& prefs);

private:
    explicit TorrentSorter(tr::app::Prefs const& prefs);

    tr::app::TorrentSorter sorter_;
    sigslot::scoped_connection changed_connection_;
};
