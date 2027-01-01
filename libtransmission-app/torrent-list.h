// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm> // std::min()
#include <cstddef> // size_t
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <vector>

#include <sigslot/signal.hpp>

#include "libtransmission/digest.h" // tr_sha1_digest_t
#include "libtransmission/quark.h"
#include "libtransmission/types.h" // tr_torrent_id_t
#include "libtransmission/variant.h"

#include "libtransmission-app/torrent.h"

namespace tr::app
{

class Prefs;

// The client's copy of a session's torrents, sorted by id.
// `update()` reports every effect through the signals below, synchronously, on the caller's thread,
// so a view learns the same things whether a toolkit or a poll scheduler made the call.
// A `Torrent` keeps its address until `rows_removing` names its row.
class TorrentList
{
public:
    // only a complete response, for a request with no `ids`, can report a torrent gone by its absence
    enum class Coverage : uint8_t {
        Partial,
        Complete,
    };

    // ascending and unique, so membership is `std::ranges::binary_search()`
    using Ids = std::vector<tr_torrent_id_t>;

    static void normalize(Ids& ids);

    struct TorrentChange {
        tr_torrent_id_t id = 0;
        size_t row = 0; // its row when `changed` fires
        TorrentFieldSet fields; // never empty

        [[nodiscard]] bool operator==(TorrentChange const&) const noexcept = default;
    };

    // Every torrent named here except `removed` is in the list when `changed` fires.
    // Inserted torrents aren't in `changed`; the row signals report them.
    struct Changes {
        std::vector<size_t> inserted; // the rows the update inserted, ascending
        std::vector<TorrentChange> changed; // in row order
        TorrentFieldSet changed_fields; // the union of `changed[i].fields`
        Ids added; // by this client, or by another after a complete response listed some; each is reported once, when named
        Ids completed; // `is_done()` became true, after downloading something
        Ids edited; // the session's copy of the metainfo changed: `edit_date` moved, or the metadata arrived
        Ids need_info; // nameless, e.g. a stats-only row: when first seen, and in each complete response; fetch their info
        // the rows the response's `removed` named, those a complete response omitted, those whose
        // torrent a row lists under another id, and those `remove()` dropped
        Ids removed;
        bool cleared = false; // `clear()` emptied the list; the session keeps its torrents

        [[nodiscard]] bool any() const noexcept;
    };

    explicit TorrentList(Prefs const& prefs);
    ~TorrentList() = default;
    TorrentList(TorrentList&&) = delete;
    TorrentList(TorrentList const&) = delete;
    TorrentList& operator=(TorrentList&&) = delete;
    TorrentList& operator=(TorrentList const&) = delete;

    // Returns false, changing nothing, if the response shows that the session renumbered its torrents, as
    // a restarted daemon may. The list then needs a `clear()` and a complete fetch.
    // `fetch` numbers the response's request, in the order they were sent: replies can overtake each other,
    // so a complete response doesn't remove a torrent that a later fetch was the first to list,
    // and no response brings back a torrent that a later one, or `remove()`, has dropped.
    // Skips a row without a usable id, which also stops a complete response removing by absence,
    // and a row whose id `removed` names: the session is still closing it.
    // A slot must not call `update()`, `remove()` or `clear()`.
    bool update(tr_variant::Map const& args, Coverage coverage, uint64_t fetch = 0U);

    // For a removal this client asked for and the session confirmed; the rows are reported through
    // `changed` as `removed`, as a response naming them would. `next_fetch` is the number of the next
    // request, the first whose response can't be from before the removal.
    void remove(Ids ids, uint64_t next_fetch = 0U);

    // `id` is a torrent that this client has just added, so it is new even if the session's first list has it.
    void expect(tr_torrent_id_t const id) noexcept
    {
        last_old_id_ = std::min(last_old_id_, id - 1);
    }

    // Removes every row as one run, then fires `changed` with `cleared` set: the session keeps its torrents.
    void clear();

    // Forgets the known peers of the listed torrents among `ids`, until a response has them again.
    // Fires no signal: it is for torrents whose peers no view shows.
    void release_known_peers(std::span<tr_torrent_id_t const> ids);

    // Incremented by every `clear()`, so a fetch sent before it can drop its reply.
    [[nodiscard]] constexpr uint64_t generation() const noexcept
    {
        return generation_;
    }

    // Whether a complete response has listed the session's torrents since the last `clear()`.
    [[nodiscard]] constexpr bool is_loaded() const noexcept
    {
        return is_loaded_;
    }

    [[nodiscard]] size_t size() const noexcept
    {
        return std::size(entries_);
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return std::empty(entries_);
    }

    [[nodiscard]] Torrent const& operator[](size_t const row) const noexcept
    {
        return *entries_[row].torrent;
    }

    [[nodiscard]] Torrent const* find(tr_torrent_id_t id) const noexcept;

    // nullptr if no torrent has this info hash; a linear search, for duplicate checks when adding
    [[nodiscard]] Torrent const* find(tr_sha1_digest_t const& hash) const noexcept;

    // the listed torrents among `ids`, in `ids` order
    [[nodiscard]] std::vector<Torrent const*> find(std::span<tr_torrent_id_t const> ids) const;

    // The ids of the listed torrents among `hashes`, in id order.
    // One pass over the list, where `find(hash)` for each hash searches all of it.
    [[nodiscard]] Ids ids_of(std::vector<tr_sha1_digest_t> hashes) const;

    [[nodiscard]] std::optional<size_t> row_of(tr_torrent_id_t id) const noexcept;

    [[nodiscard]] auto torrents() const noexcept
    {
        return entries_ | std::views::transform(&Entry::get);
    }

    // In firing order. Each row signal names one contiguous run, once before the list changes and
    // once after: a run of inserts while `size()` still excludes it, a run of removes while `operator[]`
    // still reaches it. Inserts come in ascending row order, removes in descending, so the rows a
    // signal names are right when it fires.
    // By then every torrent holds the update's values; `changed` only says which fields moved.

    sigslot::signal<size_t /*row*/, size_t /*count*/> rows_inserting;
    sigslot::signal<size_t /*row*/, size_t /*count*/> rows_inserted;
    sigslot::signal<size_t /*row*/, size_t /*count*/> rows_removing;
    sigslot::signal<size_t /*row*/, size_t /*count*/> rows_removed;

    // once per `update()`, `remove()` or `clear()` that did anything, and once per seed-ratio pref change a torrent follows
    sigslot::signal<Changes const&> changed;

private:
    struct Entry {
        std::unique_ptr<Torrent> torrent; // heap: a `Torrent` isn't assignable, and views hold its address
        uint64_t first_fetch = 0U; // the `fetch` that listed it first
        bool added_reported = false;

        [[nodiscard]] Torrent const& get() const noexcept
        {
            return *torrent;
        }

        [[nodiscard]] tr_torrent_id_t id() const noexcept
        {
            return torrent->id();
        }
    };

    // a `torrents` entry with a usable id: a Map in object format, a Vector in table format
    struct Row {
        tr_torrent_id_t id = 0;
        tr_variant const* values = nullptr;
        tr_sha1_digest_t hash = {}; // its `hash_string`, or zero as in `Torrent::hash()` if it carries no usable one
    };

    // what the update did to one torrent, by id: rows move before `changed` fires
    struct Seen {
        tr_torrent_id_t id = 0;
        TorrentFieldSet fields;
        bool is_new = false;
    };

    struct Parsed {
        std::vector<Row> rows; // the rows with a usable id, sorted by id
        std::vector<tr_quark> keys; // the header's keys, in table format
        size_t n_skipped = 0; // the rows without a usable id
    };

    [[nodiscard]] static Parsed parse_rows(tr_variant::Vector const& torrents);

    // the listed torrents that `rows` list at a higher, unlisted id;
    // nullopt if `rows` show that the session renumbered its torrents, as `update()` says
    [[nodiscard]] std::optional<Ids> moved(std::span<Row const> rows) const;

    // applies id-sorted `rows`; new torrents go to `newcomers`, not the list, so no row moves yet
    void apply_rows(
        std::span<Row const> rows,
        std::span<tr_quark const> keys,
        uint64_t fetch,
        std::vector<Entry>& newcomers,
        std::vector<Seen>& seen);

    // merges id-sorted `newcomers` into the list, one run per gap, in ascending row order
    void insert_runs(std::vector<Entry>& newcomers);

    // Erases the rows of `ids`, one run at a time, in descending row order; an earlier fetch than `fetch`
    // won't bring any of them back. Returns the ids that had a row, ascending.
    [[nodiscard]] Ids erase_runs(Ids ids, uint64_t fetch);

    void report(std::span<Seen const> seen, Ids removed, Coverage coverage);
    void report_seed_ratio_prefs_change();

    Prefs const& prefs_;
    std::vector<Entry> entries_; // sorted by id
    std::map<tr_torrent_id_t, uint64_t> removed_; // since the last `clear()`: the first fetch that may list it again
    uint64_t generation_ = {};
    bool is_loaded_ = false;
    // A torrent with a higher id is new, since a session's ids only go up.
    // None is until a complete response lists some, or `expect()` names one.
    static constexpr auto NoneIsNew = std::numeric_limits<tr_torrent_id_t>::max();
    tr_torrent_id_t last_old_id_ = NoneIsNew;
    bool updating_ = false; // a slot that re-entered `update()` would corrupt the runs
    sigslot::scoped_connection prefs_connection_;
};

} // namespace tr::app
