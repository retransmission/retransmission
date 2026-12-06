// This file Copyright © Retransmission authors and contributors.
// This file is licensed under the MIT (SPDX: MIT) license,
// A copy of this license can be found in licenses/ .

#pragma once

#include "GtkCompat.h"
#include "Prefs.h"
#include "Torrent.h"

#include <libtransmission-app/favicon-cache.h>
#include <libtransmission-app/rpc-client.h>
#include <libtransmission-app/session.h>
#include <libtransmission-app/torrent-list.h>

#include <libtransmission/variant.h>

#include <gdkmm/pixbuf.h>
#include <gtkmm/treemodel.h>

#include <giomm/listmodel.h>

#include <glibmm/object.h>
#include <glibmm/refptr.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

class Session
    : public Glib::Object
    , public tr::app::Session
{
public:
    Session(Session&&) = delete;
    Session(Session const&) = delete;
    Session& operator=(Session&&) = delete;
    Session& operator=(Session const&) = delete;

    using Model = IF_GTKMM4(Gio::ListModel, Gtk::TreeModel);

public:
    ~Session() override;

    // A Session whose `start()` connects to the session that prefs name; an embedded one runs in `config_dir`.
    [[nodiscard]] static Glib::RefPtr<Session> create(std::string config_dir, tr::app::Prefs& prefs, tr::app::RpcClient& rpc);

    [[nodiscard]] Glib::RefPtr<Gio::ListModel> get_model() const;
    [[nodiscard]] Glib::RefPtr<Model> get_sorted_model() const;

    [[nodiscard]] size_t get_unpaused_torrent_count() const;

    [[nodiscard]] size_t get_torrent_count() const;

    [[nodiscard]] tr::app::FaviconCache<Glib::RefPtr<Gdk::Pixbuf>>& favicon_cache() const;

    // why a request failed, in words
    [[nodiscard]] static std::string error_text(tr::app::RequestError const& error);

    /******
    *******
    ******/

    // Sets a pref. The session learns of a session pref from Prefs, through the
    // tr::app::Session base, and `shut_down()` saves the prefs file.
    template<typename T>
    void set_pref(tr_quark const key, T const& val)
    {
        prefs_.set(key, val);
    }

    // ---

    [[nodiscard]] sigc::signal<void(tr_quark)>& signal_prefs_changed();
    // the torrents an update changed, by id, and the union of the fields it changed
    [[nodiscard]] sigc::signal<void(tr::app::TorrentList::Ids const&, Torrent::Fields const&)>& signal_torrents_changed();

protected:
    Session(std::string config_dir, tr::app::Prefs& prefs, tr::app::RpcClient& rpc);

private:
    tr::app::Prefs& prefs_;

    class Impl;
    std::unique_ptr<Impl> const impl_;
};
