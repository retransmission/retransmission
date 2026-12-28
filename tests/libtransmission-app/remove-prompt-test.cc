// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint> // int64_t
#include <ctime> // time_t
#include <initializer_list>
#include <optional>
#include <ostream>
#include <string>
#include <utility> // std::move
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/crypto-utils.h> // tr_sha1_from_string()
#include <libtransmission/digest.h>
#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_torrent_id_t
#include <libtransmission/variant.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/remove-prompt.h"
#include "libtransmission-app/torrent-list.h"

#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using tr::app::RemovePrompt;
using Note = RemovePrompt::Note;
using Notes = RemovePrompt::Notes;
using Question = RemovePrompt::Question;

namespace tr::app
{
// so failures print the prompt instead of its bytes
// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(RemovePrompt const& prompt, std::ostream* os)
{
    *os << "{ count " << prompt.count() << ", question " << static_cast<int>(prompt.question) << ", notes";
    for (auto const note : prompt.notes) {
        *os << ' ' << static_cast<int>(note);
    }
    *os << " }";
}
} // namespace tr::app

namespace
{

// the info hash of a listed torrent: its id, in hex
[[nodiscard]] std::string hash_string_of(tr_torrent_id_t const id)
{
    return fmt::format("{:040x}", id);
}

[[nodiscard]] tr_sha1_digest_t hash_of(tr_torrent_id_t const id)
{
    return tr_sha1_from_string(hash_string_of(id)).value_or(tr_sha1_digest_t{});
}

// a torrent in the list
struct Spec {
    tr_torrent_id_t id = 0;
    bool incomplete = false;
    bool connected = false;
    bool magnet = false; // still fetching its metadata
};

class AppRemovePromptTest : public TransmissionTest
{
protected:
    void set_torrents(std::initializer_list<Spec> const specs)
    {
        auto rows = tr_variant::Vector{};
        for (auto const& spec : specs) {
            rows.emplace_back(make_row(
                spec.id,
                kv(TR_KEY_hash_string, hash_string_of(spec.id)),
                kv(TR_KEY_left_until_done, int64_t{ spec.incomplete ? 1 : 0 }),
                kv(TR_KEY_metadata_percent_complete, spec.magnet ? 0.0 : 1.0),
                kv(TR_KEY_peers_connected, int64_t{ spec.connected ? 1 : 0 })));
        }
        list_.update(make_args(std::move(rows)), tr::app::TorrentList::Coverage::Complete, time_t{ 1 });
    }

    [[nodiscard]] std::optional<RemovePrompt> prompt(std::vector<tr_torrent_id_t> const& ids, bool const delete_files = false)
        const
    {
        return tr::app::remove_prompt(list_, ids, delete_files);
    }

    // the notes when removing every torrent in `specs`
    [[nodiscard]] Notes notes_for(std::initializer_list<Spec> const specs)
    {
        set_torrents(specs);

        auto ids = std::vector<tr_torrent_id_t>{};
        for (auto const& spec : specs) {
            ids.emplace_back(spec.id);
        }

        auto const result = prompt(ids);
        return result ? result->notes : Notes{};
    }

    tr::app::Prefs prefs_;
    tr::app::TorrentList list_{ prefs_ };
};

} // namespace

TEST_F(AppRemovePromptTest, promptsForNothingWithoutTorrents)
{
    set_torrents({ { .id = 1 } });

    EXPECT_FALSE(prompt({}));
    EXPECT_FALSE(prompt({ 2, 3 }));
}

TEST_F(AppRemovePromptTest, skipsListedTorrentsWithoutAKnownHash)
{
    list_.update(make_args(make_list(make_row(1))), tr::app::TorrentList::Coverage::Complete, time_t{ 1 });

    EXPECT_FALSE(prompt({ 1 }));
}

TEST_F(AppRemovePromptTest, countsOnlyTorrentsInTheList)
{
    set_torrents({ { .id = 1 }, { .id = 2 } });

    auto const result = prompt({ 1, 2, 3 });
    ASSERT_TRUE(result);
    EXPECT_EQ(2U, result->count());
}

// the user answers later, when a restarted daemon may have given these ids to other torrents
TEST_F(AppRemovePromptTest, namesTheListedTorrentsByHash)
{
    set_torrents({ { .id = 1 }, { .id = 2 }, { .id = 5 } });

    auto const result = prompt({ 1, 3, 5 });
    ASSERT_TRUE(result);
    EXPECT_EQ((std::vector{ hash_of(1), hash_of(5) }), result->hashes);
}

TEST_F(AppRemovePromptTest, asksByActionAndCount)
{
    set_torrents({ { .id = 1 }, { .id = 2 } });

    auto expected = RemovePrompt{ .hashes = { hash_of(1) }, .question = Question::RemoveOne, .notes = { Note::AddAgainOne } };
    EXPECT_EQ(expected, prompt({ 1 }, false));

    expected.question = Question::DeleteOne;
    EXPECT_EQ(expected, prompt({ 1 }, true));

    expected = RemovePrompt{ .hashes = { hash_of(1), hash_of(2) },
                             .question = Question::RemoveMany,
                             .notes = { Note::AddAgainMany } };
    EXPECT_EQ(expected, prompt({ 1, 2 }, false));

    expected.question = Question::DeleteMany;
    EXPECT_EQ(expected, prompt({ 1, 2 }, true));
}

TEST_F(AppRemovePromptTest, notesOneTorrent)
{
    EXPECT_EQ(Notes{ Note::AddAgainOne }, notes_for({ { .id = 1 } }));
    EXPECT_EQ(Notes{ Note::IncompleteThis }, notes_for({ { .id = 1, .incomplete = true } }));
    EXPECT_EQ(Notes{ Note::ConnectedThis }, notes_for({ { .id = 1, .connected = true } }));
}

// nothing is left to download, but only because the size isn't known yet
TEST_F(AppRemovePromptTest, aMagnetWithoutMetadataIsIncomplete)
{
    EXPECT_EQ(Notes{ Note::IncompleteThis }, notes_for({ { .id = 1, .magnet = true } }));
    EXPECT_EQ(Notes{ Note::IncompleteThese }, notes_for({ { .id = 1, .magnet = true }, { .id = 2, .incomplete = true } }));
}

TEST_F(AppRemovePromptTest, incompleteOutranksConnected)
{
    EXPECT_EQ(Notes{ Note::IncompleteThis }, notes_for({ { .id = 1, .incomplete = true, .connected = true } }));

    // every torrent is incomplete, so the connected one goes unmentioned
    EXPECT_EQ(
        Notes{ Note::IncompleteThese },
        notes_for({ { .id = 1, .incomplete = true, .connected = true }, { .id = 2, .incomplete = true } }));
}

TEST_F(AppRemovePromptTest, notesEveryTorrentAlike)
{
    EXPECT_EQ(Notes{ Note::AddAgainMany }, notes_for({ { .id = 1 }, { .id = 2 } }));
    EXPECT_EQ(Notes{ Note::IncompleteThese }, notes_for({ { .id = 1, .incomplete = true }, { .id = 2, .incomplete = true } }));
    EXPECT_EQ(Notes{ Note::ConnectedThese }, notes_for({ { .id = 1, .connected = true }, { .id = 2, .connected = true } }));
    EXPECT_EQ(
        Notes{ Note::ConnectedThese },
        notes_for({ { .id = 1, .connected = true }, { .id = 2, .incomplete = true, .connected = true } }))
        << "every torrent is connected, so the incomplete one goes unmentioned";
}

TEST_F(AppRemovePromptTest, notesConnectedThenIncomplete)
{
    EXPECT_EQ(
        (Notes{ Note::ConnectedOneOfThese, Note::IncompleteOneOfThese }),
        notes_for({ { .id = 1, .connected = true }, { .id = 2, .incomplete = true }, { .id = 3 } }));
    EXPECT_EQ(
        (Notes{ Note::ConnectedSomeOfThese, Note::IncompleteSomeOfThese }),
        notes_for(
            { { .id = 1, .connected = true },
              { .id = 2, .connected = true },
              { .id = 3, .incomplete = true },
              { .id = 4, .incomplete = true },
              { .id = 5 } }));
}

TEST_F(AppRemovePromptTest, skipsAZeroCount)
{
    EXPECT_EQ(Notes{ Note::ConnectedOneOfThese }, notes_for({ { .id = 1, .connected = true }, { .id = 2 } }));
    EXPECT_EQ(
        Notes{ Note::ConnectedSomeOfThese },
        notes_for({ { .id = 1, .connected = true }, { .id = 2, .connected = true }, { .id = 3 } }));
    EXPECT_EQ(Notes{ Note::IncompleteOneOfThese }, notes_for({ { .id = 1, .incomplete = true }, { .id = 2 } }));
    EXPECT_EQ(
        Notes{ Note::IncompleteSomeOfThese },
        notes_for({ { .id = 1, .incomplete = true }, { .id = 2, .incomplete = true }, { .id = 3 } }));
}
