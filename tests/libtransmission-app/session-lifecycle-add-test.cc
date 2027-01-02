// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>

#include "session-test-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;
using namespace app_session_test;

// Under the config dir, the session's own copy of a torrent stays even if trashed, but a watch dir's file is renamed.
TEST_F(AppSessionLifecycleTest, addTorrentKeepsTheSessionsOwnCopyAndRenamesAWatchDirFile)
{
    session_.start();

    for (
        auto const& [subdir, asset, from_watch_dir] :
        { std::tuple{ "torrents"sv, Arch, false }, std::tuple{ "watch"sv, Debian, true } }) {
        auto const dir = fmt::format("{:s}/{:s}", session_.config_dir(), subdir);
        ASSERT_TRUE(tr_sys_dir_create(dir, TR_SYS_DIR_CREATE_PARENTS, 0777));
        auto const source = fmt::format("{:s}/{:s}", dir, asset);
        ASSERT_TRUE(tr_sys_path_copy(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, asset), source));

        auto add = AddData{ source };
        add.trash_source = !from_watch_dir;
        add.from_watch_dir = from_watch_dir;
        auto const n_listed = session_.torrents().size() + 1U;
        session_.add_torrent(std::move(add));

        ASSERT_TRUE(loop_.pump_until([this, n_listed] { return session_.torrents().size() == n_listed; }));
        EXPECT_EQ(!from_watch_dir, tr_sys_path_exists(source)) << subdir;
        EXPECT_EQ(from_watch_dir, tr_sys_path_exists(fmt::format("{:s}.added", source))) << subdir;
    }
}

TEST_F(AppSessionLifecycleTest, addTorrentSendsLinksByNameAndFilesByContents)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    session_.add_torrent(AddData{ MagnetLink });
    auto const magnet_body = next_add_body(server);
    EXPECT_TRUE(magnet_body.contains(R"("filename":"magnet:)")) << magnet_body;
    EXPECT_FALSE(magnet_body.contains(R"("metainfo")")) << magnet_body;

    session_.add_torrent(AddData{ fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, Debian) });
    auto const file_body = next_add_body(server);
    EXPECT_TRUE(file_body.contains(R"("metainfo")")) << file_body;
    EXPECT_FALSE(file_body.contains(R"("filename")")) << file_body;
}

TEST_F(AppSessionLifecycleTest, addTorrentSendsOnlyTheOptionsThatAreSet)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    session_.add_torrent(AddData{ MagnetLink });
    auto const bare = next_add_body(server);
    for (
        auto const* const key :
        { "download_dir", "paused", "bandwidth_priority", "files_unwanted", "priority_low", "priority_high" }) {
        EXPECT_FALSE(bare.contains(key)) << key;
    }

    auto options = AddOptions{};
    options.download_dir = "/some/dir";
    options.paused = false;
    options.bandwidth_priority = TR_PRI_HIGH;
    options.files_unwanted = { 1, 2 };
    options.priority_low = { 3 };
    options.priority_high = { 4 };
    session_.add_torrent(AddData{ MagnetLink }, std::move(options));
    auto const full = next_add_body(server);
    EXPECT_TRUE(full.contains(R"("download_dir":"/some/dir")")) << full;
    EXPECT_TRUE(full.contains(R"("paused":false)")) << full;
    EXPECT_TRUE(full.contains(R"("bandwidth_priority":1)")) << full;
    EXPECT_TRUE(full.contains(R"("files_unwanted":[1,2])")) << full;
    EXPECT_TRUE(full.contains(R"("priority_low":[3])")) << full;
    EXPECT_TRUE(full.contains(R"("priority_high":[4])")) << full;
}

TEST_F(AppSessionLifecycleTest, requestAddPromptsOrAddsAsItIsTold)
{
    struct LocalTest {
        bool show_options_window;
        Session::AddPrompt prompt;
        bool expect_prompt;
    };

    static auto constexpr Tests = std::to_array<LocalTest>({
        { .show_options_window = false, .prompt = Session::AddPrompt::FromPrefs, .expect_prompt = false },
        { .show_options_window = true, .prompt = Session::AddPrompt::FromPrefs, .expect_prompt = true },
        { .show_options_window = false, .prompt = Session::AddPrompt::Always, .expect_prompt = true },
        { .show_options_window = true, .prompt = Session::AddPrompt::Never, .expect_prompt = false },
    });

    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto prompts = Emissions{ session_.torrent_add_prompt };

    for (auto const& test : Tests) {
        prompts.clear();
        prefs_.set(TR_KEY_show_options_window, test.show_options_window);
        EXPECT_TRUE(session_.request_add(AddData{ MagnetLink }, test.prompt));

        EXPECT_EQ(test.expect_prompt ? 1U : 0U, std::size(prompts));
        if (!test.expect_prompt) {
            EXPECT_TRUE(next_add_body(server).contains("magnet:"));
        }
    }
}

TEST_F(AppSessionLifecycleTest, requestAddAppliesTheTrashPref)
{
    auto trash_source = std::optional<bool>{};
    auto const tag = session_.torrent_add_prompt.connect_scoped(
        [&trash_source](AddData const& add, AddOptions const& /*options*/) { trash_source = add.trash_source; });

    for (auto const trash_pref : { false, true }) {
        trash_source.reset();
        prefs_.set(TR_KEY_trash_original_torrent_files, trash_pref);
        session_.request_add(AddData{ MagnetLink }, Session::AddPrompt::Always);
        EXPECT_EQ(trash_pref, trash_source);
    }
}

TEST_F(AppSessionLifecycleTest, requestAddPassesItsOptionsOn)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto preset = std::optional<AddOptions>{};
    auto const tag = session_.torrent_add_prompt.connect_scoped(
        [&preset](AddData const& /*add*/, AddOptions const& options) { preset = options; });

    prefs_.set(TR_KEY_start_added_torrents, true);
    auto options = AddOptions{};
    options.paused = true;
    options.download_dir = "/somewhere/else";

    session_.request_add(AddData{ MagnetLink }, Session::AddPrompt::Always, options);
    ASSERT_TRUE(preset.has_value());
    EXPECT_EQ(true, preset->paused);
    EXPECT_EQ("/somewhere/else", preset->download_dir);

    // a prompt gets what the request left unset from the prefs
    preset.reset();
    session_.request_add(AddData{ MagnetLink }, Session::AddPrompt::Always);
    ASSERT_TRUE(preset.has_value());
    EXPECT_EQ(false, preset->paused);
    EXPECT_FALSE(std::empty(preset->download_dir));
    EXPECT_EQ(prefs_.get<std::string>(TR_KEY_download_dir), preset->download_dir);

    session_.request_add(AddData{ MagnetLink }, Session::AddPrompt::Never, options);
    auto const body = next_add_body(server);
    EXPECT_TRUE(body.contains("/somewhere/else"));
    EXPECT_TRUE(body.contains(R"("paused":true)"));
}

TEST_F(AppSessionLifecycleTest, requestAddOnlyPromptsForNothingWhenAskedTo)
{
    auto prompts = Emissions{ session_.torrent_add_prompt };

    prefs_.set(TR_KEY_show_options_window, true);
    EXPECT_FALSE(session_.request_add(AddData{}));
    EXPECT_TRUE(std::empty(prompts));

    EXPECT_TRUE(session_.request_add(AddData{}, Session::AddPrompt::Always));
    EXPECT_EQ(1U, std::size(prompts));
}

TEST_F(AppSessionLifecycleTest, requestAddKeyReportsWhatItCannotAdd)
{
    auto prompts = Emissions{ session_.torrent_add_prompt };
    auto reports = Emissions<Session::AddReport const&>{ session_.torrent_add_report };

    EXPECT_FALSE(session_.request_add_key("/no/such/file.torrent"sv));
    EXPECT_FALSE(session_.request_add_key("/nor/this.torrent"sv, Session::AddPrompt::Always));

    ASSERT_TRUE(loop_.pump_until([&reports] { return !std::empty(reports); }));
    auto const& failed = reports.front().failed;
    ASSERT_EQ(2U, std::size(failed));
    EXPECT_EQ("/no/such/file.torrent"sv, failed[0].name);
    EXPECT_EQ("/nor/this.torrent"sv, failed[1].name);
    EXPECT_TRUE(std::empty(prompts));

    EXPECT_TRUE(session_.request_add_key(MagnetLink, Session::AddPrompt::Always));
    EXPECT_EQ(1U, std::size(prompts));
}

TEST_F(AppSessionLifecycleTest, aPromptedUrlBringsItsMetainfo)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    auto const url = serve_asset(server, Debian);
    auto const prompted = prompted_add_for(url);

    ASSERT_TRUE(prompted.has_value());
    EXPECT_EQ(AddData::Type::Metainfo, prompted->type);
    EXPECT_EQ(asset_contents(Debian), prompted->metainfo);
    EXPECT_EQ(url, prompted->source);
}

// Resolving adds nothing, and a remote session would be sent the whole file.
TEST_F(AppSessionLifecycleTest, resolveAddSendsNoFileThatIsNotATorrent)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto const source = fmt::format("{:s}/corrupt.torrent", sandbox_dir());
    ASSERT_TRUE(tr_file_save(source, "this is not a torrent"sv));

    auto n_failed = size_t{};
    auto const tag = session_.torrent_add_report.connect_scoped(
        [&n_failed](Session::AddReport const& report) { n_failed += std::size(report.failed); });

    auto const wanted = std::make_shared<int const>();
    session_.resolve_add(AddData{ source }, wanted, [](std::optional<AddData> const& /*result*/) {});

    ASSERT_TRUE(loop_.pump_until([&n_failed] { return n_failed != 0U; }));
    loop_.drain();
    EXPECT_EQ(1U, n_failed);
    EXPECT_TRUE(std::ranges::none_of(server.request_bodies(), [](auto const& body) {
        return body.contains("torrent_add") || body.contains("torrent-add");
    }));
}

// The session may be able to reach what this client can't.
TEST_F(AppSessionLifecycleTest, aPromptedUrlThatCantBeFetchedStaysAUrl)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };

    auto const url = fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());
    auto const prompted = prompted_add_for(url);

    ASSERT_TRUE(prompted.has_value());
    EXPECT_EQ(AddData::Type::Url, prompted->type);
    EXPECT_EQ(url, prompted->source);
}

TEST_F(AppSessionLifecycleTest, aUrlFetchedAcrossAStopPromptsNothing)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get("not a torrent");

    auto prompts = Emissions{ session_.torrent_add_prompt };

    auto const url = fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());
    session_.request_add(AddData{ url }, Session::AddPrompt::Always);
    session_.stop();

    auto done = false;
    rpc_.fetch(url, std::chrono::seconds{ 30 }, [&done](tr_web::FetchResponse const& /*response*/) { done = true; });
    ASSERT_TRUE(loop_.pump_until([&done] { return done; }));
    loop_.drain();

    EXPECT_TRUE(std::empty(prompts));
}

TEST_F(AppSessionLifecycleTest, aFetchIsPendingUntilItLands)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get("not a torrent");

    auto changes = Emissions{ session_.add_fetch_changed };

    auto const wanted = std::make_shared<int const>();
    auto resolved = false;
    session_.resolve_add(
        AddData{ fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port()) },
        wanted,
        [&resolved](std::optional<AddData> const& /*result*/) { resolved = true; });
    EXPECT_TRUE(session_.add_fetch_pending());
    EXPECT_EQ(1U, std::size(changes));

    ASSERT_TRUE(loop_.pump_until([&resolved] { return resolved; }));
    EXPECT_FALSE(session_.add_fetch_pending());
    EXPECT_EQ(2U, std::size(changes));
}

// the session fetches a URL it is sent before it replies
TEST_F(AppSessionLifecycleTest, aUrlSentToTheSessionIsPendingUntilItReplies)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto changes = Emissions{ session_.add_fetch_changed };

    session_.add_torrent(AddData{ MagnetLink });
    EXPECT_FALSE(session_.add_fetch_pending());

    session_.add_torrent(AddData{ "https://example.com/x.torrent"sv });
    session_.add_torrent(AddData{ "https://example.com/y.torrent"sv }); // a second fetch changes nothing
    EXPECT_TRUE(session_.add_fetch_pending());
    EXPECT_EQ(1U, std::size(changes));

    EXPECT_TRUE(loop_.pump_until([this] { return !session_.add_fetch_pending(); }));
    EXPECT_EQ(2U, std::size(changes));
}

TEST_F(AppSessionLifecycleTest, aFetchNobodyWantsStillEndsItsPending)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get("not a torrent");

    auto wanted = std::make_shared<int const>();
    session_.resolve_add(
        AddData{ fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port()) },
        wanted,
        [](std::optional<AddData> const& /*result*/) {});
    wanted.reset();
    EXPECT_TRUE(session_.add_fetch_pending());

    EXPECT_TRUE(loop_.pump_until([this] { return !session_.add_fetch_pending(); }));
}

TEST_F(AppSessionLifecycleTest, aStopEndsAPendingFetch)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get("not a torrent");

    auto changes = Emissions{ session_.add_fetch_changed };

    auto const url = fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());
    session_.request_add(AddData{ url }, Session::AddPrompt::Always);
    ASSERT_TRUE(session_.add_fetch_pending());

    session_.stop();
    EXPECT_FALSE(session_.add_fetch_pending());
    EXPECT_EQ(2U, std::size(changes));

    // a fetch sent after the stop lands after the one sent before it
    auto done = false;
    rpc_.fetch(url, std::chrono::seconds{ 30 }, [&done](tr_web::FetchResponse const& /*response*/) { done = true; });
    ASSERT_TRUE(loop_.pump_until([&done] { return done; }));
    loop_.drain();
    EXPECT_FALSE(session_.add_fetch_pending());
    EXPECT_EQ(2U, std::size(changes));
}

// Arch has no trackers or webseeds, so running it stays off the network.
TEST_F(AppSessionLifecycleTest, startCanLoadTheTorrentsPaused)
{
    // whether the session's one torrent is paused, once a fetch brings it back
    auto const fetch_paused = [this] -> std::optional<bool> {
        session_.refresh_all_torrents(TorrentKeySet::MainAll);
        if (!loop_.pump_until([this] { return session_.torrents().size() == 1U; })) {
            return {};
        }
        return session_.torrents()[0].is_paused();
    };

    session_.start();
    ASSERT_TRUE(add_over_rpc(Arch, false));

    session_.stop();
    ASSERT_TRUE(pump_until_closed());
    session_.start(true);
    EXPECT_EQ(std::optional{ true }, fetch_paused());

    session_.send_torrent_verb(TR_KEY_torrent_start, { session_.torrents()[0].id() });
    ASSERT_TRUE(loop_.pump_until([this] { return !session_.torrents()[0].is_paused(); }));

    // these starts wait for the close
    session_.stop();
    session_.start(false);
    ASSERT_TRUE(loop_.pump_until([this] { return source_changes_ == 3; }));

    // a loaded torrent starts once the session has looked at its files
    auto const deadline = std::chrono::steady_clock::now() + 10s;
    auto paused = fetch_paused();
    while (paused == std::optional{ true } && std::chrono::steady_clock::now() < deadline) {
        loop_.drain();
        paused = fetch_paused();
    }
    loop_.drain();
    EXPECT_EQ(std::optional{ false }, paused);

    session_.stop();
    session_.start(true);
    ASSERT_TRUE(loop_.pump_until([this] { return source_changes_ == 4; }));
    EXPECT_EQ(std::optional{ true }, fetch_paused());
}

} // namespace
