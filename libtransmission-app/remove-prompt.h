// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // size_t
#include <cstdint> // uint8_t
#include <iterator> // std::size()
#include <optional>
#include <span>
#include <vector>

#include <small/vector.hpp>

#include "libtransmission/digest.h" // tr_sha1_digest_t
#include "libtransmission/types.h" // tr_torrent_id_t

namespace tr::app
{

class TorrentList;

// each client maps `question` and each of `notes` to its own sentence
struct RemovePrompt {
    // A question without the count picks its wording by `count == 1`:
    // a language's plural form for 1 can also serve 21, 31, and so on.
    enum class Question : uint8_t {
        RemoveOne,
        RemoveMany, // `count`
        DeleteOne,
        DeleteMany, // `count`
    };

    enum class Note : uint8_t {
        // adding them again needs the torrent files or magnet links
        AddAgainOne,
        AddAgainMany,

        // not finished downloading
        IncompleteThis,
        IncompleteThese,
        IncompleteOneOfThese,
        IncompleteSomeOfThese,

        // connected to peers
        ConnectedThis,
        ConnectedThese,
        ConnectedOneOfThese,
        ConnectedSomeOfThese,
    };

    using Notes = small::max_size_vector<Note, 2>;

    std::vector<tr_sha1_digest_t> hashes; // the torrents being removed, in id order, for `Session::remove_torrents()`
    Question question = {};
    Notes notes; // one or two, one per line

    [[nodiscard]] constexpr size_t count() const noexcept
    {
        return std::size(hashes);
    }

    [[nodiscard]] bool operator==(RemovePrompt const&) const noexcept = default;
};

// nullopt if `torrents` holds none of `ids` with a known hash. A repeated id counts once.
// The notes, by the first case that fits:
// - none is incomplete or connected: what adding them again needs;
// - all are incomplete: that they are;
// - all are connected: that they are;
// - otherwise: how many are connected, then how many are incomplete, skipping a zero.
[[nodiscard]] std::optional<RemovePrompt> remove_prompt(
    TorrentList const& torrents,
    std::span<tr_torrent_id_t const> ids,
    bool delete_files);

} // namespace tr::app
