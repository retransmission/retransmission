// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <libtransmission/types.h>

#include <gtkmm/builder.h>
#include <gtkmm/dialog.h>
#include <gtkmm/window.h>

#include <glibmm/refptr.h>

#include <memory>
#include <vector>

namespace tr::app
{
class Prefs;
class Session;
} // namespace tr::app

class TorrentListModel;

class DetailsDialog : public Gtk::Dialog
{
public:
    DetailsDialog(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Gtk::Window& parent,
        tr::app::Session& core,
        TorrentListModel& model,
        tr::app::Prefs& prefs);
    DetailsDialog(DetailsDialog&&) = delete;
    DetailsDialog(DetailsDialog const&) = delete;
    DetailsDialog& operator=(DetailsDialog&&) = delete;
    DetailsDialog& operator=(DetailsDialog const&) = delete;
    ~DetailsDialog() override;

    [[nodiscard]] static std::unique_ptr<DetailsDialog> create(
        Gtk::Window& parent,
        tr::app::Session& core,
        TorrentListModel& model,
        tr::app::Prefs& prefs);

    void set_torrents(std::vector<tr_torrent_id_t> const& torrent_ids);

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
