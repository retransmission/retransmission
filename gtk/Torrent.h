// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "GtkCompat.h"
#include "IconCache.h"

#include <libtransmission-app/torrent-icon.h>
#include <libtransmission-app/torrent-status.h> // tr::app::RowLook
#include <libtransmission-app/torrent.h>

#include <libtransmission/types.h>

#include <gtkmm/treemodelcolumn.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <glibmm/extraclassinit.h>
#endif
#include <glibmm/object.h>
#include <glibmm/refptr.h>
#include <glibmm/ustring.h>

#if !GTKMM_CHECK_VERSION(4, 0, 0)
#include <sigc++/signal.h>
#endif

#include <memory>
#include <string>
#include <vector>

// one row of the session's `tr::app::TorrentList`, as a GLib object for the torrent views
class Torrent
#if GTKMM_CHECK_VERSION(4, 0, 0)
    : public Glib::ExtraClassInit
    , public Glib::Object
#else
    : public Glib::Object
#endif
{
public:
    class Columns : public Gtk::TreeModelColumnRecord
    {
    public:
        Columns();

        Gtk::TreeModelColumn<Torrent*> self;
    };

    using Fields = tr::app::TorrentFieldSet;

    // the field behind `get_name()` and `get_name_collate_key()`
    static constexpr auto NameFields = tr::app::Torrent::fields<TR_KEY_name>();

    // the fields a row reads, full or compact
    static constexpr auto RowFields = NameFields |
        tr::app::TorrentIconFields |
        tr::app::CompactLineFields |
        tr::app::ProgressLineFields |
        tr::app::StatusLineFields |
        tr::app::RowToneFields |
        tr::app::RowBarFields |
        tr::app::RowDimmedFields |
        tr::app::RowErrorFields;

    [[nodiscard]] tr::app::Torrent const& get_shared() const noexcept;

    [[nodiscard]] tr_torrent_id_t get_id() const noexcept;
    [[nodiscard]] Glib::ustring get_name() const;
    // the lowercase name's collation key: two keys compare as `std::string`s
    // the way their names compare as `Glib::ustring`s, without collating again
    [[nodiscard]] std::string const& get_name_collate_key() const noexcept;

    [[nodiscard]] Glib::RefPtr<TorrentIconType> get_icon() const;
    [[nodiscard]] Glib::ustring get_percent_done_text() const;
    [[nodiscard]] Glib::ustring get_short_status_text() const;
    [[nodiscard]] Glib::ustring get_long_progress_text() const;
    [[nodiscard]] Glib::ustring get_long_status_text() const;
#if GTKMM_CHECK_VERSION(4, 0, 0)
    [[nodiscard]] float get_percent_done_fraction() const;
    [[nodiscard]] bool get_sensitive() const;
    [[nodiscard]] std::vector<Glib::ustring> get_css_classes() const;
#else
    [[nodiscard]] sigc::signal<void()>& signal_changed() noexcept;
#endif

    // Notifies the views of the properties that `fields`, the shared torrent's changed fields, affect.
    void update(Fields const& fields);

    // Keeps a copy of the shared torrent, which its list is about to destroy,
    // so a view still holding this object reads the last values.
    void detach();

    // `torrent` must outlive the object, or be detached from it first.
    [[nodiscard]] static Glib::RefPtr<Torrent> create(tr::app::Torrent const& torrent);

    [[nodiscard]] static Columns const& get_columns();

    struct ToneNames {
        Glib::ustring css_class; // `tr-transfer-<word>`
        Glib::ustring color; // `tr_transfer_<word>_color`
    };

    [[nodiscard]] static ToneNames const& get_tone_names(tr::app::RowLook::Tone tone);

    [[nodiscard]] static Glib::ustring get_status_text(tr::app::TorrentStatus const& status);

private:
    explicit Torrent(tr::app::Torrent const& torrent);

    class Impl;
    std::unique_ptr<Impl> const impl_;
};
