// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-list.h"

#include <algorithm>
#include <cstddef> // size_t, ptrdiff_t
#include <cstdint> // uint64_t
#include <iterator> // std::back_inserter(), std::distance()
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/digest.h"
#include "libtransmission/log.h"
#include "libtransmission/quark.h"
#include "libtransmission/serializer.h" // tr::serializer::to_value()
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"
#include "libtransmission/variant.h"

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

bool TorrentList::Changes::any() const noexcept
{
    return cleared || !std::empty(inserted) || !std::empty(changed) || !std::empty(added) || !std::empty(completed) ||
        !std::empty(edited) || !std::empty(need_info) || !std::empty(removed);
}

TorrentList::TorrentList(Prefs const& prefs)
    : prefs_{ prefs }
    , prefs_connection_{ prefs.observe_changes([this](tr_quark const key) {
        if (std::ranges::find(Torrent::SeedRatioPrefKeys, key) != std::end(Torrent::SeedRatioPrefKeys)) {
            report_seed_ratio_prefs_change();
        }
    }) }
{
}

std::optional<size_t> TorrentList::row_of(tr_torrent_id_t const id) const noexcept
{
    auto const iter = std::ranges::lower_bound(entries_, id, {}, &Entry::id);
    if (iter != std::end(entries_) && iter->id() == id) {
        return static_cast<size_t>(std::distance(std::begin(entries_), iter));
    }

    return {};
}

Torrent const* TorrentList::find(tr_torrent_id_t const id) const noexcept
{
    auto const row = row_of(id);
    return row ? entries_[*row].torrent.get() : nullptr;
}

Torrent const* TorrentList::find(tr_sha1_digest_t const& hash) const noexcept
{
    auto const iter = std::ranges::find(entries_, hash, [](Entry const& entry) -> auto const& {
        return entry.torrent->hash();
    });
    return iter != std::end(entries_) ? iter->torrent.get() : nullptr;
}

std::vector<Torrent const*> TorrentList::find(std::span<tr_torrent_id_t const> const ids) const
{
    auto torrents = std::vector<Torrent const*>{};
    torrents.reserve(std::size(ids));
    for (auto const id : ids) {
        if (auto const* const tor = find(id); tor != nullptr) {
            torrents.push_back(tor);
        }
    }
    return torrents;
}

TorrentList::Ids TorrentList::ids_of(std::vector<tr_sha1_digest_t> hashes) const
{
    auto ids = Ids{};
    std::ranges::sort(hashes);
    for (auto const& entry : entries_) {
        // a zero hash is how `Torrent::hash()` says it is unknown
        if (auto const& hash = entry.torrent->hash(); hash != tr_sha1_digest_t{} && std::ranges::binary_search(hashes, hash)) {
            ids.push_back(entry.id());
        }
    }
    return ids;
}

TorrentList::Parsed TorrentList::parse_rows(tr_variant::Vector const& torrents)
{
    auto parsed = Parsed{};
    auto& [rows, keys, n_skipped] = parsed;
    rows.reserve(std::size(torrents));

    // in table format, the first entry names the keys and each later one holds a torrent's values
    auto const* const header = !std::empty(torrents) ? torrents.front().get_if<tr_variant::Vector>() : nullptr;
    auto id_column = std::optional<size_t>{};
    auto hash_column = std::optional<size_t>{};
    if (header != nullptr) {
        keys.reserve(std::size(*header));
        for (auto const& name : *header) {
            // a key `Torrent` doesn't know holds its column with `TR_KEY_NONE`, which `Torrent::update()` ignores
            auto const key = name.value_if<std::string_view>().and_then(tr_quark_lookup).value_or(TR_KEY_NONE);
            if (key == TR_KEY_id) {
                id_column = std::size(keys);
            } else if (key == TR_KEY_hash_string) {
                hash_column = std::size(keys);
            }
            keys.push_back(key);
        }
    }

    for (auto const& item : std::span{ torrents }.subspan(header != nullptr ? 1U : 0U)) {
        auto id = std::optional<tr_torrent_id_t>{};
        auto hash = std::optional<tr_sha1_digest_t>{};

        if (header != nullptr) {
            if (auto const* const values = item.get_if<tr_variant::Vector>(); values != nullptr) {
                auto const column = [values](std::optional<size_t> const index) {
                    return index && *index < std::size(*values) ? &(*values)[*index] : nullptr;
                };
                if (auto const* const value = column(id_column); value != nullptr) {
                    id = value->value_if<tr_torrent_id_t>();
                }
                if (auto const* const value = column(hash_column); value != nullptr) {
                    hash = tr::serializer::to_value<tr_sha1_digest_t>(*value);
                }
            }
        } else if (auto const* const map = item.get_if<tr_variant::Map>(); map != nullptr) {
            id = map->value_if<tr_torrent_id_t>(TR_KEY_id);
            hash = tr::serializer::to_value<tr_sha1_digest_t>(*map, TR_KEY_hash_string);
        }

        if (id) {
            rows.push_back({ .id = *id, .values = &item, .hash = hash.value_or(tr_sha1_digest_t{}) });
        } else {
            ++n_skipped;
        }
    }

    // duplicates become adjacent, still in response order, so the later row wins
    std::ranges::stable_sort(rows, {}, &Row::id);
    return parsed;
}

// An id names one torrent for as long as the session runs, even once that torrent is removed,
// and the session gives each new torrent an id above every id it has given before. So a listed
// torrent at a lower id is a new run's numbering. One at a higher id was removed and added again,
// or a new run moved it there, which shows once a reply lists another torrent at its old id.
// A hash is unknown on either side when a row didn't carry it.
std::optional<TorrentList::Ids> TorrentList::moved(std::span<Row const> const rows) const
{
    if (std::empty(entries_)) {
        return Ids{}; // e.g. the first fetch after a `clear()`
    }

    auto unlisted = std::vector<Row>{}; // the rows at unlisted ids or entries whose hash was unknown
    auto iter = std::begin(entries_);
    for (auto const& row : rows) {
        if (row.hash == tr_sha1_digest_t{}) {
            continue;
        }

        // both ascend by id, so a single step handles the common dense case before falling back to binary search
        if (iter != std::end(entries_) && iter->id() < row.id) {
            ++iter;
            if (iter != std::end(entries_) && iter->id() < row.id) {
                iter = std::ranges::lower_bound(iter, std::end(entries_), row.id, {}, &Entry::id);
            }
        }

        auto const* const tor = iter != std::end(entries_) && iter->id() == row.id ? iter->torrent.get() : nullptr;
        if (tor == nullptr || tor->hash() == tr_sha1_digest_t{}) {
            unlisted.push_back(row);
        } else if (tor->hash() != row.hash) {
            return {};
        }
    }

    auto ids = Ids{};
    if (std::empty(unlisted)) {
        return ids;
    }

    // one pass over the list: `find(hash)` per row is a linear search; `stable_sort` keeps the lowest id first per hash
    std::ranges::stable_sort(unlisted, {}, &Row::hash);
    for (auto const& entry : entries_) {
        auto const& hash = entry.torrent->hash();
        if (hash == tr_sha1_digest_t{}) {
            continue;
        }

        auto const match = std::ranges::lower_bound(unlisted, hash, {}, &Row::hash);
        if (match == std::end(unlisted) || match->hash != hash) {
            continue;
        }

        if (match->id < entry.id()) {
            return {};
        }

        ids.push_back(entry.id());
    }
    return ids;
}

void TorrentList::apply_rows(
    std::span<Row const> const rows,
    std::span<tr_quark const> const keys,
    uint64_t const fetch,
    std::vector<Entry>& newcomers,
    std::vector<Seen>& seen)
{
    auto iter = std::begin(entries_);

    for (auto const& row : rows) {
        // both ascend, so the cursor only moves forward
        iter = std::ranges::lower_bound(iter, std::end(entries_), row.id, {}, &Entry::id);

        auto* tor = static_cast<Torrent*>(nullptr);
        auto is_new = false;
        if (iter != std::end(entries_) && iter->id() == row.id) {
            tor = iter->torrent.get();
        } else if (!std::empty(newcomers) && newcomers.back().id() == row.id) {
            tor = newcomers.back().torrent.get();
            is_new = true;
        } else {
            auto& entry = newcomers.emplace_back();
            entry.torrent = std::make_unique<Torrent>(prefs_, row.id);
            entry.first_fetch = fetch;
            tor = entry.torrent.get();
            is_new = true;
        }

        auto const* const map = row.values->get_if<tr_variant::Map>();
        auto const fields = map != nullptr ? tor->update(*map) : tor->update(keys, *row.values->get_if<tr_variant::Vector>());

        if (!std::empty(seen) && seen.back().id == row.id) {
            seen.back().fields |= fields;
        } else {
            seen.push_back({ .id = row.id, .fields = fields, .is_new = is_new });
        }
    }
}

void TorrentList::insert_runs(std::vector<Entry>& newcomers)
{
    auto first = std::begin(newcomers);
    auto const end = std::end(newcomers);
    auto search_from = size_t{};

    while (first != end) {
        auto const row = static_cast<size_t>(std::distance(
            std::begin(entries_),
            std::ranges::lower_bound(
                std::next(std::begin(entries_), static_cast<std::ptrdiff_t>(search_from)),
                std::end(entries_),
                first->id(),
                {},
                &Entry::id)));

        // the run is every newcomer that sorts before the entry now at `row`
        auto last = end;
        if (row < std::size(entries_)) {
            last = std::ranges::lower_bound(first, end, entries_[row].id(), {}, &Entry::id);
        }

        auto const count = static_cast<size_t>(std::distance(first, last));
        rows_inserting(row, count);
        entries_.insert(
            std::next(std::begin(entries_), static_cast<std::ptrdiff_t>(row)),
            std::make_move_iterator(first),
            std::make_move_iterator(last));
        rows_inserted(row, count);

        search_from = row + count;
        first = last;
    }
}

TorrentList::Ids TorrentList::erase_runs(Ids ids, uint64_t const fetch)
{
    normalize(ids);

    auto listed = Ids{};
    auto rows = std::vector<size_t>{}; // ascending, as the ids are
    for (auto const id : ids) {
        auto& next_fetch = removed_[id];
        next_fetch = std::max(next_fetch, fetch);

        if (auto const row = row_of(id)) {
            listed.push_back(id);
            rows.push_back(*row);
        }
    }

    // highest run first, so the rows below it keep their numbers
    for (auto end = std::size(rows); end > 0U;) {
        auto begin = end - 1U;
        while (begin > 0U && rows[begin - 1U] + 1U == rows[begin]) {
            --begin;
        }

        auto const row = rows[begin];
        auto const count = end - begin;
        rows_removing(row, count);
        auto const iter = std::next(std::begin(entries_), static_cast<std::ptrdiff_t>(row));
        entries_.erase(iter, std::next(iter, static_cast<std::ptrdiff_t>(count)));
        rows_removed(row, count);

        end = begin;
    }

    return listed;
}

void TorrentList::report(std::span<Seen const> const seen, Ids removed, Coverage const coverage)
{
    auto changes = Changes{};
    changes.removed = std::move(removed);

    auto iter = std::begin(entries_);
    for (auto const& item : seen) {
        iter = std::ranges::lower_bound(iter, std::end(entries_), item.id, {}, &Entry::id);
        if (iter == std::end(entries_) || iter->id() != item.id) {
            continue; // removed by this same update
        }

        auto& entry = *iter;
        auto const& tor = *entry.torrent;
        auto const row = static_cast<size_t>(std::distance(std::begin(entries_), iter));

        if (item.is_new) {
            // the torrent itself is the news; its first row's values aren't changes
            changes.inserted.push_back(row);
        } else {
            if (item.fields.any()) {
                changes.changed.push_back({ .id = item.id, .row = row, .fields = item.fields });
                changes.changed_fields |= item.fields;
            }

            // Metadata brings the metainfo, often within the second of the add,
            // and `edit_date` only counts seconds.
            if ((item.fields & Torrent::fields<TR_KEY_edit_date>()).any() ||
                ((item.fields & Torrent::metadata_percent_complete_fields()).any() && tor.has_metadata())) {
                changes.edited.push_back(item.id);
            }

            if ((item.fields & Torrent::is_done_fields()).any() && tor.is_done() && !tor.downloaded_ever().is_zero()) {
                changes.completed.push_back(item.id);
            }
        }

        // The reply that would have named it may have been lost, so a complete response asks again.
        if (!tor.has_name() && (item.is_new || coverage == Coverage::Complete)) {
            changes.need_info.push_back(item.id);
        }

        // the notification shows the name, so a stats-only row waits for it
        if (!entry.added_reported && tor.has_name() && item.id > last_old_id_) {
            changes.added.push_back(item.id);
            entry.added_reported = true;
        }
    }

    if (changes.any()) {
        changed(changes);
    }
}

void TorrentList::report_seed_ratio_prefs_change()
{
    static auto constexpr Fields = Torrent::effective_seed_ratio_fields();

    auto changes = Changes{};
    for (size_t row = 0U, n = std::size(entries_); row < n; ++row) {
        if (auto const& tor = *entries_[row].torrent; tor.seed_ratio_mode() == TR_RATIOLIMIT_GLOBAL) {
            changes.changed.push_back({ .id = tor.id(), .row = row, .fields = Fields });
        }
    }

    if (!std::empty(changes.changed)) {
        changes.changed_fields = Fields;
        changed(changes);
    }
}

bool TorrentList::update(tr_variant::Map const& args, Coverage const coverage, uint64_t const fetch)
{
    TR_ASSERT(!updating_);

    auto const* const torrents = args.find_if<tr_variant::Vector>(TR_KEY_torrents);
    auto const* const removed = args.find_if<tr_variant::Vector>(TR_KEY_removed);
    if (torrents == nullptr && removed == nullptr) {
        return true;
    }

    // `removed` outranks a row for the same id: a session that is still closing a
    // removed torrent reports it both ways, and it is gone
    auto removed_ids = Ids{};
    if (removed != nullptr) {
        for (auto const& item : *removed) {
            if (auto const id = item.value_if<tr_torrent_id_t>()) {
                removed_ids.push_back(*id);
            }
        }
        normalize(removed_ids);
    }

    auto parsed = torrents != nullptr ? parse_rows(*torrents) : Parsed{};
    if (parsed.n_skipped != 0U) {
        tr_logAddWarn(fmt::format("Ignored {:d} torrent record(s) that had no usable id", parsed.n_skipped));
    }
    std::erase_if(parsed.rows, [this, fetch](Row const& row) {
        auto const iter = removed_.find(row.id);
        return iter != std::end(removed_) && fetch < iter->second; // sent before the removal
    });

    // against the list before any row applies or `removed` strips closing rows:
    // a reply that shows a renumbering changes nothing
    auto moved_ids = moved(parsed.rows);
    if (!moved_ids) {
        return false;
    }
    auto gone = std::move(*moved_ids);

    if (!std::empty(removed_ids)) {
        std::erase_if(parsed.rows, [&removed_ids](Row const& row) { return std::ranges::binary_search(removed_ids, row.id); });
    }

    updating_ = true;

    auto newcomers = std::vector<Entry>{};
    auto seen = std::vector<Seen>{};
    seen.reserve(std::size(parsed.rows));
    apply_rows(parsed.rows, parsed.keys, fetch, newcomers, seen);
    insert_runs(newcomers);

    gone.insert(std::end(gone), std::begin(removed_ids), std::end(removed_ids));

    // a skipped row's torrent is unknown, so removing by absence could evict one the session still has
    if (coverage == Coverage::Complete && torrents != nullptr && parsed.n_skipped == 0U) {
        auto const could_list = [fetch](Entry const& entry) {
            return entry.first_fetch <= fetch;
        };
        std::ranges::set_difference(
            entries_ | std::views::filter(could_list) | std::views::transform(&Entry::id),
            seen | std::views::transform(&Seen::id),
            std::back_inserter(gone));
    }

    gone = erase_runs(std::move(gone), fetch);

    if (coverage == Coverage::Complete && torrents != nullptr) {
        is_loaded_ = true;

        if (!std::empty(parsed.rows)) {
            // This may lower it: once the newest torrents are gone, a restarted daemon uses their ids again.
            last_old_id_ = std::min(last_old_id_, parsed.rows.back().id);
        } else if (!std::empty(gone)) {
            last_old_id_ = NoneIsNew; // e.g. a daemon that restarted and hasn't loaded its torrents yet
        }
    }

    report(seen, std::move(gone), coverage);

    updating_ = false;
    return true;
}

void TorrentList::remove(Ids ids, uint64_t const next_fetch)
{
    TR_ASSERT(!updating_);

    updating_ = true;
    report({}, erase_runs(std::move(ids), next_fetch), Coverage::Partial);
    updating_ = false;
}

void TorrentList::normalize(Ids& ids)
{
    std::ranges::sort(ids);
    auto const [dupes_begin, dupes_end] = std::ranges::unique(ids);
    ids.erase(dupes_begin, dupes_end);
}

void TorrentList::release_known_peers(std::span<tr_torrent_id_t const> const ids)
{
    for (auto const id : ids) {
        if (auto const row = row_of(id)) {
            entries_[*row].torrent->release_known_peers();
        }
    }
}

void TorrentList::clear()
{
    TR_ASSERT(!updating_);

    ++generation_;
    is_loaded_ = false;
    last_old_id_ = NoneIsNew;
    removed_.clear();

    if (std::empty(entries_)) {
        return;
    }

    updating_ = true;

    auto const count = std::size(entries_);
    rows_removing(0U, count);
    entries_.clear();
    rows_removed(0U, count);
    auto changes = Changes{};
    changes.cleared = true;
    changed(changes);

    updating_ = false;
}

} // namespace tr::app
