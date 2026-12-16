// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // size_t
#include <cstdint> // uint8_t
#include <iterator> // std::empty()
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <sigslot/signal.hpp>

#include "libtransmission/announce-list.h"
#include "libtransmission/digest.h" // tr_sha1_digest_t
#include "libtransmission/types.h" // tr_torrent_id_t

#include "libtransmission-app/rpc-client.h" // RequestError
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent.h" // TrackerStat

// Every edit sends whole lists as `tracker_list`, each built from the list the torrent last reported.

namespace tr::app
{

class Prefs;
class TorrentDetails;
class TorrentList;

struct TrackerListSet {
    std::vector<tr_torrent_id_t> ids;
    std::string tracker_list; // as `tr_announce_list::to_string()` writes it

    [[nodiscard]] bool operator==(TrackerListSet const&) const = default;
};

struct TrackerEdit {
    std::vector<TrackerListSet> sets; // none when no torrent's list changes
    std::optional<tr_announce_list::ParseError> error; // the text's first bad line; no sets then
};

struct TrackerRef {
    tr_torrent_id_t torrent_id = {};
    std::string announce;
};

// Sessions older than 4.0 report only `tracker_stats()`, and ignore a `tracker_list` set.
// A torrent with no trackers passes on any session: its list is empty either way.
[[nodiscard]] bool can_edit_trackers(Torrent const& torrent);

// Each URL in `text`, as `tr_announce_list::parse()` takes it, gets a tier of its own after the torrent's
// trackers, unless it differs from one of them only in scheme and joins that one's tier.
// A torrent skips a URL it already has. Torrents left with the same list share a set;
// a torrent that gains nothing, or that `!can_edit_trackers()`, gets none.
[[nodiscard]] TrackerEdit plan_tracker_add(std::span<Torrent const* const> torrents, std::string_view text);

// no set when `text` is its list already, or when `!can_edit_trackers(torrent)`
[[nodiscard]] TrackerEdit plan_tracker_replace(Torrent const& torrent, std::string_view text);

// one set per resulting list; skips trackers and torrents that are gone
[[nodiscard]] std::vector<TrackerListSet> plan_tracker_remove(TorrentList const& list, std::span<TrackerRef const> trackers);

struct TrackerActions {
    // the only shown torrent; nullptr if several are shown or it `!can_edit_trackers()`
    Torrent const* edit = nullptr;

    bool add = false; // a shown torrent `can_edit_trackers()`
    bool remove = false; // a selected tracker's torrent `can_edit_trackers()`

    [[nodiscard]] bool operator==(TrackerActions const&) const noexcept = default;
};

// `selected` trackers whose torrent isn't in `shown` are skipped.
// Every button waits for `pending`, since each edit starts from the list the pending one changes.
[[nodiscard]] TrackerActions tracker_actions(
    std::span<Torrent const* const> shown,
    std::span<TrackerRef const> selected,
    bool pending);

class TrackerEditor
{
public:
    explicit TrackerEditor(Session& session);
    ~TrackerEditor() = default;
    TrackerEditor(TrackerEditor&&) = delete;
    TrackerEditor(TrackerEditor const&) = delete;
    TrackerEditor& operator=(TrackerEditor&&) = delete;
    TrackerEditor& operator=(TrackerEditor const&) = delete;

    // Sends `sets`. Returns false, and fires nothing, if there was nothing to send.
    bool send(std::span<TrackerListSet const> sets);

    [[nodiscard]] constexpr bool pending() const noexcept
    {
        return !std::empty(pending_);
    }

    // Once every sent set is answered: the first failure, if any; or none when `Session::stopped`
    // ends a pending edit, since the edit was for the stopped session's torrents. By then
    // `Session::torrents()` holds what the successful sets changed. A slot may destroy this object.
    sigslot::signal<std::optional<RequestError> const&> done;

private:
    void on_set_done(Session::Tag tag, Session::SetResult const& result);

    Session& session_;
    std::vector<Session::Tag> pending_;
    std::optional<RequestError> error_;
    sigslot::scoped_connection set_done_connection_;
    sigslot::scoped_connection stopped_connection_;
};

// Add takes new URLs for its torrents; Edit takes one torrent's whole list.
// Names torrents by info hash: after a renumbering, an id may name another torrent.
class TrackerTextForm
{
public:
    enum class Mode : uint8_t {
        Add,
        Edit,
    };

    enum class Submitted : uint8_t {
        Sent, // `done()` fires once the session answers
        NothingNew, // Add: each torrent has each URL already
        Unchanged, // Edit: the text is the torrent's list already
        // The list holds none of the form's torrents, e.g. while it is fetched anew after a
        // renumbering, so the dialog keeps the text for another try.
        NotListed,
    };

    TrackerTextForm(Session& session, Mode mode, std::span<Torrent const* const> torrents);
    ~TrackerTextForm() = default;
    TrackerTextForm(TrackerTextForm&&) = delete;
    TrackerTextForm(TrackerTextForm const&) = delete;
    TrackerTextForm& operator=(TrackerTextForm&&) = delete;
    TrackerTextForm& operator=(TrackerTextForm const&) = delete;

    // a bad line sends nothing, and is returned for the dialog to show
    [[nodiscard]] std::variant<Submitted, tr_announce_list::ParseError> submit(std::string_view text);

    // `TrackerEditor::done` for what `submit()` sent. A slot may destroy this object.
    [[nodiscard]] constexpr auto& done() noexcept
    {
        return editor_.done;
    }

private:
    Session& session_;
    Mode const mode_;
    std::vector<tr_sha1_digest_t> hashes_;
    TrackerEditor editor_;
};

struct TrackerRow {
    tr_torrent_id_t torrent_id = {};
    TrackerStat tracker;
};

// A view names rows by their index in `rows()`, and follows changes through the row signals.
class TrackerRows
{
public:
    // the rows hold backup trackers while `prefs` hold `show_backup_trackers`
    TrackerRows(Session& session, TorrentDetails const& details, Prefs const& prefs);
    ~TrackerRows() = default;
    TrackerRows(TrackerRows&&) = delete;
    TrackerRows(TrackerRows const&) = delete;
    TrackerRows& operator=(TrackerRows&&) = delete;
    TrackerRows& operator=(TrackerRows const&) = delete;

    // each row that stays fires `row_changed`: its text may be relative to the current time
    void refresh();

    // by torrent id, then tier, a tier's current tracker before its backups, then announce URL
    [[nodiscard]] constexpr std::span<TrackerRow const> rows() const noexcept
    {
        return rows_;
    }

    // a row past the end of `rows()` is skipped
    [[nodiscard]] TrackerActions actions(std::span<size_t const> selected) const;

    // if `actions(selected).remove`; returns false, firing nothing, if it sent nothing
    bool remove(std::span<size_t const> selected);

    // `TrackerEditor::done` for what `remove()` sent
    [[nodiscard]] constexpr auto& removed() noexcept
    {
        return editor_.done;
    }

    // `row_inserting` and `row_removing` fire just before `rows()` changes, e.g. for a Qt model;
    // the others just after. A slot must not refresh this object.
    sigslot::signal<size_t /*row*/> row_inserting;
    sigslot::signal<size_t /*row*/> row_inserted;
    sigslot::signal<size_t /*row*/> row_changed;
    sigslot::signal<size_t /*row*/> row_removing;
    sigslot::signal<size_t /*row*/> row_removed;

private:
    [[nodiscard]] std::vector<TrackerRef> refs(std::span<size_t const> selected) const;

    Session& session_;
    TorrentDetails const& details_;
    Prefs const& prefs_;
    std::vector<TrackerRow> rows_;
    TrackerEditor editor_;
    sigslot::scoped_connection prefs_connection_;
};

} // namespace tr::app
