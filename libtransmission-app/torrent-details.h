// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <iterator> // std::empty()
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sigslot/signal.hpp>

#include "libtransmission/quark.h"
#include "libtransmission/timer.h"
#include "libtransmission/transmission.h" // tr_torrent_id_t

#include "libtransmission-app/option-field.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

// What an Options tab shows for some torrents. A setting they disagree on is
// nullopt; a number is the first torrent's, flagged mixed, since an edit sets
// them all. Each number has the unit and type that its field edits.
struct TorrentOptions {
    std::optional<bool> honors_session_limits;
    std::optional<bool> download_limited;
    std::optional<bool> upload_limited;
    std::optional<tr_priority_t> bandwidth_priority;
    std::optional<tr_ratiolimit> seed_ratio_mode;
    std::optional<tr_idlelimit> seed_idle_mode;
    OptionNumber<int> download_limit; // kB/s
    OptionNumber<int> upload_limit; // kB/s
    OptionNumber<double> seed_ratio_limit;
    OptionNumber<int> seed_idle_limit; // minutes
    OptionNumber<int> peer_limit;

    // the fields these values come from
    static constexpr auto Fields = Torrent::fields<
        TR_KEY_bandwidth_priority,
        TR_KEY_download_limit,
        TR_KEY_download_limited,
        TR_KEY_honors_session_limits,
        TR_KEY_peer_limit,
        TR_KEY_seed_idle_limit,
        TR_KEY_seed_idle_mode,
        TR_KEY_seed_ratio_limit,
        TR_KEY_seed_ratio_mode,
        TR_KEY_upload_limit,
        TR_KEY_upload_limited>();
};

// Some torrents' labels: the ones they all have, or that their labels differ.
struct TorrentLabels {
    std::vector<std::string> labels; // empty when `mixed`
    bool mixed = false;

    [[nodiscard]] bool operator==(TorrentLabels const&) const = default;
};

// A details dialog's Labels field: what it shows, and what an edit sends.
// - It shows the labels that every torrent has, joined by ", ".
// - It takes no edits while their labels differ, or until it has shown a torrent's.
// - An edit goes to every torrent when its text names other labels than the field holds:
//   the ones it showed, or the ones it last sent. So committing the same text twice,
//   e.g. on focus-out and then on close, sends it once.
class LabelsField
{
public:
    // Shows `labels`: `TorrentDetails::labels()`, nullopt when no shown torrent is in the list.
    constexpr void show(std::optional<TorrentLabels> labels) noexcept
    {
        labels_ = std::move(labels);
    }

    // the field's text: the labels joined by ", "
    [[nodiscard]] std::string text() const;

    // whether the torrents' labels differ
    [[nodiscard]] constexpr bool mixed() const noexcept
    {
        return labels_ && labels_->mixed;
    }

    // whether the field takes edits
    [[nodiscard]] constexpr bool editable() const noexcept
    {
        return labels_ && !labels_->mixed;
    }

    // The user left the field holding `text`. Returns the labels to send to every
    // torrent, if any, which the field then holds.
    [[nodiscard]] std::optional<std::vector<std::string>> commit(std::string_view text);

    // The labels that `text` names: split at each ',', which no label holds, trimmed of
    // whitespace, and without empty ones.
    [[nodiscard]] static std::vector<std::string> parse(std::string_view text);

private:
    std::optional<TorrentLabels> labels_;
};

// What a details dialog shows: some of the session's torrents, kept fresh with the
// details key sets, and the dialog's edits to them that the session has yet to answer.
// Knows no widgets: `changed` says when the view redraws, and `edits_pending()`
// whether its editable widgets keep showing the user's edits.
class TorrentDetails
{
public:
    using Ids = TorrentList::Ids;

    // how often the shown torrents' `DetailStats` are fetched
    static constexpr auto PollInterval = std::chrono::seconds{ 2 };

    // Starts polling. `timer_maker` makes the poll timer here and is not kept.
    TorrentDetails(Session& session, tr::TimerMaker& timer_maker);
    ~TorrentDetails() = default;
    TorrentDetails(TorrentDetails&&) = delete;
    TorrentDetails(TorrentDetails const&) = delete;
    TorrentDetails& operator=(TorrentDetails&&) = delete;
    TorrentDetails& operator=(TorrentDetails const&) = delete;

    // Shows `ids`, sorted and without repeats, and fetches their `DetailAll`.
    // Returns false, and does nothing, if they are the ids already shown.
    // Fires nothing: the caller redraws as it sees fit.
    bool set_ids(Ids ids);

    [[nodiscard]] constexpr Ids const& ids() const noexcept
    {
        return ids_;
    }

    // the shown torrents that `Session::torrents()` holds, in id order
    [[nodiscard]] std::vector<Torrent const*> torrents() const;

    // the shown torrent, or nullptr unless exactly one is shown and `Session::torrents()` holds it
    [[nodiscard]] Torrent const* single_torrent() const noexcept;

    // The shown torrents' options, or nullopt while the view's Options tab holds still:
    // no shown torrent is in the list, or `edits_pending()`.
    [[nodiscard]] std::optional<TorrentOptions> options() const;

    // the shown torrents' labels, or nullopt when no shown torrent is in the list
    [[nodiscard]] std::optional<TorrentLabels> labels() const;

    // Sends what `field`, now holding `text`, commits to the shown torrents through
    // `set_torrents()`. Sends nothing when no shown torrent is in the list.
    void set_labels(LabelsField& field, std::string_view text);

    // `Session::set_torrents()` for the shown torrents, which `edits_pending()` counts until the session answers
    template<typename Val>
    void set_torrents(tr_quark const key, Val const& val)
    {
        track(session_.set_torrents(ids_, key, val));
    }

    // Marks the shown torrents' `files`, a range of file indices, wanted or unwanted.
    // Sends nothing for no files: the session reads an empty list as every file.
    template<typename Files>
    void set_files_wanted(Files const& files, bool const wanted)
    {
        if (!std::empty(files)) {
            set_torrents(wanted ? TR_KEY_files_wanted : TR_KEY_files_unwanted, files);
        }
    }

    // as above, giving the shown torrents' `files` `priority`
    template<typename Files>
    void set_files_priority(Files const& files, tr_priority_t const priority)
    {
        if (!std::empty(files)) {
            set_torrents(file_priority_key(priority), files);
        }
    }

    // Whether a `set_torrents()` awaits the session's answer. Until then, the view's
    // editable widgets keep showing the user's edits: a fetch sent before the set
    // carries the values it replaces.
    [[nodiscard]] constexpr bool edits_pending() const noexcept
    {
        return !std::empty(pending_);
    }

    // Tells the view to redraw what reads `fields`. Fires with:
    // - the fields that a fetch changed in the shown torrents;
    // - every field when a shown torrent leaves the list, and when the last pending edit is answered;
    // - every field at each poll, since text relative to the current time goes stale on its own.
    // A slot may destroy this object.
    sigslot::signal<TorrentFieldSet const&> changed;

private:
    [[nodiscard]] static constexpr tr_quark file_priority_key(tr_priority_t const priority) noexcept
    {
        switch (priority) {
        case TR_PRI_LOW:
            return TR_KEY_priority_low;
        case TR_PRI_NORMAL:
            return TR_KEY_priority_normal;
        case TR_PRI_HIGH:
            return TR_KEY_priority_high;
        }

        return TR_KEY_priority_normal;
    }

    [[nodiscard]] bool is_shown(tr_torrent_id_t id) const noexcept;
    void poll();
    void track(Session::Tag tag);
    void on_set_done(Session::Tag tag);
    void on_torrents_changed(TorrentList::Changes const& changes);

    Session& session_;
    Ids ids_;
    std::vector<Session::Tag> pending_;
    std::unique_ptr<tr::Timer> const timer_;
    sigslot::scoped_connection torrents_connection_;
    sigslot::scoped_connection set_done_connection_;
};

} // namespace tr::app
