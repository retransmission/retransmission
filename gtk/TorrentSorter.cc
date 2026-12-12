// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "TorrentSorter.h"

#include "SorterBase.hh"

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/torrent-sort.h>

#include <compare>

TorrentSorter::TorrentSorter(tr::app::Prefs const& prefs)
    : Glib::ObjectBase(typeid(TorrentSorter))
    , sorter_{ prefs }
{
    changed_connection_ = sorter_.changed.connect_scoped([this](tr::app::TorrentSorter::Change const change) {
        changed(change == tr::app::TorrentSorter::Change::Inverted ? Change::INVERTED : Change::DIFFERENT);
    });
}

int TorrentSorter::compare(Torrent const& lhs, Torrent const& rhs) const
{
    auto const val = sorter_.compare(lhs.get_shared(), rhs.get_shared(), [&lhs, &rhs] {
        return lhs.get_name_collate_key() <=> rhs.get_name_collate_key();
    });

    // SorterBase wants exactly -1, 0 or 1
    return static_cast<int>(val > 0) - static_cast<int>(val < 0);
}

void TorrentSorter::update(Torrent::Fields const& fields)
{
    if ((fields & sorter_.fields()).any()) {
        changed(Change::DIFFERENT);
    }
}

Glib::RefPtr<TorrentSorter> TorrentSorter::create(tr::app::Prefs const& prefs)
{
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    return Glib::make_refptr_for_instance(new TorrentSorter(prefs));
}
