// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <gtest/gtest.h>

#include <libtransmission/quark.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent-icon.h"
#include "libtransmission-app/torrent.h"

#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using tr::app::Torrent;
using tr::app::TorrentIconFields;

namespace
{

class AppTorrentIconTest : public TransmissionTest
{
protected:
    tr::app::Prefs prefs_;
};

} // namespace

TEST_F(AppTorrentIconTest, showsAMagnetUntilTheMetadataArrives)
{
    auto tor = Torrent{ prefs_, 1 };
    tor.update(make_row(1, kv(TR_KEY_metadata_percent_complete, 0.5)));
    EXPECT_TRUE(shows_magnet_icon(tor));

    auto const changed = tor.update(make_row(1, kv(TR_KEY_metadata_percent_complete, 1.0)));
    EXPECT_EQ(0U, tor.file_count()); // as from a session older than 4.0
    EXPECT_FALSE(shows_magnet_icon(tor));
    EXPECT_TRUE((changed & TorrentIconFields).any());
}
