// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cerrno> // ECANCELED, EEXIST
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
#include <libtransmission/quark.h>
#include <libtransmission/torrent-metainfo.h>
#include <libtransmission/transmission.h> // tr::platform::get_home_dir()
#include <libtransmission/values.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-creator.h"
#include "libtransmission-app/torrent-keys.h"

#include "../libtransmission/fake-timer.h"
#include "session-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;

using State = TorrentCreator::Progress::State;

// the default choices, with the .torrent going to `destination_dir`
[[nodiscard]] constexpr TorrentCreator::Choices choices_for(std::string destination_dir) noexcept
{
    auto choices = TorrentCreator::Choices{};
    choices.destination_dir = std::move(destination_dir);
    return choices;
}

[[nodiscard]] bool make_file(std::string const& filename, size_t const size = 1000U)
{
    return tr_sys_dir_create(tr_sys_path_dirname(filename), TR_SYS_DIR_CREATE_PARENTS, 0777) &&
        tr_file_save(filename, std::string(size, 'x'));
}

// fires the poll timer of the `TorrentCreator` that `timer_maker` made a timer for, as a
// client's main loop would, until the creator's run ends
[[nodiscard]] TorrentCreator::Progress const& finish(TorrentCreator const& creator, tr::test::FakeTimerMaker const& timer_maker)
{
    auto const& timer = *timer_maker.timers().front();
    for (
        auto const deadline = std::chrono::steady_clock::now() + 10s;
        creator.progress().state == State::Hashing && timer.isRunning() && std::chrono::steady_clock::now() < deadline;) {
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
    Prefs prefs_;
};

} // namespace

TEST_F(AppTorrentCreatorTest, offersTheLastFolderUsedElseTheDesktopElseHome)
{
    auto const desktop = path("Desktop"sv);

    // before any run: the Desktop if it exists, else home
    EXPECT_EQ(tr::platform::get_home_dir(), TorrentCreator::destination_dir(prefs_, desktop));
    EXPECT_EQ(tr::platform::get_home_dir(), TorrentCreator::destination_dir(prefs_, ""sv));
    ASSERT_TRUE(tr_sys_dir_create(desktop, 0, 0777));
    EXPECT_EQ(desktop, TorrentCreator::destination_dir(prefs_, desktop));

    // once a run starts: its folder
    ASSERT_TRUE(make_file(path("alpha"sv)));
    ASSERT_TRUE(tr_sys_dir_create(path("out"sv), 0, 0777));
    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    EXPECT_FALSE(creator.start(choices_for(path("out"sv)), prefs_));
    EXPECT_EQ(path("out"sv), TorrentCreator::destination_dir(prefs_, desktop));

    // unless that folder is gone
    prefs_.set(TR_KEY_new_torrent_dialog_dir, path("gone"sv));
    EXPECT_EQ(desktop, TorrentCreator::destination_dir(prefs_, desktop));
}

TEST_F(AppTorrentCreatorTest, sharesARegularFileOrAFolder)
{
    ASSERT_TRUE(make_file(path("data/alpha"sv)));

    EXPECT_EQ(TorrentCreator::DataKind::File, TorrentCreator::data_kind(path("data/alpha"sv)));
    EXPECT_EQ(TorrentCreator::DataKind::Folder, TorrentCreator::data_kind(path("data"sv)));
    EXPECT_FALSE(TorrentCreator::data_kind(path("missing"sv)));
    EXPECT_FALSE(TorrentCreator::data_kind(""sv));
}

TEST_F(AppTorrentCreatorTest, closesTheDialogOnlyAfterASave)
{
    ASSERT_TRUE(make_file(path("alpha"sv)));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    EXPECT_FALSE(creator.should_close_dialog());

    // after a failure, the dialog stays open to try again
    EXPECT_FALSE(creator.start(choices_for(path("missing"sv)), prefs_));
    ASSERT_EQ(State::Failed, finish(creator, timer_maker_).state);
    EXPECT_FALSE(creator.should_close_dialog());

    EXPECT_FALSE(creator.start(choices_for(sandbox_dir()), prefs_));
    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);
    EXPECT_TRUE(creator.should_close_dialog());
}

TEST_F(AppTorrentCreatorTest, offersPieceSizesFrom16KiBTo256MiB)
{
    ASSERT_TRUE(make_file(path("alpha"sv)));
    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };

    EXPECT_EQ(State::Idle, creator.progress().state);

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
    ASSERT_TRUE(make_file(path("data/My.Show.S01/e01.mkv"sv), 40000U));
    ASSERT_TRUE(make_file(path("data/My.Show.S01/e02.mkv"sv), 30000U));
    ASSERT_TRUE(tr_sys_dir_create(path("out"sv), 0, 0777));

    auto creator = TorrentCreator{ path("data/My.Show.S01"sv), timer_maker_ };
    EXPECT_EQ(2U, creator.builder().file_count());
    EXPECT_EQ(70000U, creator.builder().total_size());
    EXPECT_EQ(State::Idle, creator.progress().state);

    auto constexpr Trackers = "https://alpha.example/announce\n\nhttps://bravo.example/announce\n"sv;
    EXPECT_FALSE(creator.start(
        {
            .destination_dir = path("out"sv),
            .trackers = std::string{ Trackers },
            .comment = "a comment",
            .source = "a source",
            .is_private = true,
        },
        prefs_));

    auto const& progress = finish(creator, timer_maker_);
    ASSERT_EQ(State::Saved, progress.state) << progress.error.message();
    EXPECT_EQ(tr::Values::Percent(1U, 1U), progress.percent);
    EXPECT_EQ(70000U, progress.bytes_hashed);

    // cancelling after saving leaves the saved run alone
    creator.cancel();
    EXPECT_EQ(State::Saved, creator.progress().state);

    // the name keeps every dot: it is the folder's
    auto metainfo = tr_torrent_metainfo{};
    ASSERT_TRUE(metainfo.parse_torrent_file(path("out/My.Show.S01.torrent"sv)));
    EXPECT_EQ("My.Show.S01"sv, metainfo.name());
    EXPECT_EQ(2U, metainfo.file_count());
    EXPECT_EQ("a comment"sv, metainfo.comment());
    EXPECT_EQ("a source"sv, metainfo.source());
    EXPECT_TRUE(metainfo.is_private());
    EXPECT_EQ(Trackers, metainfo.announce_list().to_string());
}

TEST_F(AppTorrentCreatorTest, leavesOutAnEmptyCommentAndSource)
{
    ASSERT_TRUE(make_file(path("alpha.iso"sv)));

    auto creator = TorrentCreator{ path("alpha.iso"sv), timer_maker_ };
    // a trailing separator on `destination_dir` still saves cleanly
    EXPECT_FALSE(creator.start(choices_for(fmt::format("{:s}/", sandbox_dir())), prefs_));
    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);

    // a file's extension stays in the name too
    auto metainfo = tr_torrent_metainfo{};
    ASSERT_TRUE(metainfo.parse_torrent_file(path("alpha.iso.torrent"sv)));
    EXPECT_EQ(""sv, metainfo.comment());
    EXPECT_EQ(""sv, metainfo.source());
    EXPECT_FALSE(metainfo.is_private());
    EXPECT_TRUE(std::empty(metainfo.announce_list()));

#ifndef _WIN32
    // on POSIX a trailing backslash is part of the folder name, not a path separator
    auto const backslash_dir = path("out\\"sv);
    ASSERT_TRUE(tr_sys_dir_create(backslash_dir, 0, 0777));
    EXPECT_FALSE(creator.start(choices_for(backslash_dir), prefs_));
    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);
    EXPECT_TRUE(tr_sys_path_exists(fmt::format("{:s}/alpha.iso.torrent", backslash_dir)));
#endif
}

TEST_F(AppTorrentCreatorTest, pollsUntilTheRunEnds)
{
    ASSERT_TRUE(make_file(path("alpha"sv)));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    auto const& timer = *timer_maker_.timers().front();
    EXPECT_FALSE(timer.isRunning());

    auto states = std::vector<State>{};
    auto const connection = creator.progress_changed.connect_scoped([&] { states.push_back(creator.progress().state); });

    EXPECT_FALSE(creator.start(choices_for(sandbox_dir()), prefs_));
    EXPECT_TRUE(timer.isRunning());
    EXPECT_TRUE(timer.is_repeating());
    EXPECT_EQ(TorrentCreator::PollInterval, timer.interval());
    ASSERT_FALSE(std::empty(states));
    EXPECT_EQ(State::Hashing, states.front());

    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);
    EXPECT_FALSE(timer.isRunning());
    EXPECT_EQ(State::Saved, states.back());
}

TEST_F(AppTorrentCreatorTest, startsNothingWithABadTracker)
{
    ASSERT_TRUE(make_file(path("alpha"sv)));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    auto choices = choices_for(sandbox_dir());
    choices.trackers = "https://alpha.example/announce\nbravo\n";
    EXPECT_EQ(
        (tr_announce_list::ParseError{
            .line = 2U,
            .kind = tr_announce_list::ParseError::Kind::NotATracker,
            .url = "bravo",
            .offset = 31U,
        }),
        creator.start(choices, prefs_));
    EXPECT_EQ(State::Idle, creator.progress().state);
    EXPECT_FALSE(timer_maker_.timers().front()->isRunning());
    EXPECT_FALSE(tr_sys_path_exists(path("alpha.torrent"sv)));
    EXPECT_EQ(""sv, (prefs_.get<std::string, TR_KEY_new_torrent_dialog_dir>()));
}

TEST_F(AppTorrentCreatorTest, aSecondStartReplacesTheFirstRun)
{
    ASSERT_TRUE(make_file(path("alpha"sv), 4ZU * 1024U * 1024U));
    ASSERT_TRUE(tr_sys_dir_create(path("first"sv), 0, 0777));
    ASSERT_TRUE(tr_sys_dir_create(path("second"sv), 0, 0777));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    EXPECT_FALSE(creator.start(choices_for(path("first"sv)), prefs_));
    EXPECT_FALSE(creator.start(choices_for(path("second"sv)), prefs_));
    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);
    EXPECT_TRUE(tr_sys_path_exists(path("second/alpha.torrent"sv)));
    EXPECT_FALSE(tr_sys_path_exists(path("first/alpha.torrent"sv)));

    // starting again after saving notifies observers of the reset back to Hashing
    auto observed = State::Idle;
    auto const connection = creator.progress_changed.connect_scoped([&] { observed = creator.progress().state; });
    EXPECT_FALSE(creator.start(choices_for(path("first"sv)), prefs_));
    EXPECT_EQ(State::Hashing, observed);
    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);
    EXPECT_EQ(State::Saved, observed);
    EXPECT_TRUE(tr_sys_path_exists(path("first/alpha.torrent"sv)));
}

TEST_F(AppTorrentCreatorTest, changingPieceSizeWhileHashingCancelsTheRun)
{
    ASSERT_TRUE(make_file(path("alpha"sv), 4ZU * 1024U * 1024U));
    ASSERT_TRUE(tr_sys_dir_create(path("first"sv), 0, 0777));
    ASSERT_TRUE(tr_sys_dir_create(path("second"sv), 0, 0777));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    auto const& timer = *timer_maker_.timers().front();
    auto const initial_exp = creator.piece_size_exponent();

    // re-setting the same piece size leaves an active run alone
    EXPECT_FALSE(creator.start(choices_for(path("first"sv)), prefs_));
    creator.set_piece_size_exponent(initial_exp);
    ASSERT_EQ(State::Saved, finish(creator, timer_maker_).state);
    EXPECT_TRUE(tr_sys_path_exists(path("first/alpha.torrent"sv)));

    // changing it after saving returns to Idle so `seed()` cannot add a stale torrent
    auto observed = State::Saved;
    auto const connection = creator.progress_changed.connect_scoped([&] { observed = creator.progress().state; });
    creator.set_piece_size_exponent(initial_exp + 1);
    EXPECT_EQ(initial_exp + 1, creator.piece_size_exponent());
    EXPECT_EQ(State::Idle, creator.progress().state);
    EXPECT_EQ(State::Idle, observed);

    // changing it while hashing cancels the in-flight run so it never saves hashes against the wrong piece size
    EXPECT_FALSE(creator.start(choices_for(path("second"sv)), prefs_));
    creator.set_piece_size_exponent(initial_exp + 2);
    EXPECT_EQ(initial_exp + 2, creator.piece_size_exponent());

    auto const& progress = finish(creator, timer_maker_);
    EXPECT_EQ(State::Failed, progress.state);
    EXPECT_EQ(ECANCELED, progress.error.code());
    EXPECT_FALSE(timer.isRunning());
    EXPECT_FALSE(tr_sys_path_exists(path("second/alpha.torrent"sv)));
}

TEST_F(AppTorrentCreatorTest, aCancelledRunSavesNothing)
{
    ASSERT_TRUE(make_file(path("alpha"sv)));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    auto const& timer = *timer_maker_.timers().front();

    // cancelling before start is a no-op
    creator.cancel();
    EXPECT_EQ(State::Idle, creator.progress().state);

    EXPECT_FALSE(creator.start(choices_for(sandbox_dir()), prefs_));

    // long enough for the worker to finish first: a cancel that comes too late for it still counts
    std::this_thread::sleep_for(50ms);
    creator.cancel();

    auto const& progress = finish(creator, timer_maker_);
    EXPECT_EQ(State::Failed, progress.state);
    EXPECT_EQ(ECANCELED, progress.error.code());
    EXPECT_EQ(0U, progress.bytes_hashed);
    EXPECT_FALSE(timer.isRunning());
    EXPECT_FALSE(tr_sys_path_exists(path("alpha.torrent"sv)));
    EXPECT_FALSE(creator.should_close_dialog());
}

TEST_F(AppTorrentCreatorTest, failsWhenTheDataIsEmpty)
{
    ASSERT_TRUE(make_file(path("alpha"sv), 0U));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    EXPECT_EQ(0U, creator.builder().piece_count());
    EXPECT_FALSE(creator.start(choices_for(sandbox_dir()), prefs_));

    auto const& progress = finish(creator, timer_maker_);
    EXPECT_EQ(State::Failed, progress.state);
    EXPECT_TRUE(progress.error);
    EXPECT_EQ(0U, progress.bytes_hashed);
    EXPECT_FALSE(timer_maker_.timers().front()->isRunning());
    EXPECT_FALSE(tr_sys_path_exists(path("alpha.torrent"sv)));

    // cancelling before the first poll still reports ECANCELED even when the worker failed first
    EXPECT_FALSE(creator.start(choices_for(sandbox_dir()), prefs_));
    std::this_thread::sleep_for(50ms);
    creator.cancel();
    auto const& cancelled = finish(creator, timer_maker_);
    EXPECT_EQ(State::Failed, cancelled.state);
    EXPECT_EQ(ECANCELED, cancelled.error.code());
}

TEST_F(AppTorrentCreatorTest, failsWhenTheTorrentCanNotBeSaved)
{
    ASSERT_TRUE(make_file(path("alpha"sv)));

    auto creator = TorrentCreator{ path("alpha"sv), timer_maker_ };
    EXPECT_FALSE(creator.start(choices_for(path("missing"sv)), prefs_));

    auto const& progress = finish(creator, timer_maker_);
    EXPECT_EQ(State::Failed, progress.state);
    EXPECT_TRUE(progress.error);
    EXPECT_NE(ECANCELED, progress.error.code());
    EXPECT_EQ(1000U, progress.bytes_hashed);
    EXPECT_FALSE(timer_maker_.timers().front()->isRunning());
}

TEST_F(AppTorrentCreatorTest, neverOverwritesAFileItShares)
{
    ASSERT_TRUE(make_file(path("data/alpha"sv)));
    auto const own_torrent = path("data/data.torrent"sv);

    // nothing to overwrite yet, nor when the same dialog tries again: this torrent doesn't share its own file
    auto first = TorrentCreator{ path("data"sv), timer_maker_ };
    for (auto i = 0; i < 2; ++i) {
        EXPECT_FALSE(first.start(choices_for(path("data"sv)), prefs_));
        ASSERT_EQ(State::Saved, finish(first, timer_maker_).state);
    }
    auto const info = tr_sys_path_get_info(own_torrent);
    ASSERT_TRUE(info);

    auto timer_maker = tr::test::FakeTimerMaker{};
    auto second = TorrentCreator{ path("data"sv), timer_maker };
    ASSERT_EQ(2U, second.builder().file_count());
    auto n_changes = 0;
    auto const connection = second.progress_changed.connect_scoped([&n_changes] { ++n_changes; });
    EXPECT_FALSE(second.start(choices_for(path("data"sv)), prefs_));
    EXPECT_EQ(State::Failed, second.progress().state);
    EXPECT_EQ(EEXIST, second.progress().error.code());
    EXPECT_EQ(1, n_changes);
    EXPECT_FALSE(timer_maker.timers().front()->isRunning());
    EXPECT_FALSE(second.should_close_dialog());
    EXPECT_EQ(info->size, tr_sys_path_get_info(own_torrent)->size);

    // any other .torrent there is replaced
    ASSERT_TRUE(make_file(path("data.torrent"sv)));
    EXPECT_FALSE(second.start(choices_for(sandbox_dir()), prefs_));
    ASSERT_EQ(State::Saved, finish(second, timer_maker).state);
    EXPECT_TRUE(tr_torrent_metainfo{}.parse_torrent_file(path("data.torrent"sv)));
}

using AppTorrentCreatorSeedTest = EmbeddedRpcSessionTest<TypedSession>;

// The new torrent is seeded from the data it was made from, so only a session on this machine can.
TEST_F(AppTorrentCreatorSeedTest, seedsOnlyASavedTorrentOnThisMachine)
{
    ASSERT_TRUE(make_file(fmt::format("{:s}/alpha", sandbox_dir())));

    auto timer_maker = tr::test::FakeTimerMaker{};
    auto creator = TorrentCreator{ fmt::format("{:s}/alpha", sandbox_dir()), timer_maker };
    session_.set_session_type(Session::Type::Embedded);
    EXPECT_FALSE(creator.can_seed(session_)); // nothing saved yet

    EXPECT_FALSE(creator.start(choices_for(sandbox_dir()), prefs_));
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
    ASSERT_TRUE(make_file(fmt::format("{:s}/alpha", data_dir)));

    auto timer_maker = tr::test::FakeTimerMaker{};
    auto creator = TorrentCreator{ fmt::format("{:s}/alpha", data_dir), timer_maker };
    EXPECT_FALSE(creator.start(choices_for(sandbox_dir()), prefs_));
    ASSERT_EQ(State::Saved, finish(creator, timer_maker).state);

    session_.set_session_type(Session::Type::Local);
    ASSERT_TRUE(creator.can_seed(session_));

    creator.seed(session_);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U && session_.torrents()[0].has_name(); }));
    EXPECT_EQ("alpha"sv, session_.torrents()[0].name());
    EXPECT_EQ(data_dir, session_.torrents()[0].download_dir());
    EXPECT_TRUE(tr_sys_path_exists(fmt::format("{:s}/alpha.torrent", sandbox_dir())));
}
