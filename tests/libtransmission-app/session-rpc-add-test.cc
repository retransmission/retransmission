// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <filesystem>

#include "session-test-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;
using namespace app_session_test;

TEST_F(AppSessionRpcTest, addTorrentListsTheNewTorrent)
{
    session_.add_torrent(AddData{ copy_asset(Arch) });
    EXPECT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U && session_.torrents()[0].has_name(); }));
}

TEST_F(AppSessionRpcTest, addTorrentDisposesOfTheSourceFileOnceAdded)
{
    struct LocalTest {
        std::string_view asset;
        bool trash_source;
        bool from_watch_dir;
        bool source_stays;
        bool renamed;
    };

    static constexpr auto Tests = std::to_array<LocalTest>({
        { .asset = Debian, .trash_source = false, .from_watch_dir = false, .source_stays = true, .renamed = false },
        { .asset = Arch, .trash_source = true, .from_watch_dir = false, .source_stays = false, .renamed = false },
        { .asset = Gimp, .trash_source = false, .from_watch_dir = true, .source_stays = false, .renamed = true },
        { .asset = "ubuntu-20.04.4-desktop-amd64.iso.torrent"sv,
          .trash_source = true,
          .from_watch_dir = true,
          .source_stays = false,
          .renamed = false },
    });

    auto n_listed = size_t{};
    for (auto const& test : Tests) {
        auto add = AddData{ copy_asset(test.asset) };
        add.trash_source = test.trash_source;
        add.from_watch_dir = test.from_watch_dir;
        auto const source = add.source;

        session_.add_torrent(std::move(add));
        ++n_listed;
        ASSERT_TRUE(loop_.pump_until([this, n_listed] { return session_.torrents().size() == n_listed; }));

        EXPECT_EQ(test.source_stays, tr_sys_path_exists(source)) << test.asset;
        EXPECT_EQ(test.renamed, tr_sys_path_exists(fmt::format("{:s}.added", source))) << test.asset;
    }
}

TEST_F(AppSessionRpcTest, aCreatedTorrentKeepsItsFileAndSeedsItsData)
{
    prefs_.set(TR_KEY_trash_original_torrent_files, true);
    prefs_.set(TR_KEY_show_options_window, true);

    auto const source = copy_asset(Arch);
    auto const data_dir = fmt::format("{:s}/data", sandbox_dir());
    session_.add_created_torrent(source, fmt::format("{:s}/what-it-shares", data_dir));

    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U && session_.torrents()[0].has_name(); }));
    EXPECT_EQ(data_dir, session_.torrents()[0].download_dir());
    EXPECT_TRUE(tr_sys_path_exists(source));
    EXPECT_TRUE(std::empty(prompts_));
}

TEST_F(AppSessionRpcTest, aCreatedTorrentAnchorsARelativeTopPathWithoutFollowingItsLeafSymlink)
{
    auto const data_dir = fmt::format("{:s}/data", sandbox_dir());
    ASSERT_TRUE(tr_sys_dir_create(data_dir, TR_SYS_DIR_CREATE_PARENTS, 0777));

#ifndef _WIN32
    auto const top = fmt::format("{:s}/what-it-shares", data_dir);
    auto const target_dir = fmt::format("{:s}/elsewhere", sandbox_dir());
    ASSERT_TRUE(tr_sys_dir_create(target_dir, TR_SYS_DIR_CREATE_PARENTS, 0777));
    auto const target = fmt::format("{:s}/raw", target_dir);
    ASSERT_TRUE(tr_file_save(target, "data"sv));
    std::filesystem::create_symlink(target, top);
#endif

    auto const data_path = std::filesystem::path{ std::u8string{ std::begin(data_dir), std::end(data_dir) } };
    auto const relative_dir_u8 = std::filesystem::relative(data_path).generic_u8string();
    if (std::empty(relative_dir_u8)) {
        GTEST_SKIP() << "the sandbox has no path relative to the working directory";
    }

    auto const relative = fmt::format(
        "{:s}/what-it-shares",
        std::string{ std::begin(relative_dir_u8), std::end(relative_dir_u8) });

    session_.add_created_torrent(copy_asset(Arch), relative);

    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U && session_.torrents()[0].has_name(); }));
    auto const download_dir = session_.torrents()[0].download_dir().sv();
    EXPECT_FALSE(tr_sys_path_is_relative(download_dir));
    EXPECT_TRUE(tr_sys_path_is_same(data_dir, download_dir)) << download_dir;
}

TEST_F(AppSessionRpcTest, addTorrentReportsADuplicateAndDisposesOfItsSourceFile)
{
    add_and_list(Arch);
    auto const hash_string = std::string{ session_.torrents()[0].hash_string().sv() };

    auto add = AddData{ copy_asset(Arch, "again.torrent"sv) };
    add.trash_source = true;
    auto const source = add.source;
    session_.add_torrent(std::move(add));

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_));
    auto const& duplicates = reports_.front().duplicates;
    ASSERT_EQ(1U, std::size(duplicates));
    EXPECT_EQ(hash_string, duplicates.front().hash_string);
    EXPECT_EQ(std::string_view{ hash_string }.substr(0U, 7U), duplicates.front().short_hash());
    EXPECT_EQ("again"sv, duplicates.front().name);
    EXPECT_TRUE(std::empty(reports_.front().failed));
    EXPECT_FALSE(tr_sys_path_exists(source));
}

TEST_F(AppSessionRpcTest, aPromptedDuplicateIsReportedInsteadOfPrompting)
{
    add_and_list(Arch);

    prefs_.set(TR_KEY_trash_original_torrent_files, true);
    auto const source = copy_asset(Arch, "again.torrent"sv);
    session_.request_add(AddData{ source }, Session::AddPrompt::Always);

    EXPECT_TRUE(std::empty(prompts_));
    EXPECT_FALSE(tr_sys_path_exists(source));
    EXPECT_TRUE(std::empty(reports_)); // not inside the call

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    EXPECT_EQ(1U, std::size(reports_.front().duplicates));
}

// e.g. a user who opens several listed torrents at once
TEST_F(AppSessionRpcTest, aBurstOfPromptedDuplicatesMakesOneReport)
{
    add_and_list(Arch);
    add_and_list(Debian);

    session_.request_add(AddData{ copy_asset(Arch, "a.torrent"sv) }, Session::AddPrompt::Always);
    session_.request_add(AddData{ copy_asset(Debian, "b.torrent"sv) }, Session::AddPrompt::Always);
    loop_.drain();

    ASSERT_EQ(1U, std::size(reports_));
    EXPECT_EQ(2U, std::size(reports_.front().duplicates));
}

TEST_F(AppSessionRpcTest, aBatchOfRepliesMakesOneReport)
{
    add_and_list(Arch);
    add_and_list(Debian);

    session_.add_torrent(AddData{ copy_asset(Arch, "a.torrent"sv) });
    session_.add_torrent(AddData{ copy_asset(Debian, "b.torrent"sv) });
    session_.add_torrent(AddData{});
    loop_.drain();

    ASSERT_EQ(1U, std::size(reports_));
    EXPECT_EQ(2U, std::size(reports_.front().duplicates));
    EXPECT_EQ(1U, std::size(reports_.front().failed));
}

// e.g. a folder of files that was dropped twice
TEST_F(AppSessionRpcTest, aReportListsEachEntryOnceInNameOrder)
{
    add_and_list(Arch);
    add_and_list(Debian);

    // names that only sort this way if case is ignored, and one that differs from another only by case;
    // that pair needs two dirs, since macOS and Windows filesystems ignore case
    auto const zeta = copy_asset(Arch, "Zeta.torrent"sv);
    EXPECT_TRUE(tr_sys_dir_create(fmt::format("{:s}/other", sandbox_dir()), 0, 0700));
    auto const zeta_lower = copy_asset(Arch, "other/zeta.torrent"sv);
    auto const alpha = copy_asset(Debian, "alpha.torrent"sv);
    auto const upper = save_junk("B.torrent"sv);
    auto const lower = save_junk("a.torrent"sv);

    for (auto const& source : { zeta, upper, alpha, zeta_lower, lower, zeta, upper }) {
        session_.add_torrent(AddData{ source });
    }
    loop_.drain();

    ASSERT_EQ(1U, std::size(reports_));
    auto const& report = reports_.front();
    ASSERT_EQ(3U, std::size(report.duplicates));
    EXPECT_EQ("alpha"sv, report.duplicates[0].name);
    EXPECT_EQ("Zeta"sv, report.duplicates[1].name);
    EXPECT_EQ("zeta"sv, report.duplicates[2].name);
    ASSERT_EQ(2U, std::size(report.failed));
    EXPECT_EQ(lower, report.failed[0].name);
    EXPECT_EQ(upper, report.failed[1].name);
}

TEST_F(AppSessionRpcTest, aBatchOfWatchDirDuplicatesReportsNothing)
{
    add_and_list(Arch);
    add_and_list(Debian);

    auto sources = std::vector<std::string>{};
    for (auto const asset : { Arch, Debian }) {
        auto add = AddData{ sources.emplace_back(copy_asset(asset, fmt::format("again-{:s}", asset))) };
        add.from_watch_dir = true;
        session_.add_torrent(std::move(add));
    }
    loop_.drain();

    EXPECT_TRUE(std::empty(reports_));
    for (auto const& source : sources) {
        EXPECT_TRUE(tr_sys_path_exists(fmt::format("{:s}.added", source))) << source;
    }
}

TEST_F(AppSessionRpcTest, anAddFromBeforeAStopIsNotReported)
{
    add_and_list(Arch);

    session_.request_add(AddData{ copy_asset(Arch, "a.torrent"sv) }, Session::AddPrompt::Always); // a duplicate, dropped now
    session_.add_torrent(AddData{}); // a failure, replied to after the stop
    session_.stop();
    loop_.drain();

    EXPECT_TRUE(std::empty(reports_));

    // nor does it hold up or join the next batch: with no session, this add fails at once
    session_.add_torrent(AddData{});
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_));
    EXPECT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_TRUE(std::empty(reports_.front().duplicates));
}

TEST_F(AppSessionRpcTest, aPromptedWatchDirDuplicateIsNeitherReportedNorPrompted)
{
    add_and_list(Arch);

    prefs_.set(TR_KEY_trash_original_torrent_files, false);
    auto add = AddData{ copy_asset(Arch, "again.torrent"sv) };
    add.from_watch_dir = true;
    auto const source = add.source;
    session_.request_add(std::move(add), Session::AddPrompt::Always);
    loop_.drain();

    EXPECT_TRUE(std::empty(prompts_));
    EXPECT_TRUE(std::empty(reports_));
    EXPECT_FALSE(tr_sys_path_exists(source));
    EXPECT_TRUE(tr_sys_path_exists(fmt::format("{:s}.added", source)));
}

TEST_F(AppSessionRpcTest, addTorrentReportsWhatCanNotBeAdded)
{
    session_.add_torrent(AddData{});

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_EQ(RequestError::Kind::Refused, reports_.front().failed.front().error.kind);
    EXPECT_FALSE(std::empty(reports_.front().failed.front().error.message));
}

TEST_F(AppSessionRpcTest, aPromptedUrlIsFetchedByAnEmbeddedSession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    session_.request_add(AddData{ serve_asset(server, Arch) }, Session::AddPrompt::Always);

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(prompts_); }));
    auto const& prompted = std::get<AddData>(prompts_.front());
    EXPECT_EQ(AddData::Type::Metainfo, prompted.type);
    EXPECT_EQ(asset_contents(Arch), prompted.metainfo);
}

TEST_F(AppSessionRpcTest, resolveAddReturnsAFileUnchangedInsideTheCall)
{
    auto const add = AddData{ copy_asset(Arch) };
    resolve(add);

    ASSERT_TRUE(resolved_.has_value());
    ASSERT_TRUE(resolved_->has_value());
    EXPECT_EQ(AddData::Type::File, (*resolved_)->type);
    EXPECT_EQ(add.source, (*resolved_)->source);
    EXPECT_EQ(add.metainfo, (*resolved_)->metainfo);
}

TEST_F(AppSessionRpcTest, resolveAddFetchesAUrl)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    auto const url = serve_asset(server, Arch);
    resolve(AddData{ url });

    ASSERT_TRUE(loop_.pump_until([this] { return resolved_.has_value(); }));
    ASSERT_TRUE(resolved_->has_value());
    EXPECT_EQ(AddData::Type::Metainfo, (*resolved_)->type);
    EXPECT_EQ(asset_contents(Arch), (*resolved_)->metainfo);
    EXPECT_EQ(url, (*resolved_)->source);
}

TEST_F(AppSessionRpcTest, resolveAddDropsAListedTorrent)
{
    add_and_list(Arch);

    resolve(AddData{ copy_asset(Arch, "again.torrent"sv) });

    ASSERT_TRUE(resolved_.has_value());
    EXPECT_FALSE(resolved_->has_value());
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    EXPECT_EQ(1U, std::size(reports_.front().duplicates));
}

// e.g. a prompted URL that turns out to be a torrent the session has, opened along with a listed .torrent
TEST_F(AppSessionRpcTest, resolveAddReportsAFetchedTorrentThatIsListed)
{
    add_and_list(Arch);
    add_and_list(Debian);
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    auto const url = serve_asset(server, Arch);

    // dropped inside the call; its report must wait for the fetch that starts next
    session_.request_add(AddData{ copy_asset(Debian, "b.torrent"sv) }, Session::AddPrompt::Always);
    resolve(AddData{ url });

    ASSERT_TRUE(loop_.pump_until([this] { return resolved_.has_value(); }));
    EXPECT_FALSE(resolved_->has_value());
    loop_.drain();
    ASSERT_EQ(1U, std::size(reports_));
    EXPECT_EQ(2U, std::size(reports_.front().duplicates));
}

// e.g. a user who accepts the prompt while its URL is fetched, and whose add lists the torrent first
TEST_F(AppSessionRpcTest, resolveAddDropsAFetchNobodyWantsAnyMore)
{
    add_and_list(Arch);
    auto server = MockRpcServer{ /*advertise_tr5=*/true };

    resolve(AddData{ serve_asset(server, Arch) });
    wanted_.reset();

    ASSERT_TRUE(loop_.pump_until([&server] { return !std::empty(server.request_bodies()); }));
    loop_.drain(std::chrono::milliseconds{ 200 });
    EXPECT_FALSE(resolved_.has_value());
    EXPECT_TRUE(std::empty(reports_));
}

// The user will want the file to try again.
TEST_F(AppSessionRpcTest, aRejectedAddReportsTheErrorAndKeepsTheSourceFile)
{
    auto const source = save_junk();

    auto add = AddData{ source };
    add.trash_source = true;
    session_.add_torrent(std::move(add));

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_EQ(RequestError{ .kind = RequestError::Kind::NotATorrent }, reports_.front().failed.front().error);
    EXPECT_TRUE(tr_sys_path_exists(source));
}

TEST_F(AppSessionRpcTest, aFileThatIsNotATorrentIsReportedInsteadOfPrompting)
{
    auto const source = save_junk();

    EXPECT_TRUE(session_.request_add(AddData{ source }, Session::AddPrompt::Always));

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    EXPECT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_TRUE(std::empty(prompts_));
    EXPECT_TRUE(tr_sys_path_exists(source));
}

// e.g. the file a prompt's user names as another source
TEST_F(AppSessionRpcTest, resolveAddDropsAFileThatIsNotATorrent)
{
    auto const source = save_junk();
    resolve(AddData{ source });

    ASSERT_TRUE(resolved_.has_value());
    EXPECT_FALSE(resolved_->has_value());
    EXPECT_TRUE(std::empty(reports_)); // not inside the call

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_EQ(source, reports_.front().failed.front().name);
    EXPECT_EQ(RequestError{ .kind = RequestError::Kind::NotATorrent }, reports_.front().failed.front().error);
}

} // namespace
