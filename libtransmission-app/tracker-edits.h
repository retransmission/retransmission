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

// A details dialog's tracker list, and adding, editing and removing a torrent's trackers.
// Every edit sends whole lists as `tracker_list`, each built from the list the torrent last reported.

namespace tr::app
{

class Prefs;
class TorrentDetails;
class TorrentList;

// One `tracker_list` set: the torrents it sets, in the order given, and the list each gets
struct TrackerListSet {
    std::vector<tr_torrent_id_t> ids;
    std::string tracker_list; // as `tr_announce_list::to_string()` writes it

    [[nodiscard]] bool operator==(TrackerListSet const&) const = default;
};

// What one edit sends, or the line of the user's text that stopped it
struct TrackerEdit {
    std::vector<TrackerListSet> sets; // none when no torrent's list changes
    std::optional<tr_announce_list::ParseError> error; // the text's first bad line; no sets then
};

// A tracker the user picked in a tracker list
struct TrackerRef {
    tr_torrent_id_t torrent_id = {};
    std::string announce;
};

// Whether the client has `torrent`'s tracker list, which every edit starts from, and can read it.
// Sessions older than 4.0 report only `tracker_stats()`, and ignore a `tracker_list` set.
// A torrent with no trackers passes on any session: its list is empty either way.
[[nodiscard]] bool can_edit_trackers(Torrent const& torrent);

// Adds each URL in `text`, which `tr_announce_list::parse()` takes, to each of `torrents`.
// Each URL gets a tier of its own after the torrent's trackers, unless it differs from
// one of them only in scheme and joins that one's tier. A torrent skips a URL it already has.
// Torrents left with the same list share a set; a torrent that gains nothing, or that
// `!can_edit_trackers()`, gets none.
[[nodiscard]] TrackerEdit plan_tracker_add(std::span<Torrent const* const> torrents, std::string_view text);

// Makes `text`, in the format above, `torrent`'s tracker list.
// No set when that is its list already, or when `!can_edit_trackers(torrent)`.
[[nodiscard]] TrackerEdit plan_tracker_replace(Torrent const& torrent, std::string_view text);

// Removes `trackers` from their torrents, one set per resulting list.
// A tracker its torrent no longer lists is skipped, as is a torrent that isn't in `list`.
[[nodiscard]] std::vector<TrackerListSet> plan_tracker_remove(TorrentList const& list, std::span<TrackerRef const> trackers);

// Which tracker buttons a details dialog enables
struct TrackerActions {
    // Edit Trackers' torrent: the only one shown; nullptr, to disable it,
    // if several are shown or it `!can_edit_trackers()`
    Torrent const* edit = nullptr;

    bool add = false; // a shown torrent `can_edit_trackers()`
    bool remove = false; // a selected tracker's torrent `can_edit_trackers()`

    [[nodiscard]] bool operator==(TrackerActions const&) const noexcept = default;
};

// `shown`: the dialog's torrents. `selected`: its selected trackers; one whose torrent isn't shown is skipped.
// `pending`: whether the dialog's own edit awaits the session. Every button waits for it,
// since each edit starts from the list that edit changes.
[[nodiscard]] TrackerActions tracker_actions(
    std::span<Torrent const* const> shown,
    std::span<TrackerRef const> selected,
    bool pending);

// Sends a dialog's tracker edits, and says once the session has answered them.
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

    // whether a sent set awaits the session's answer
    [[nodiscard]] constexpr bool pending() const noexcept
    {
        return !std::empty(pending_);
    }

    // Fires once every sent set is answered: nullopt if they all succeeded, else the
    // first failure. By then `Session::torrents()` holds what the successful sets changed.
    // A slot may destroy this object.
    sigslot::signal<std::optional<RequestError> const&> done;

private:
    void on_set_done(Session::Tag tag, Session::SetResult const& result);

    Session& session_;
    std::vector<Session::Tag> pending_;
    std::optional<RequestError> error_;
    sigslot::scoped_connection set_done_connection_;
};

// A dialog that takes trackers as text: Add takes new URLs for the torrents it opened with,
// Edit takes one torrent's whole list. It names them by info hash, which still names the same
// torrent after a reconnect, where an id may name another.
class TrackerTextForm
{
public:
    enum class Mode : uint8_t {
        Add,
        Edit,
    };

    // What `submit()` did with text that parses
    enum class Submitted : uint8_t {
        Sent, // `done()` fires once the session answers
        NothingNew, // Add: each torrent has each URL already
        Unchanged, // Edit: the text is the torrent's list already. Either mode: no torrent is left
    };

    // `torrents`: Add's, or Edit's one
    TrackerTextForm(Session& session, Mode mode, std::span<Torrent const* const> torrents);
    ~TrackerTextForm() = default;
    TrackerTextForm(TrackerTextForm&&) = delete;
    TrackerTextForm(TrackerTextForm const&) = delete;
    TrackerTextForm& operator=(TrackerTextForm&&) = delete;
    TrackerTextForm& operator=(TrackerTextForm const&) = delete;

    // Plans `text` for those of the torrents still listed, and sends it.
    // A bad line sends nothing, and is returned for the dialog to show.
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

// A row of a details dialog's tracker list: a shown torrent's tracker
struct TrackerRow {
    tr_torrent_id_t torrent_id = {};
    TrackerStat tracker;
};

// A details dialog's tracker list: the rows its view shows, and the rules for its buttons.
// A view names rows by their index in `rows()`, and follows each change through the row signals.
class TrackerRows
{
public:
    // `details` holds the dialog's torrents. The rows hold the backup trackers, which a tier
    // keeps while it announces to another, while `prefs` hold `show_backup_trackers`.
    TrackerRows(Session& session, TorrentDetails const& details, Prefs const& prefs);
    ~TrackerRows() = default;
    TrackerRows(TrackerRows&&) = delete;
    TrackerRows(TrackerRows const&) = delete;
    TrackerRows& operator=(TrackerRows&&) = delete;
    TrackerRows& operator=(TrackerRows const&) = delete;

    // Reads the trackers of the details' torrents, firing a signal for each row.
    // Each row that stays fires `row_changed`: its text may be relative to the current time.
    void refresh();

    // by torrent id, then tier, a tier's current tracker before its backups, then announce URL
    [[nodiscard]] constexpr std::span<TrackerRow const> rows() const noexcept
    {
        return rows_;
    }

    // The buttons the view enables while its `selected` rows are selected.
    // A row past the end of `rows()` is skipped.
    [[nodiscard]] TrackerActions actions(std::span<size_t const> selected) const;

    // Removes the `selected` rows' trackers, if `actions(selected).remove`.
    // Returns false, and fires nothing, if it sent nothing.
    bool remove(std::span<size_t const> selected);

    // `TrackerEditor::done` for what `remove()` sent
    [[nodiscard]] constexpr auto& removed() noexcept
    {
        return editor_.done;
    }

    // Each names a row by its index. `row_inserting` and `row_removing` fire just before
    // `rows()` changes, for a view that must hear of a change first, e.g. a Qt model;
    // the others fire just after. A slot must not refresh this object.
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
