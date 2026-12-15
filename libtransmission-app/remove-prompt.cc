// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/remove-prompt.h"

#include <cstddef> // size_t
#include <iterator> // std::size()
#include <optional>
#include <span>

#include "libtransmission/digest.h" // tr_sha1_digest_t
#include "libtransmission/types.h" // tr_torrent_id_t

#include "libtransmission-app/torrent-list.h"

namespace tr::app
{

std::optional<RemovePrompt> remove_prompt(
    TorrentList const& torrents,
    std::span<tr_torrent_id_t const> const ids,
    bool const delete_files)
{
    using Note = RemovePrompt::Note;
    using Question = RemovePrompt::Question;

    auto unique_ids = TorrentList::Ids(ids.begin(), ids.end());
    TorrentList::normalize(unique_ids);

    auto prompt = RemovePrompt{};
    prompt.hashes.reserve(std::size(unique_ids));
    auto incomplete = size_t{};
    auto connected = size_t{};
    for (auto const id : unique_ids) {
        auto const* const tor = torrents.find(id);
        if (tor == nullptr || tor->hash() == tr_sha1_digest_t{}) {
            continue;
        }
        prompt.hashes.push_back(tor->hash());
        incomplete += tor->is_done() ? 0U : 1U;
        connected += tor->peers_connected() != 0U ? 1U : 0U;
    }

    auto const count = prompt.count();
    if (count == 0U) {
        return {};
    }

    auto const one = count == 1U;

    if (delete_files) {
        prompt.question = one ? Question::DeleteOne : Question::DeleteMany;
    } else {
        prompt.question = one ? Question::RemoveOne : Question::RemoveMany;
    }

    if (incomplete == 0U && connected == 0U) {
        prompt.notes.push_back(one ? Note::AddAgainOne : Note::AddAgainMany);
    } else if (incomplete == count) {
        prompt.notes.push_back(one ? Note::IncompleteThis : Note::IncompleteThese);
    } else if (connected == count) {
        prompt.notes.push_back(one ? Note::ConnectedThis : Note::ConnectedThese);
    } else {
        if (connected != 0U) {
            prompt.notes.push_back(connected == 1U ? Note::ConnectedOneOfThese : Note::ConnectedSomeOfThese);
        }

        if (incomplete != 0U) {
            prompt.notes.push_back(incomplete == 1U ? Note::IncompleteOneOfThese : Note::IncompleteSomeOfThese);
        }
    }

    return prompt;
}

} // namespace tr::app
