// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cerrno> // ECANCELED
#include <chrono>
#include <cstddef> // size_t
#include <string>
#include <string_view>
#include <thread>
#include <tuple> // std::ignore
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/announce-list.h>
#include <libtransmission/file-utils.h> // tr_file_save()
#include <libtransmission/file.h>
#include <libtransmission/torrent-metainfo.h>

#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-creator.h"
#include "libtransmission-app/torrent-keys.h"

#include "../libtransmission/fake-timer.h"
#include "test-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;

using State = TorrentCreator::Progress::State;

// "<tier> <url>" for each tracker, in order
[[nodiscard]] std::vector<std::string> tiers_and_urls(tr_announce_list const& trackers)
{
    auto ret = std::vector<std::string>{};
    for (auto const& tracker : trackers) {
        ret.emplace_back(fmt::format("{:d} {:s}", tracker.tier, tracker.announce.sv()));
    }
    return ret;
}

// the default choices, with the .torrent going to `destination_dir`
[[nodiscard]] TorrentCreator::Choices choices_for(std::string destination_dir)
{
    auto choices = TorrentCreator::Choices{};
    choices.destination_dir = std::move(destination_dir);
    return choices;
}

void make_file(std::string const& filename, size_t const size = 1000U)
{
    ASSERT_TRUE(tr_sys_dir_create(tr_sys_path_dirname(filename), TR_SYS_DIR_CREATE_PARENTS, 0777));
    ASSERT_TRUE(tr_file_save(filename, std::string(size, 'x')));
}

// fires the poll timer of the `TorrentCreator` that `timer_maker` made a timer for, as a
// client's main loop would, until the creator's run ends
[[nodiscard]] TorrentCreator::Progress const& finish(TorrentCreator const& creator, tr::test::FakeTimerMaker const& timer_maker)
{
    auto const& timer = *timer_maker.timers().front();
    for (
        auto const deadline = std::chrono::steady_clock::now() + 10s;
        creator.progress().state == State::Hashing && std::chrono::steady_clock::now() < deadline;) {
        std::this_thread::sleep_for(1ms);
        timer.fire();
    }

    return creator.progress();
}

class AppTorrentCreatorTest : public SandboxedTest
{
protected:
    [[nodiscard]] std::string path(std::string_view const subpath) const
    {
        return fmt::format("{:s}/{:s}", sandbox_dir(), subpath);
    }

    tr::test::FakeTimerMaker timer_maker_;
};

} // namespace

TEST_F(AppTorrentCreatorTest, offersPieceSizesFrom16KiBTo256MiB)
{
    make_file(path("alpha"sv));
    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };

    // the default for a small torrent is the smallest
    EXPECT_EQ(TorrentCreator::MinPieceSizeExponent, creator.piece_size_exponent());
    EXPECT_EQ(16U * 1024U, creator.builder().piece_size());

    creator.set_piece_size_exponent(20);
    EXPECT_EQ(20, creator.piece_size_exponent());
    EXPECT_EQ(1024U * 1024U, creator.builder().piece_size());

    creator.set_piece_size_exponent(TorrentCreator::MaxPieceSizeExponent + 1);
    EXPECT_EQ(256U * 1024U * 1024U, creator.builder().piece_size());

    creator.set_piece_size_exponent(TorrentCreator::MinPieceSizeExponent - 1);
    EXPECT_EQ(16U * 1024U, creator.builder().piece_size());
}

TEST_F(AppTorrentCreatorTest, savesTheTorrentWithTheUsersChoices)
{
    make_file(path("data/My.Show.S01/e01.mkv"sv), 40000U);
    make_file(path("data/My.Show.S01/e02.mkv"sv), 30000U);
    ASSERT_TRUE(tr_sys_dir_create(path("out"sv), 0, 0777));

    auto creator = TorrentCreator{ path("data/My.Show.S01"sv), timer_maker_ };
    EXPECT_EQ(2U, creator.builder().file_count());
    EXPECT_EQ(70000U, creator.builder().total_size());
    EXPECT_FALSE(creator.start(
        {
            .destination_dir = path("out"sv),
            .trackers = "https://alpha.example/announce\n\nhttps://bravo.example/announce\n",
            .comment = "a comment",
            .source = "a source",
            .is_private = true,
        }));

    auto const& progress = finish(creator, timer_maker_);
    ASSERT_EQ(State::Saved, progress.state) << progress.error.message();
    EXPECT_EQ(1.0, progress.fraction);
    EXPECT_EQ(70000U, progress.bytes_hashed);

    // the name keeps every dot: it is the folder's
    auto metainfo = tr_torrent_metainfo{};
    ASSERT_TRUE(metainfo.parse_torrent_file(path("out/My.Show.S01.torrent"sv)));
    EXPECT_EQ("My.Show.S01"sv, metainfo.name());
    EXPECT_EQ(2U, metainfo.file_count());
    EXPECT_EQ("a comment"sv, metainfo.comment());
    EXPECT_EQ("a source"sv, metainfo.source());
    EXPECT_TRUE(metainfo.is_private());
    EXPECT_EQ(
        (std::vector<std::string>{ "0 https://alpha.example/announce", "1 https://bravo.example/announce" }),
        tiers_and_urls(metainfo.announce_list()));
}

TEST_F(AppTorrentCreatorTest, leavesOutAnEmptyCommentAndSource)
{
    make_file(path("alpha.iso"sv));

    auto creator = TorrentCreator{ path("alpha.iso"sv), timer_maker_ };
    EXPECT_FALSE(creator.start(choices_for(sandbox_dir())));
    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);

    // a file's extension stays in the name too
    auto metainfo = tr_torrent_metainfo{};
    ASSERT_TRUE(metainfo.parse_torrent_file(path("alpha.iso.torrent"sv)));
    EXPECT_EQ(""sv, metainfo.comment());
    EXPECT_EQ(""sv, metainfo.source());
    EXPECT_FALSE(metainfo.is_private());
    EXPECT_TRUE(std::empty(metainfo.announce_list()));
}

TEST_F(AppTorrentCreatorTest, pollsUntilTheRunEnds)
{
    make_file(path("alpha"sv));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    auto const& timer = *timer_maker_.timers().front();
    EXPECT_FALSE(timer.isRunning());

    auto changes = 0;
    auto const connection = creator.progress_changed.connect_scoped([&changes] { ++changes; });

    EXPECT_FALSE(creator.start(choices_for(sandbox_dir())));
    EXPECT_TRUE(timer.isRunning());
    EXPECT_TRUE(timer.is_repeating());
    EXPECT_EQ(TorrentCreator::PollInterval, timer.interval());

    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);
    EXPECT_FALSE(timer.isRunning());
    EXPECT_LE(1, changes);
}

TEST_F(AppTorrentCreatorTest, startsNothingWithABadTracker)
{
    make_file(path("alpha"sv));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    auto choices = choices_for(sandbox_dir());
    choices.trackers = "https://alpha.example/announce\nbravo\n";
    EXPECT_EQ(
        (tr_announce_list::ParseError{ .line = 2U, .kind = tr_announce_list::ParseError::Kind::NotATracker, .url = "bravo" }),
        creator.start(choices));
    EXPECT_FALSE(timer_maker_.timers().front()->isRunning());
    EXPECT_FALSE(tr_sys_path_exists(path("alpha.torrent"sv)));
}

TEST_F(AppTorrentCreatorTest, aSecondStartReplacesTheFirstRun)
{
    make_file(path("alpha"sv), 4U * 1024U * 1024U);
    ASSERT_TRUE(tr_sys_dir_create(path("first"sv), 0, 0777));
    ASSERT_TRUE(tr_sys_dir_create(path("second"sv), 0, 0777));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    EXPECT_FALSE(creator.start(choices_for(path("first"sv))));
    EXPECT_FALSE(creator.start(choices_for(path("second"sv))));
    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);
    EXPECT_TRUE(tr_sys_path_exists(path("second/alpha.torrent"sv)));
    EXPECT_FALSE(tr_sys_path_exists(path("first/alpha.torrent"sv)));
}

TEST_F(AppTorrentCreatorTest, aCancelledRunSavesNothing)
{
    make_file(path("alpha"sv));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    EXPECT_FALSE(creator.start(choices_for(sandbox_dir())));

    // long enough for the worker to finish first: a cancel that comes too late for it still counts
    std::this_thread::sleep_for(50ms);
    creator.cancel();

    auto const& progress = finish(creator, timer_maker_);
    EXPECT_EQ(State::Failed, progress.state);
    EXPECT_EQ(ECANCELED, progress.error.code());
    EXPECT_FALSE(tr_sys_path_exists(path("alpha.torrent"sv)));
}

TEST_F(AppTorrentCreatorTest, failsWhenTheDataIsEmpty)
{
    make_file(path("alpha"sv), 0U);

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    EXPECT_EQ(0U, creator.builder().piece_count());
    EXPECT_FALSE(creator.start(choices_for(sandbox_dir())));

    auto const& progress = finish(creator, timer_maker_);
    EXPECT_EQ(State::Failed, progress.state);
    EXPECT_TRUE(progress.error);
    EXPECT_FALSE(tr_sys_path_exists(path("alpha.torrent"sv)));
}

TEST_F(AppTorrentCreatorTest, failsWhenTheTorrentCanNotBeSaved)
{
    make_file(path("alpha"sv));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    EXPECT_FALSE(creator.start(choices_for(path("missing"sv))));

    auto const& progress = finish(creator, timer_maker_);
    EXPECT_EQ(State::Failed, progress.state);
    EXPECT_TRUE(progress.error);
    EXPECT_NE(ECANCELED, progress.error.code());
}

using AppTorrentCreatorSeedTest = EmbeddedRpcSessionTest<TypedSession>;

// The new torrent is seeded from the data it was made from, so only a session on this machine can.
TEST_F(AppTorrentCreatorSeedTest, seedsOnlyASavedTorrentOnThisMachine)
{
    make_file(fmt::format("{:s}/alpha", sandbox_dir()));

    auto timer_maker = tr::test::FakeTimerMaker{};
    auto creator = TorrentCreator{ fmt::format("{:s}/alpha", sandbox_dir()), timer_maker };
    session_.set_session_type(Session::Type::Embedded);
    EXPECT_FALSE(creator.can_seed(session_)); // nothing saved yet

    EXPECT_FALSE(creator.start(choices_for(sandbox_dir())));
    ASSERT_EQ(State::Saved, finish(creator, timer_maker).state);
    EXPECT_TRUE(creator.can_seed(session_));

    session_.set_session_type(Session::Type::Local);
    EXPECT_TRUE(creator.can_seed(session_));

    session_.set_session_type(Session::Type::Remote);
    EXPECT_FALSE(creator.can_seed(session_));

    session_.set_session_type({});
    EXPECT_FALSE(creator.can_seed(session_));

    // a seed() from a client that checked before the type changed adds nothing
    creator.seed(session_);
    session_.refresh_all_torrents(TorrentKeySet::MainStats);
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    EXPECT_EQ(0U, session_.torrents().size());
}

TEST_F(AppTorrentCreatorSeedTest, seedsFromTheDataItWasMadeFrom)
{
    auto const data_dir = fmt::format("{:s}/data", sandbox_dir());
    make_file(fmt::format("{:s}/alpha", data_dir));

    auto timer_maker = tr::test::FakeTimerMaker{};
    auto creator = TorrentCreator{ fmt::format("{:s}/alpha", data_dir), timer_maker };
    EXPECT_FALSE(creator.start(choices_for(sandbox_dir())));
    ASSERT_EQ(State::Saved, finish(creator, timer_maker).state);

    session_.set_session_type(Session::Type::Local);
    ASSERT_TRUE(creator.can_seed(session_));

    creator.seed(session_);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U && session_.torrents()[0].has_name(); }));
    EXPECT_EQ("alpha"sv, session_.torrents()[0].name());
    EXPECT_EQ(data_dir, session_.torrents()[0].download_dir());
    EXPECT_TRUE(tr_sys_path_exists(fmt::format("{:s}/alpha.torrent", sandbox_dir())));
}
