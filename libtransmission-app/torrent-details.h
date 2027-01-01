// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint> // uint8_t
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sigslot/signal.hpp>

#include "libtransmission/quark.h"
#include "libtransmission/timer.h"
#include "libtransmission/types.h" // tr_torrent_id_t

#include "libtransmission-app/enum-set.h"
#include "libtransmission-app/file-tree-controller.h"
#include "libtransmission-app/option-field.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

// A setting the torrents disagree on is nullopt; a number is the first torrent's,
// flagged mixed, since an edit sets them all.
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

struct TorrentLabels {
    std::vector<std::string> labels; // empty when `mixed`
    bool mixed = false;

    [[nodiscard]] bool operator==(TorrentLabels const&) const = default;
};

// Shows the labels every torrent has, and takes no edits while they differ or before it has shown any.
// An edit is sent only when its labels differ from those shown or last sent,
// so committing the same text twice, e.g. on focus-out and close, sends it once.
class LabelsField
{
public:
    constexpr void show(std::optional<TorrentLabels> labels) noexcept
    {
        labels_ = std::move(labels);
    }

    // the field's text: the labels joined by ", "
    [[nodiscard]] std::string text() const;

    [[nodiscard]] constexpr bool mixed() const noexcept
    {
        return labels_ && labels_->mixed;
    }

    [[nodiscard]] constexpr bool editable() const noexcept
    {
        return labels_ && !labels_->mixed;
    }

    [[nodiscard]] bool holds(TorrentLabels const& labels) const
    {
        return labels_ == labels;
    }

    // Whether `text`, the field's, names other labels than those shown or last sent. Both are compared as
    // `parse()` reads them, so an untouched field has no edit even if a label has surrounding whitespace.
    [[nodiscard]] bool has_typed(std::string_view text) const;

    // on leaving the field: the labels to send to every torrent, if any, which the field then holds
    [[nodiscard]] std::optional<std::vector<std::string>> commit(std::string_view text);

    // split at each ',', which no label holds; trimmed, and without empty ones
    [[nodiscard]] static std::vector<std::string> parse(std::string_view text);

private:
    std::optional<TorrentLabels> labels_;
};

enum class DetailsPart : uint8_t {
    Title,
    Labels,
    Info,
    Options,
    Peers,
    Trackers,
    Files,
};

using DetailsParts = EnumSet<DetailsPart>;

inline constexpr auto AllDetailsParts = DetailsParts{ DetailsPart::Title,   DetailsPart::Labels, DetailsPart::Info,
                                                      DetailsPart::Options, DetailsPart::Peers,  DetailsPart::Trackers,
                                                      DetailsPart::Files };

// Knows no widgets: `ids_changed` and `changed` say when the view redraws.
class TorrentDetails
{
public:
    using Ids = TorrentList::Ids;

    static constexpr auto PollInterval = std::chrono::seconds{ 2 };

    // Starts polling. `timer_maker` makes the poll timer here and is not kept.
    TorrentDetails(Session& session, tr::TimerMaker& timer_maker);
    ~TorrentDetails();
    TorrentDetails(TorrentDetails&&) = delete;
    TorrentDetails(TorrentDetails const&) = delete;
    TorrentDetails& operator=(TorrentDetails&&) = delete;
    TorrentDetails& operator=(TorrentDetails const&) = delete;

    // Returns false, doing nothing, if `ids` are already shown; else shows them, then fires `ids_changed`.
    // `typed_labels`, the labels field's text, may hold an edit of the torrents shown until now, so it
    // goes to them first, as `set_labels()` does.
    bool set_ids(Ids ids, std::optional<std::string_view> typed_labels = {});

    // the shown torrents that `Session::torrents()` holds, in id order
    [[nodiscard]] std::vector<Torrent const*> torrents() const;

    // the shown torrent, or nullptr unless exactly one is shown and `Session::torrents()` holds it
    [[nodiscard]] Torrent const* single_torrent() const noexcept;

    // nullopt while the Options tab holds still: no shown torrent is listed, or `edits_pending(DetailsPart::Options)`
    [[nodiscard]] std::optional<TorrentOptions> options() const;

    // the labels that the view's field last showed or sent
    [[nodiscard]] constexpr LabelsField const& labels_field() const noexcept
    {
        return labels_field_;
    }

    // sends what the field commits for `text`, its text, to the shown torrents the list holds
    void set_labels(std::string_view text);

    // Shows the shown torrents' labels in the field, or none when the list holds no shown torrent, unless
    // that would undo an edit: one in `text`, the field's, or a pending one. Returns whether the view must
    // redraw the field.
    [[nodiscard]] bool show_labels(std::string_view text);

    // `Session::set_torrents()` for the shown torrents that the list holds, counted in `edits_pending(part)`
    // until answered. A shown torrent that has left the list may have left the session, and its id may name
    // another by then. `then` is sent once the session has taken `params`.
    void set_torrents(tr_variant::Map params, DetailsPart part = DetailsPart::Options, tr_variant::Map then = {});

    template<typename Val>
    void set_torrents(tr_quark const key, Val const& val, DetailsPart const part = DetailsPart::Options)
    {
        auto params = tr_variant::Map{ 2U };
        params.insert_or_assign(key, tr::serializer::to_variant(val));
        set_torrents(std::move(params), part);
    }

    // The Files tab's rows: `single_torrent()`'s files, with the user's edits. They follow only while the
    // view shows `DetailsPart::Files`, since a view takes long to rebuild the rows of many files.
    [[nodiscard]] constexpr FileTreeController& files() noexcept
    {
        return files_;
    }

    // Whether an edit to `part` of the torrents shown now awaits the session's answer. Until then,
    // `part`'s editable widgets keep the user's edits: an earlier fetch has the old values.
    [[nodiscard]] constexpr bool edits_pending(DetailsPart const part) const noexcept
    {
        return std::ranges::any_of(pending_, [part](Edit const& edit) { return edit.part == part; });
    }

    // The part the view shows, at first `Info`. Files, peers and trackers cost the most to send,
    // so a poll asks for them only while a part that shows them is shown.
    void show_part(DetailsPart part);

    // Whether the peers part also shows the peers that are not connected, at first false.
    // There can be thousands, so a poll asks for them only while they are shown.
    void show_not_connected_peers(bool show);

    // Fires with the parts to redraw: those showing fields a fetch changed; every part when a shown
    // torrent joins the list; a part when its last pending edit is answered; and info, trackers, or the
    // peers part while it shows peers that are not connected, when it comes into view and at each poll
    // while shown, since its times and states go stale. `files()`, if shown, has followed by
    // then. A slot may destroy this object.
    sigslot::signal<DetailsParts> changed;

    // The shown torrents are others now: the view redraws all of itself.
    // Fires for a `set_ids()` that changes the ids, when a shown torrent leaves the list, and when
    // the session stops or renumbers its torrents while some are shown, since their ids may name
    // others then. `files()`, if shown, has followed by then. A slot may destroy this object.
    sigslot::signal<> ids_changed;

private:
    [[nodiscard]] bool is_shown(tr_torrent_id_t id) const noexcept;

    void sync_files();

    // `changed`, after `files()` follows what changed
    void notify(DetailsParts parts);

    // everything the dialog shows of `ids`, which are shown torrents
    void fetch_details(Ids ids);

    void poll();

    // redraws the shown part if it has text relative to now
    void redraw_times();

    // what a poll asks for while the view shows `part`, and an edit of `part` re-fetches
    [[nodiscard]] TorrentKeySet poll_keys(DetailsPart part) const noexcept;

    // the shown torrents that the list holds, which the edits go to
    [[nodiscard]] Ids listed_ids() const;

    // the shown torrents' labels, or nullopt when no shown torrent is in the list
    [[nodiscard]] std::optional<TorrentLabels> labels() const;

    void set_torrents(Ids ids, tr_variant::Map params, DetailsPart part, tr_variant::Map then = {});
    void on_set_done(Session::Tag tag);
    void on_torrents_changed(TorrentList::Changes const& changes);

    Session& session_;
    Ids ids_;
    DetailsPart shown_part_ = DetailsPart::Info;
    bool show_not_connected_peers_ = false;
    // a `Session::set_torrents()` that edits `part`
    struct Edit {
        Session::Tag tag = {};
        DetailsPart part = DetailsPart::Options;
    };

    std::vector<Edit> pending_; // edits to the torrents shown now
    LabelsField labels_field_;
    FileTreeController files_{ session_, *this };
    std::unique_ptr<tr::Timer> const timer_;
    sigslot::scoped_connection torrents_connection_;
    sigslot::scoped_connection set_done_connection_;
    sigslot::scoped_connection reconnected_connection_;
    sigslot::scoped_connection stopped_connection_;
    sigslot::scoped_connection renumbered_connection_;
};

} // namespace tr::app
