// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <future>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h> // timeval
#include <unistd.h> // symlink()
#endif

#ifdef __linux__
#include <netinet/udp.h> // UDP_SEGMENT
#include <poll.h>
#include <sys/resource.h> // getrusage()
#endif

#include <gtest/gtest.h>

#include <dht/dht.h> // dht_sendto()

#ifdef WITH_UTP
#include <libutp/utp.h>
#endif

#include <libtransmission/transmission.h>

#include <libtransmission/announcer.h>
#include <libtransmission/bandwidth.h>
#include <libtransmission/clients.h>
#include <libtransmission/constants.h>
#include <libtransmission/crypto-utils.h>
#include <libtransmission/file-utils.h> // tr_file_read(), tr_file_save()
#include <libtransmission/file.h>
#include <libtransmission/log.h>
#include <libtransmission/macros.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-socket-utp.h>
#include <libtransmission/quark.h>
#include <libtransmission/session-id.h>
#include <libtransmission/session.h>
#include <libtransmission/tr-dht.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/tr-utp.h>
#include <libtransmission/utils.h>
#include <libtransmission/values.h>
#include <libtransmission/variant.h>
#include <libtransmission/version.h>

#include "session-fixtures.h"

using namespace std::literals;
using namespace tr::Values;

namespace tr::test
{

TEST_F(SessionTest, propertiesApi)
{
    // Note, this test is just for confirming that the getters/setters
    // in both the tr_session class and in the C API bindings all work,
    // e.g. you can get back the same value you set in.
    //
    // Confirming that each of these settings _does_ something in the session
    // is a much broader scope and left to other tests :)

    auto* const session = session_;

    // download dir

    for (auto const& value : { "foo"sv, "bar"sv, ""sv }) {
        session->setDownloadDir(value);
        EXPECT_EQ(value, session->downloadDir());
        EXPECT_EQ(value, tr_sessionGetDownloadDir(session));

        tr_sessionSetDownloadDir(session, value);
        EXPECT_EQ(value, session->downloadDir());
        EXPECT_EQ(value, tr_sessionGetDownloadDir(session));
    }

    // incomplete dir

    for (auto const& value : { "foo"sv, "bar"sv, ""sv }) {
        session->setIncompleteDir(value);
        EXPECT_EQ(value, session->incompleteDir());
        EXPECT_EQ(value, tr_sessionGetIncompleteDir(session));

        tr_sessionSetIncompleteDir(session, value);
        EXPECT_EQ(value, session->incompleteDir());
        EXPECT_EQ(value, tr_sessionGetIncompleteDir(session));
    }

    // script

    for (auto const& type : { TR_SCRIPT_ON_TORRENT_ADDED, TR_SCRIPT_ON_TORRENT_DONE }) {
        for (auto const& value : { "foo"sv, "bar"sv, ""sv }) {
            session->setScript(type, value);
            EXPECT_EQ(value, session->script(type));
            EXPECT_EQ(value, tr_sessionGetScript(session, type));

            tr_sessionSetScript(session, type, value);
            EXPECT_EQ(value, session->script(type));
            EXPECT_EQ(value, tr_sessionGetScript(session, type));
        }

        for (auto const value : { true, false }) {
            session->useScript(type, value);
            EXPECT_EQ(value, session->useScript(type));
            EXPECT_EQ(value, tr_sessionIsScriptEnabled(session, type));

            tr_sessionSetScriptEnabled(session, type, value);
            EXPECT_EQ(value, session->useScript(type));
            EXPECT_EQ(value, tr_sessionIsScriptEnabled(session, type));
        }
    }

    // incomplete dir enabled

    for (auto const value : { true, false }) {
        session->useIncompleteDir(value);
        EXPECT_EQ(value, session->useIncompleteDir());
        EXPECT_EQ(value, tr_sessionIsIncompleteDirEnabled(session));

        tr_sessionSetIncompleteDirEnabled(session, value);
        EXPECT_EQ(value, session->useIncompleteDir());
        EXPECT_EQ(value, tr_sessionIsIncompleteDirEnabled(session));
    }

    // blocklist url

    for (auto const& value : { "foo"sv, "bar"sv, ""sv }) {
        session->setBlocklistUrl(value);
        EXPECT_EQ(value, session->blocklistUrl());
        EXPECT_EQ(value, tr_blocklistGetURL(session));

        tr_blocklistSetURL(session, value);
        EXPECT_EQ(value, session->blocklistUrl());
        EXPECT_EQ(value, tr_blocklistGetURL(session));
    }

    // rpc username

    for (auto const& value : { "foo"sv, "bar"sv, ""sv }) {
        tr_sessionSetRPCUsername(session, value);
        EXPECT_EQ(value, tr_sessionGetRPCUsername(session));
    }

    // rpc password (unsalted)

    {
        auto const value = "foo"sv;
        tr_sessionSetRPCPassword(session, value);
        EXPECT_NE(value, tr_sessionGetRPCPassword(session));
        EXPECT_EQ('{', tr_sessionGetRPCPassword(session)[0]);
    }

    // rpc password (salted)

    {
        auto const plaintext = "foo"sv;
        auto const salted = tr_ssha1(plaintext);
        tr_sessionSetRPCPassword(session, salted);
        EXPECT_EQ(salted, tr_sessionGetRPCPassword(session));
    }

    // blocklist enabled

    for (auto const value : { true, false }) {
        session->set_blocklist_enabled(value);
        EXPECT_EQ(value, session->blocklist_enabled());
        EXPECT_EQ(value, tr_blocklistIsEnabled(session));

        tr_sessionSetIncompleteDirEnabled(session, value);
        EXPECT_EQ(value, session->blocklist_enabled());
        EXPECT_EQ(value, tr_blocklistIsEnabled(session));
    }
}

TEST_F(SessionTest, recentDownloadDirs)
{
    auto* const session = session_;
    auto const& recent = session->recent_download_paths(); // live ref into the session

    // empty input is ignored
    auto const before = recent; // copy
    session->add_recent_download_dir(""sv);
    EXPECT_EQ(before, recent);

    // a new dir is prepended (most-recent-first)
    session->add_recent_download_dir("/a"sv);
    EXPECT_EQ("/a", recent.front());
    session->add_recent_download_dir("/b"sv);
    EXPECT_EQ("/b", recent.front());

    // re-adding an existing dir moves it to the front without duplicating
    // (regression guard for the bubble-to-front fix)
    session->add_recent_download_dir("/a"sv);
    EXPECT_EQ("/a", recent.front());
    EXPECT_EQ(1, std::ranges::count(recent, "/a"s));

    // the list is capped at TrMaxRecentDirs, dropping the oldest
    for (auto i = 0; i < 10; ++i) {
        session->add_recent_download_dir("/dir/" + std::to_string(i));
    }
    EXPECT_LE(std::size(recent), TrMaxRecentDirs);
    EXPECT_EQ("/dir/9", recent.front());
}

TEST_F(SessionTest, recentRelocateDirs)
{
    auto* const session = session_;
    auto const& recent = session->recent_relocate_paths(); // live ref into the session

    session->add_recent_relocate_dir("/x"sv);
    EXPECT_EQ("/x", recent.front());

    // re-adding an existing dir moves it to the front without duplicating
    session->add_recent_relocate_dir("/y"sv);
    session->add_recent_relocate_dir("/x"sv);
    EXPECT_EQ("/x", recent.front());
    EXPECT_EQ(1, std::ranges::count(recent, "/x"s));
}

TEST_F(SessionTest, peerId)
{
    auto const peer_id_prefix = std::string{ TR_PEER_ID_PREFIX };

    for (int i = 0; i < 100000; ++i) {
        // get a new peer-id
        auto const buf = tr_peerIdInit();

        // confirm that it begins with peer_id_prefix
        auto const peer_id = std::string_view{ reinterpret_cast<char const*>(buf.data()), std::size(buf) };
        EXPECT_EQ(peer_id_prefix, peer_id.substr(0, peer_id_prefix.size()));

        // confirm that its total is evenly divisible by 36
        int val = 0;
        auto const suffix = peer_id.substr(peer_id_prefix.size());
        for (char const ch : suffix) {
            auto const tmp = std::to_array<char>({ ch, '\0' });
            val += strtoul(tmp.data(), nullptr, 36);
        }

        EXPECT_EQ(0, val % 36);
    }

    if (peer_id_prefix.starts_with("-" TR_PROJ_PEER_ID_CODE)) {
        auto const peer_id = tr_peerIdInit();
        auto client = std::array<char, 128>{};
        tr_clientForId(client.data(), client.size(), peer_id);
        EXPECT_TRUE(std::string_view{ client.data() }.starts_with(TR_PROJ_APPNAME_TITLECASE " "sv)) << client.data();
    }
}

namespace current_time_mock
{
namespace
{

auto value = time_t{};

[[nodiscard]] time_t get()
{
    return value;
}

void set(time_t now)
{
    value = now;
}

} // unnamed namespace
} // namespace current_time_mock

TEST_F(SessionTest, sessionId)
{
#ifdef __sun
    // FIXME: File locking doesn't work as expected
    GTEST_SKIP();
#endif

    EXPECT_FALSE(tr_session_id::is_local(""));
    EXPECT_FALSE(tr_session_id::is_local("test"));

    current_time_mock::set(0U);
    auto session_id = std::make_unique<tr_session_id>(current_time_mock::get);

    EXPECT_NE(""sv, session_id->sv());
    EXPECT_EQ(session_id->sv(), session_id->c_str()) << session_id->sv() << ", " << session_id->c_str();
    EXPECT_EQ(48U, strlen(session_id->c_str()));
    auto session_id_str_1 = std::string{ session_id->sv() };
    EXPECT_TRUE(tr_session_id::is_local(session_id_str_1));

    current_time_mock::set(current_time_mock::get() + (3600U - 1U));
    EXPECT_TRUE(tr_session_id::is_local(session_id_str_1));
    auto session_id_str_2 = std::string{ session_id->sv() };
    EXPECT_EQ(session_id_str_1, session_id_str_2);

    current_time_mock::set(3600U);
    EXPECT_TRUE(tr_session_id::is_local(session_id_str_1));
    session_id_str_2 = std::string{ session_id->sv() };
    EXPECT_NE(session_id_str_1, session_id_str_2);
    EXPECT_EQ(session_id_str_2, session_id->c_str());
    EXPECT_EQ(48U, strlen(session_id->c_str()));

    EXPECT_TRUE(tr_session_id::is_local(session_id_str_2));
    EXPECT_TRUE(tr_session_id::is_local(session_id_str_1));
    current_time_mock::set(7200U);
    EXPECT_TRUE(tr_session_id::is_local(session_id_str_2));
    EXPECT_TRUE(tr_session_id::is_local(session_id_str_1));

    auto const session_id_str_3 = std::string{ session_id->sv() };
    EXPECT_EQ(48U, std::size(session_id_str_3));
    EXPECT_NE(session_id_str_2, session_id_str_3);
    EXPECT_NE(session_id_str_1, session_id_str_3);

    EXPECT_TRUE(tr_session_id::is_local(session_id_str_3));
    EXPECT_TRUE(tr_session_id::is_local(session_id_str_2));
    EXPECT_FALSE(tr_session_id::is_local(session_id_str_1));

    current_time_mock::set(36000U);
    EXPECT_TRUE(tr_session_id::is_local(session_id_str_3));
    EXPECT_TRUE(tr_session_id::is_local(session_id_str_2));
    EXPECT_FALSE(tr_session_id::is_local(session_id_str_1));

    session_id.reset();
    EXPECT_FALSE(tr_session_id::is_local(session_id_str_3));
    EXPECT_FALSE(tr_session_id::is_local(session_id_str_2));
    EXPECT_FALSE(tr_session_id::is_local(session_id_str_1));
}

TEST_F(SessionTest, getDefaultSettingsIncludesSubmodules)
{
    auto settings = tr_sessionGetDefaultSettings();

    // Choose a setting from each of [tr_session, tr_session_alt_speeds, tr_rpc_server] to test all of them.
    // These are all `false` by default
    for (auto const& key : { TR_KEY_peer_port_random_on_start, TR_KEY_alt_speed_time_enabled, TR_KEY_rpc_enabled }) {
        auto flag = settings.value_if<bool>(key);
        ASSERT_TRUE(flag);
        EXPECT_FALSE(*flag);
    }
}

TEST_F(SessionTest, loadSettingsHonorsAppDefaults)
{
    // `rpc_enabled` is `false` in libtransmission's defaults,
    // but apps, e.g. the daemon, may default it to `true`
    static auto constexpr Key = TR_KEY_rpc_enabled;
    auto const config_dir = tr_pathbuf{ sandboxDir(), "/app-defaults-config"sv };
    auto app_defaults = tr::Settings{};
    app_defaults.try_emplace(Key, true);

    // app defaults fill in keys missing from the settings file
    // and take precedence over libtransmission's defaults
    auto settings = tr_sessionLoadSettings(config_dir, app_defaults);
    auto flag = settings.value_if<bool>(Key);
    ASSERT_TRUE(flag);
    EXPECT_TRUE(*flag);

    // values from the settings file take precedence over app defaults
    createFileWithContents(tr_pathbuf{ config_dir, "/settings.json"sv }, R"({ "rpc-enabled": false })");
    settings = tr_sessionLoadSettings(config_dir, app_defaults);
    flag = settings.value_if<bool>(Key);
    ASSERT_TRUE(flag);
    EXPECT_FALSE(*flag);

    // keys absent from both fall back to libtransmission's defaults
    flag = settings.value_if<bool>(TR_KEY_peer_port_random_on_start);
    ASSERT_TRUE(flag);
    EXPECT_FALSE(*flag);
}

TEST_F(SessionTest, keepsACopyOfASettingsFileItCanNotParse)
{
    auto const config_dir = fmt::format("{:s}/bad-settings", sandboxDir());
    auto const filename = tr_sessionGetSettingsFilename(config_dir);
    auto const copy = fmt::format("{:s}.bad", filename);
    auto const contents_of = [](std::string_view const path) {
        auto contents = std::vector<char>{};
        EXPECT_TRUE(tr_file_read(path, contents)) << path;
        return std::string{ std::data(contents), std::size(contents) };
    };

    // no copy of a file that is missing, or that parses
    EXPECT_FALSE(std::empty(tr_sessionLoadSettings(config_dir)));
    createFileWithContents(filename, R"({ "rpc_enabled": true })"sv);
    EXPECT_FALSE(std::empty(tr_sessionLoadSettings(config_dir)));
    EXPECT_FALSE(tr_sys_path_exists(copy));

    // no comma after `true`, then no object
    for (auto const contents : { R"({ "rpc_enabled": true "rpc_port": 1234 })"sv, R"([ "rpc_enabled" ])"sv }) {
        createFileWithContents(filename, contents);
        EXPECT_FALSE(tr_sessionLoadSettings(config_dir).value_if<bool>(TR_KEY_rpc_enabled).value_or(true));
        EXPECT_EQ(contents, contents_of(copy));
#ifndef _WIN32
        // it may hold a plaintext RPC password
        using std::filesystem::perms;
        EXPECT_EQ(perms::owner_read | perms::owner_write, std::filesystem::status(copy).permissions());
        std::filesystem::permissions(copy, perms::others_read, std::filesystem::perm_options::add);
#endif
        EXPECT_EQ(contents, contents_of(filename));
    }

    // edited while the session ran, so nothing has loaded it before the save replaces it
    static auto constexpr Edited = R"({ "rpc_enabled": )"sv;
    createFileWithContents(tr_sessionGetSettingsFilename(sandboxDir()), Edited);
    tr_sessionSaveSettings(session_, sandboxDir(), {});
    EXPECT_EQ(Edited, contents_of(fmt::format("{:s}.bad", tr_sessionGetSettingsFilename(sandboxDir()))));
    EXPECT_NE(Edited, contents_of(tr_sessionGetSettingsFilename(sandboxDir())));
}

TEST_F(SessionTest, reloadKeepsSettingsIfTheFileCanNotBeLoaded)
{
    auto const filename = tr_sessionGetSettingsFilename(sandboxDir());
    auto const app_defaults = tr_sessionGetSettings(session_);
    auto const reload = [this, &app_defaults] {
        tr_sessionReloadSettings(session_, app_defaults);
        return tr_sessionGetPeerLimitPerTorrent(session_);
    };
    auto const n_logged = [&filename](auto const& func) {
        tr_logClearQueue();
        tr_logSetQueueEnabled(true);
        func();
        tr_logSetQueueEnabled(false);
        return std::ranges::count_if(tr_logGetQueue(), [&filename](auto const& msg) {
            return msg.message.find(filename) != std::string::npos;
        });
    };

    // control case
    createFileWithContents(filename, "{ \"peer_limit_per_torrent\": 11 }\n"sv);
    EXPECT_EQ(11U, reload());

    // empty, truncated, then closed too early
    for (auto const contents : { ""sv, R"({ "peer_limit_per_torrent": 22, )"sv, R"({ }, "peer_limit_per_torrent": 22 })"sv }) {
        createFileWithContents(filename, contents);
        EXPECT_EQ(11U, reload()) << contents;
    }

    // missing, which is a failure only on a reload
    EXPECT_TRUE(tr_sys_path_remove(filename));
    EXPECT_EQ(1, n_logged([&reload] { EXPECT_EQ(11U, reload()); }));
    EXPECT_EQ(0, n_logged([this] { EXPECT_FALSE(std::empty(tr_sessionLoadSettings(sandboxDir()))); }));

    // can't be read
    EXPECT_TRUE(tr_sys_dir_create(filename, 0, 0777));
    EXPECT_EQ(1, n_logged([&reload] { EXPECT_EQ(11U, reload()); }));
    EXPECT_TRUE(tr_sys_path_remove(filename));

#ifndef _WIN32
    // can't be looked up: a symlink to itself
    EXPECT_EQ(0, symlink(filename.c_str(), filename.c_str()));
    EXPECT_EQ(1, n_logged([&reload] { EXPECT_EQ(11U, reload()); }));
    EXPECT_EQ(1, n_logged([this] { EXPECT_FALSE(std::empty(tr_sessionLoadSettings(sandboxDir()))); }));
    EXPECT_TRUE(tr_sys_path_remove(filename));
#endif

    createFileWithContents(filename, R"({ "peer_limit_per_torrent": 22 })"sv);
    EXPECT_EQ(22U, reload());
}

TEST_F(SessionTest, loadsSettingsUpToAStrayBrace)
{
    auto const config_dir = fmt::format("{:s}/stray-brace", sandboxDir());
    createFileWithContents(
        tr_sessionGetSettingsFilename(config_dir),
        R"({ "peer_limit_per_torrent": 22 }, "peer_limit_global": 33 })"sv);
    auto const settings = tr_sessionLoadSettings(config_dir);
    EXPECT_EQ(22, settings.value_if<int64_t>(TR_KEY_peer_limit_per_torrent));
    EXPECT_NE(33, settings.value_if<int64_t>(TR_KEY_peer_limit_global));
}

TEST_F(SessionTest, honorsSettings)
{
    // Baseline: confirm that these settings are disabled by default
    EXPECT_FALSE(session_->isPortRandom());
    EXPECT_FALSE(tr_sessionUsesAltSpeedTime(session_));
    EXPECT_FALSE(tr_sessionIsRPCEnabled(session_));

    // Choose a setting from each of [tr_session, tr_session_alt_speeds, tr_rpc_server] to test all of them.
    // These are all `false` by default
    auto settings = quietSettings();
    for (auto const& key : { TR_KEY_peer_port_random_on_start, TR_KEY_alt_speed_time_enabled, TR_KEY_rpc_enabled }) {
        settings.insert_or_assign(key, true);
    }
    auto* session = tr_sessionInit(sandboxDir(), false, settings);

    // confirm that these settings were enabled
    EXPECT_TRUE(session->isPortRandom());
    EXPECT_TRUE(tr_sessionUsesAltSpeedTime(session));
    EXPECT_TRUE(tr_sessionIsRPCEnabled(session));

    tr_sessionClose(session, 0.5);
}

TEST_F(SessionTest, savesSettings)
{
    // Baseline: confirm that these settings are disabled by default
    EXPECT_FALSE(session_->isPortRandom());
    EXPECT_FALSE(tr_sessionUsesAltSpeedTime(session_));
    EXPECT_FALSE(tr_sessionIsRPCEnabled(session_));

    tr_sessionSetPeerPortRandomOnStart(session_, true);
    tr_sessionUseAltSpeedTime(session_, true);
    tr_sessionSetRPCEnabled(session_, true);

    // Choose a setting from each of [tr_session, tr_session_alt_speeds, tr_rpc_server] to test all of them.
    auto settings = tr_sessionGetSettings(session_);
    for (auto const& key : { TR_KEY_peer_port_random_on_start, TR_KEY_alt_speed_time_enabled, TR_KEY_rpc_enabled }) {
        auto flag = settings.value_if<bool>(key);
        ASSERT_TRUE(flag);
        EXPECT_TRUE(*flag);
    }
}

namespace
{
// What a session saves for a bandwidth group.
struct SavedBandwidthGroup {
    tr_bandwidth_limits limits;
    bool honors_session_limits = true;
};

// Sets a bandwidth group on the session thread, where `group_set` sets it over RPC.
void setBandwidthGroup(tr_session* const session, std::string_view const name, SavedBandwidthGroup const& saved)
{
    auto done = std::promise<void>{};
    session->run_in_session_thread([&] {
        auto& group = session->getBandwidthGroup(name);
        group.set_limits(saved.limits);
        group.honor_parent_limits(tr_direction::Up, saved.honors_session_limits);
        group.honor_parent_limits(tr_direction::Down, saved.honors_session_limits);
        done.set_value();
    });
    done.get_future().wait();
}

// What a new session on `config_dir` loads for the group `name`, if it loads that group at all.
[[nodiscard]] std::optional<SavedBandwidthGroup> loadBandwidthGroup(
    std::string_view const config_dir,
    tr::Settings const& settings,
    std::string_view const name)
{
    auto* const session = tr_sessionInit(config_dir, false, settings);
    auto loaded = std::optional<SavedBandwidthGroup>{};
    for (auto const& [group_name, group] : session->bandwidthGroups()) {
        if (group_name == name) {
            loaded = SavedBandwidthGroup{
                .limits = group->get_limits(),
                .honors_session_limits = group->are_parent_limits_honored(tr_direction::Up),
            };
        }
    }
    tr_sessionClose(session, 1);
    return loaded;
}
} // namespace

// The groups persist even for a client that never calls tr_sessionSaveSettings().
TEST_F(SessionTest, savesBandwidthGroupsWhenItCloses)
{
    static auto constexpr Name = "capped"sv;
    auto const saved = SavedBandwidthGroup{
        .limits = {
            .up_limit = Speed{ 20, Speed::Units::KByps },
            .down_limit = Speed{ 30, Speed::Units::KByps },
            .up_limited = true,
            .down_limited = true,
        },
        .honors_session_limits = false,
    };

    setBandwidthGroup(session_, Name, saved);
    closeSession();

    auto const reloaded = loadBandwidthGroup(sandboxDir(), quietSettings(), Name);
    ASSERT_TRUE(reloaded);
    EXPECT_EQ(saved.limits.up_limit, reloaded->limits.up_limit);
    EXPECT_EQ(saved.limits.down_limit, reloaded->limits.down_limit);
    EXPECT_EQ(saved.limits.up_limited, reloaded->limits.up_limited);
    EXPECT_EQ(saved.limits.down_limited, reloaded->limits.down_limited);
    EXPECT_EQ(saved.honors_session_limits, reloaded->honors_session_limits);
}

// The periodic save writes the groups after a change, and only then.
TEST_F(SessionTest, savesChangedBandwidthGroupsPeriodically)
{
    static auto constexpr Name = "capped"sv;
    auto const filename = tr_pathbuf{ sandboxDir(), "/bandwidth-groups.json"sv };
    auto const saved = SavedBandwidthGroup{
        .limits = {
            .up_limit = Speed{ 20, Speed::Units::KByps },
            .down_limit = Speed{ 30, Speed::Units::KByps },
            .up_limited = true,
            .down_limited = true,
        },
    };

    setBandwidthGroup(session_, Name, saved);
    runSaveTimer();
    auto const reloaded = loadBandwidthGroup(sandboxDir(), quietSettings(), Name);
    ASSERT_TRUE(reloaded);
    EXPECT_EQ(saved.limits.up_limit, reloaded->limits.up_limit);

    ASSERT_TRUE(tr_sys_path_remove(filename));
    runSaveTimer();
    EXPECT_FALSE(tr_sys_path_exists(filename));
}

// Files from some builds hold the speed limits as doubles.
// They load with any fraction dropped.
TEST_F(SessionTest, loadsBandwidthGroupSpeedLimitsSavedAsDoubles)
{
    static auto constexpr Name = "capped"sv;
    closeSession();

    auto const filename = tr_pathbuf{ sandboxDir(), "/bandwidth-groups.json"sv };
    ASSERT_TRUE(tr_file_save(
        filename,
        R"({"capped":{"download_limit":30.9,"download_limited":true,"honors_session_limits":true,"name":"capped","upload_limit":20.0,"upload_limited":true}})"sv));

    auto const reloaded = loadBandwidthGroup(sandboxDir(), quietSettings(), Name);
    ASSERT_TRUE(reloaded);
    EXPECT_EQ((Speed{ 20, Speed::Units::KByps }), reloaded->limits.up_limit);
    EXPECT_EQ((Speed{ 30, Speed::Units::KByps }), reloaded->limits.down_limit);
}

TEST_F(SessionTest, loadTorrentsThenMagnets)
{
    static auto constexpr TorrentFile = LIBTRANSMISSION_TEST_ASSETS_DIR "/archlinux-2025.05.01-x86_64.iso.torrent";
    static auto constexpr MagnetFile = LIBTRANSMISSION_TEST_ASSETS_DIR "/archlinux-2025.05.01-x86_64.iso.magnet";

    if (auto error = tr_error{};
        !tr_sys_path_copy(
            TorrentFile,
            tr_pathbuf{ session_->torrentDir(), "/2e34989b1c60df821b2d046c884d8f4d1858b97a.torrent"sv },
            &error) ||
        !tr_sys_path_copy(
            MagnetFile,
            tr_pathbuf{ session_->torrentDir(), "/2e34989b1c60df821b2d046c884d8f4d1858b97a.magnet"sv },
            &error)) {
        GTEST_SKIP() << fmt::format("Failed to setup torrents dir: {} ({})", error.message(), error.code());
    }

    auto builder = tr_torrent_builder{ session_ };
    builder.set_paused(false);
    EXPECT_EQ(tr_sessionLoadTorrents(session_, &builder), 1U);

    auto* const tor = session_->torrents().get(1U);
    ASSERT_NE(tor, nullptr);

    EXPECT_TRUE(tor->has_metainfo());
}

TEST_F(SessionTest, isBusy)
{
    // no torrents -> not busy
    EXPECT_FALSE(session_->is_busy(tr_time()));

    // a complete torrent added paused -> not busy once its add-time verify finishes
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    EXPECT_TRUE(waitFor([this]() { return !session_->is_busy(tr_time()); }, 5s));

    // starting it counts as busy, even with no peer to transfer with
    tr_torrentStart(tor);
    EXPECT_TRUE(waitFor([this]() { return session_->is_busy(tr_time()); }, 5s));

    // stopping it -> not busy again, without waiting for the activity to go stale
    tr_torrentStop(tor);
    EXPECT_TRUE(waitFor([this]() { return !session_->is_busy(tr_time()); }, 5s));
}

namespace
{
[[nodiscard]] bool configDirIsContended(std::string_view const config_dir, tr::Settings const& settings)
{
    auto* const session = tr_sessionInit(config_dir, false, settings);
    auto const is_contended = tr_sessionConfigDirIsContended(session);
    tr_sessionClose(session, 1);
    return is_contended;
}

// Every regular file under `dir` and what is in it, so a later snapshot says what changed.
void snapshotDir(std::string const& dir, std::map<std::string, std::string>& out)
{
    depthFirstWalk(dir, [&out](std::string_view const path) {
        if (auto const info = tr_sys_path_get_info(path); !info || !info->isFile()) {
            return;
        }

        auto contents = std::vector<char>{};
        tr_file_read(path, contents);
        out.try_emplace(std::string{ path }, std::data(contents), std::size(contents));
    });
}
} // namespace

// The second session still starts. It takes the lock to find out the dir is not its own.
// `session_` already holds this dir.
TEST_F(SessionTest, doesNotOwnAConfigDirAnotherSessionHolds)
{
    EXPECT_TRUE(configDirIsContended(sandboxDir(), quietSettings()));
}

// A session that found the config dir contended must not write there at all.
// Its settings, stats, resume data and queue would all clobber the owner's copies.
// `session_` already holds this dir.
TEST_F(SessionTest, doesNotWriteToAConfigDirAnotherSessionHolds)
{
    auto before = std::map<std::string, std::string>{};
    snapshotDir(sandboxDir(), before);

    auto const settings = quietSettings();
    auto* const session = tr_sessionInit(sandboxDir(), false, settings);
    ASSERT_TRUE(tr_sessionConfigDirIsContended(session));
    tr_sessionSaveSettings(session, sandboxDir(), settings);
    tr_sessionClose(session, 1);

    auto after = std::map<std::string, std::string>{};
    snapshotDir(sandboxDir(), after);

    for (auto const& [path, contents] : after) {
        if (auto const it = before.find(path); it == std::end(before)) {
            ADD_FAILURE() << "created " << path;
        } else if (it->second != contents) {
            ADD_FAILURE() << "modified " << path;
        }
    }

    for (auto const& [path, contents] : before) {
        if (!after.contains(path)) {
            ADD_FAILURE() << "removed " << path;
        }
    }
}

TEST_F(SessionTest, releasesTheConfigDirWhenItCloses)
{
    closeSession();

    EXPECT_FALSE(configDirIsContended(sandboxDir(), quietSettings()));
}

TEST_F(SessionTest, claimsAConfigDirItHadToCreate)
{
    EXPECT_FALSE(configDirIsContended(sandboxDir() + "/brand-new", quietSettings()));
}

TEST_F(SessionTest, startsOnAConfigDirItCannotLock)
{
    // A lock that is a directory can never be opened as a file.
    // Every real "could not be locked at all" behaves the same way.
    auto const dir = sandboxDir() + "/unlockable";
    ASSERT_TRUE(tr_sys_dir_create(dir, TR_SYS_DIR_CREATE_PARENTS, 0700));
    ASSERT_TRUE(tr_sys_dir_create(dir + "/lock", TR_SYS_DIR_CREATE_PARENTS, 0700));

    auto* const session = tr_sessionInit(dir, false, quietSettings());
    EXPECT_EQ(tr_config_dir_lock::Status::Unavailable, session->configDirLockStatus());
    EXPECT_FALSE(tr_sessionConfigDirIsContended(session));
    tr_sessionClose(session, 1);
}

TEST_F(SessionTest, statsRatioHasNoDataUntilBytesMove)
{
    auto const stats = tr_sessionGetStats(session_);
    EXPECT_EQ(0U, stats.uploadedBytes);
    EXPECT_EQ(0U, stats.downloadedBytes);
    EXPECT_TRUE(stats.ratio.is_none());
}

namespace
{
// A UDP socket on loopback for a test to send to. It closes when the test returns, a failed ASSERT included.
class LoopbackReceiver
{
public:
    explicit LoopbackReceiver(std::string_view const address)
    {
        auto const [ss, sslen] = tr_socket_address::to_sockaddr(*tr_address::from_string(address), tr_port{});
        sock_ = socket(ss.ss_family, SOCK_DGRAM, 0);
        ok_ = is_valid_socket(sock_) && bind(sock_, reinterpret_cast<sockaddr const*>(&ss), sslen) == 0 &&
            getsockname(sock_, reinterpret_cast<sockaddr*>(&addr_), &addr_len_) == 0;

        // room for a 64 KiB datagram; FreeBSD's default is 42 KiB
        static auto constexpr BufSize = 1 << 20;
        (void)setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char const*>(&BufSize), sizeof(BufSize));
    }

    ~LoopbackReceiver()
    {
        if (is_valid_socket(sock_)) {
            tr_net_close_socket(sock_);
        }
    }

    LoopbackReceiver(LoopbackReceiver const&) = delete;
    LoopbackReceiver(LoopbackReceiver&&) = delete;
    LoopbackReceiver& operator=(LoopbackReceiver const&) = delete;
    LoopbackReceiver& operator=(LoopbackReceiver&&) = delete;

    [[nodiscard]] constexpr bool ok() const noexcept
    {
        return ok_;
    }

    [[nodiscard]] sockaddr const* addr() const noexcept
    {
        return reinterpret_cast<sockaddr const*>(&addr_);
    }

    [[nodiscard]] constexpr socklen_t addrLen() const noexcept
    {
        return addr_len_;
    }

    // The size of the datagram that arrives within `timeout`, or nullopt if none does.
    [[nodiscard]] std::optional<size_t> receive(std::span<char> buf, std::chrono::milliseconds const timeout) const
    {
#ifdef _WIN32
        auto const tv = static_cast<DWORD>(timeout.count());
#else
        auto const tv = timeval{ .tv_sec = static_cast<time_t>(timeout.count() / 1000),
                                 .tv_usec = static_cast<suseconds_t>(timeout.count() % 1000 * 1000) };
#endif
        (void)setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&tv), sizeof(tv));
        auto const n_read = recv(sock_, std::data(buf), static_cast<TR_IF_WIN32(int, size_t)>(std::size(buf)), 0);
        return n_read >= 0 ? std::optional{ static_cast<size_t>(n_read) } : std::nullopt;
    }

private:
    tr_socket_t sock_ = TR_BAD_SOCKET;
    sockaddr_storage addr_ = {};
    socklen_t addr_len_ = sizeof(addr_);
    bool ok_ = false;
};
} // namespace

TEST_F(SessionTest, dontFragmentSendPutsTheSocketOptionBack)
{
    auto n_checked = 0;
    for (
        auto const& [family, address, sock] :
        { std::tuple{ AF_INET, "127.0.0.1"sv, udpCore()->socket4() }, std::tuple{ AF_INET6, "::1"sv, udpCore()->socket6() } }) {
        SCOPED_TRACE(address);
        auto const option = tr_net_dont_fragment_option(family);
        auto const receiver = LoopbackReceiver{ address };
        if (!option || !is_valid_socket(sock) || !receiver.ok()) {
            continue;
        }

        auto const get_option = [sock, &option] {
            auto val = int{};
            auto len = socklen_t{ sizeof(val) };
            EXPECT_EQ(0, getsockopt(sock, option->level, option->name, reinterpret_cast<char*>(&val), &len));
            return val;
        };

        static auto constexpr Payload = std::array<char, 4>{ 'p', 'i', 'n', 'g' };
        auto buf = std::array<char, 16>{};
        auto const send_and_receive = [&](tr_dont_fragment const dont_fragment, std::chrono::milliseconds const timeout) {
            blockingRunInSessionThread([&] {
                udpCore()->sendto(std::data(Payload), std::size(Payload), receiver.addr(), receiver.addrLen(), dont_fragment);
            });
            return receiver.receive(buf, timeout);
        };

        // Windows can't send from the session's IPv6 address, a global one, to ::1
        if (send_and_receive(tr_dont_fragment::SocketDefault, 1s) != std::size(Payload)) {
            continue;
        }

        auto const before = blockingRunInSessionThread(get_option);
        for (auto const dont_fragment : { tr_dont_fragment::Off, tr_dont_fragment::On }) {
            ASSERT_EQ(std::size(Payload), send_and_receive(dont_fragment, 5s));
            EXPECT_EQ(0, std::memcmp(std::data(Payload), std::data(buf), std::size(Payload)));
            EXPECT_EQ(before, blockingRunInSessionThread(get_option));
        }
        ++n_checked;
    }

    if (n_checked == 0) {
        GTEST_SKIP() << "no don't-fragment option, or the session's UDP sockets can't reach loopback";
    }
}

// Windows loopback delivers a datagram above its MTU whole, with or without don't-fragment.
#if defined(WITH_UTP) && !defined(_WIN32)
// libutp marks its MTU probes UTP_UDP_DONTFRAG, and packets built before the path narrowed UTP_UDP_FRAGMENT.
TEST_F(SessionTest, utpSendHonorsFragmentFlags)
{
    auto const receiver = LoopbackReceiver{ "::1" };
    auto const sock = udpCore()->socket6();
    if (!is_valid_socket(sock) || !receiver.ok()) {
        GTEST_SKIP() << "no UDP IPv6 socket or no IPv6 loopback";
    }

    // A 65548-byte IPv6 packet: above loopback's MTU on Linux (65536), macOS and FreeBSD (16384).
    // IPv4 can't go above Linux's: its packets end at 65535 bytes.
    auto const payload = std::vector<uint8_t>(65500U, 'x');
    auto buf = std::vector<char>(std::size(payload) + 1U);
    auto const send_and_receive = [&](uint32_t const flags) {
        blockingRunInSessionThread([&] {
            tr_utp_send_to(session_, std::data(payload), std::size(payload), receiver.addr(), receiver.addrLen(), flags);
        });
        return receiver.receive(buf, 500ms);
    };

    if (send_and_receive(0U) != std::size(payload)) {
        GTEST_SKIP() << "this system doesn't send a fragmented datagram this large";
    }
    EXPECT_EQ(std::nullopt, send_and_receive(UTP_UDP_DONTFRAG));

    // UTP_UDP_FRAGMENT clears don't-fragment on a socket that has it set
    auto const option = tr_net_dont_fragment_option(AF_INET6);
    ASSERT_TRUE(option);
    auto const* const value = reinterpret_cast<char const*>(&option->value);
    ASSERT_EQ(0, setsockopt(sock, option->level, option->name, value, sizeof(option->value)));
    EXPECT_EQ(std::size(payload), send_and_receive(UTP_UDP_FRAGMENT));
}
#endif

namespace
{
using Messages = std::vector<std::vector<uint8_t>>;

// Keeps the UDP tracker messages the session reads.
class RecordingAnnouncerUdp final : public tr_announcer_udp
{
public:
    explicit RecordingAnnouncerUdp(Messages& messages)
        : messages_{ messages }
    {
    }

    void announce(tr_announce_request const& /*request*/, tr_announce_response_func /*on_response*/) override
    {
    }

    void scrape(tr_scrape_request const& /*request*/, tr_scrape_response_func /*on_response*/) override
    {
    }

    void upkeep() override
    {
    }

    [[nodiscard]] bool handle_message(uint8_t const* msg, size_t msglen, sockaddr const* /*from*/, socklen_t /*fromlen*/)
        override
    {
        messages_.emplace_back(msg, msg + msglen);
        return true;
    }

    [[nodiscard]] bool is_idle() const noexcept override
    {
        return true;
    }

private:
    Messages& messages_;
};

// Keeps the DHT messages the session reads.
class RecordingDht final : public tr_dht
{
public:
    explicit RecordingDht(Messages& messages)
        : messages_{ messages }
    {
    }

    void maybe_add_node(tr_address const& /*address*/, tr_port /*port*/) override
    {
    }

    void handle_message(unsigned char const* msg, size_t msglen, sockaddr* /*from*/, socklen_t /*fromlen*/) override
    {
        messages_.emplace_back(msg, msg + msglen);
    }

private:
    Messages& messages_;
};

class UdpTest : public SessionTest
{
protected:
    // Each test process binds its own UDP port. Sessions that share one would each get only
    // some of the datagrams a test sends.
    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_peer_port_random_on_start, true);
        SessionTest::SetUp();

        // A session whose random port is taken runs without a UDP socket, so draw another. Ports in
        // the random range are often taken: it overlaps Linux's ephemeral ports, and on WSL with
        // mirrored networking, the ports of Windows' own sockets too.
        static auto constexpr MaxPorts = 10;
        for (auto n = 1; n < MaxPorts && !is_valid_socket(udpCore()->socket4()); ++n) {
            blockingRunInSessionThread([this] { std::ignore = tr_sessionSetPeerPortRandom(session_); });
        }
        ASSERT_TRUE(is_valid_socket(udpCore()->socket4())) << "no free UDP port in " << MaxPorts << " random tries";
    }

    void TearDown() override
    {
        if (is_valid_socket(rx_)) {
            tr_net_close_socket(rx_);
        }
        if (is_valid_socket(tx_)) {
            tr_net_close_socket(tx_);
        }
        for (auto const sock : receivers_) {
            if (is_valid_socket(sock)) {
                tr_net_close_socket(sock);
            }
        }
        if (old_log_level_) {
            tr_logSetQueueEnabled(false);
            tr_logSetLevel(*old_log_level_);
        }
#if defined(__linux__) && defined(WITH_UTP)
        blockingRunInSessionThread([this] { utp_sockets_.clear(); });
#endif
        if (recording_) {
            blockingRunInSessionThread([this] {
                announcerUdp() = std::move(announcer_udp_);
                dht() = std::move(dht_);
            });
        }

        SessionTest::TearDown();
    }

    // Hands the tracker and DHT messages the session reads to tracker_messages_ and dht_messages_.
    void recordMessages()
    {
        recording_ = true;
        blockingRunInSessionThread([this] {
            announcer_udp_ = std::exchange(announcerUdp(), std::make_unique<RecordingAnnouncerUdp>(tracker_messages_));
            dht_ = std::exchange(dht(), std::make_unique<RecordingDht>(dht_messages_));
        });
    }

    // The session's IPv4 UDP address, which a test sends to from tx_.
    [[nodiscard]] sockaddr_in sessionAddress() const
    {
        auto addr = sockaddr_in{};
        auto addrlen = socklen_t{ sizeof(addr) };
        EXPECT_EQ(0, getsockname(udpCore()->socket4(), reinterpret_cast<sockaddr*>(&addr), &addrlen))
            << tr_net_strerror(sockerrno);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return addr;
    }

    // Binds `sock` to a loopback port, `addr`, whose reads time out after 2 s.
    static void bindReceiver(tr_socket_t& sock, sockaddr_in& addr)
    {
        sock = socket(AF_INET, SOCK_DGRAM, 0);
        ASSERT_TRUE(is_valid_socket(sock)) << tr_net_strerror(sockerrno);
        addr = sockaddr_in{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ASSERT_EQ(0, bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr))) << tr_net_strerror(sockerrno);
        auto addrlen = socklen_t{ sizeof(addr) };
        ASSERT_EQ(0, getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &addrlen)) << tr_net_strerror(sockerrno);
        // Room for every datagram a test sends before it reads: NetBSD's default, 41600 bytes, holds
        // about 80 small ones. 128 KiB stays under NetBSD's limit (kern.sbmax, 256 KiB).
        static auto constexpr BufSize = 128 * 1024;
        ASSERT_EQ(0, setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char const*>(&BufSize), sizeof(BufSize)))
            << tr_net_strerror(sockerrno);
        // SO_RCVTIMEO takes milliseconds in a DWORD on Windows
        auto const timeout = TR_IF_WIN32(DWORD{ 2000U }, (timeval{ .tv_sec = 2, .tv_usec = 0 }));
        ASSERT_EQ(0, setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&timeout), sizeof(timeout)))
            << tr_net_strerror(sockerrno);
    }

    // Keeps the messages logged at `level` or above in tr_logGetQueue(), until TearDown().
    void recordLog(tr_log_level const level)
    {
        old_log_level_ = tr_logGetLevel();
        tr_logSetLevel(level);
        tr_logClearQueue();
        tr_logSetQueueEnabled(true);
    }

#ifdef UDP_SEGMENT
    // Makes Linux refuse UDP_SEGMENT on the session's socket with EINVAL, as a route with a smaller MTU
    // does, without the privileges to add one. The session then logs each run it tries to segment,
    // which shows what it decided whatever the path does to the datagrams: one with GRO, like a
    // virtual NIC, merges separately sent ones.
    void refuseSegmentation()
    {
        recordLog(TR_LOG_INFO);
        int const on = 1;
        ASSERT_EQ(0, setsockopt(udpCore()->socket4(), SOL_SOCKET, SO_NO_CHECK, &on, sizeof(on))) << tr_net_strerror(sockerrno);
    }

    // Sends three datagrams of 1000 bytes to receivers_[i] in one flush at time `now`, checks that they
    // arrive, and returns how often the session tried to segment them.
    size_t sendRun(time_t const now, size_t const i, sockaddr_in const& to)
    {
        blockingRunInSessionThread([&] {
            tr_timeUpdate(now);
            auto const buf = std::vector<uint8_t>(1000U, 7U);
            for (int n = 0; n < 3; ++n) {
                udpCore()->sendto_soon(std::data(buf), std::size(buf), reinterpret_cast<sockaddr const*>(&to), sizeof(to));
            }
        });
        for (int n = 0; n < 3; ++n) {
            auto buf = std::array<uint8_t, 65536>{};
            auto const len = recv(receivers_[i], std::data(buf), std::size(buf), 0);
            EXPECT_EQ(1000, len) << tr_net_strerror(sockerrno);
        }

        auto const address = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&to))->display_name();
        auto const prefix = "UDP segmentation refused for " + address + ":";
        return static_cast<size_t>(
            std::ranges::count_if(tr_logGetQueue(), [&prefix](auto const& msg) { return msg.message.starts_with(prefix); }));
    }
#endif

#ifdef UDP_SEGMENT
    // Sends `iovs` from tx_ to `to` as one run that the kernel cuts into datagrams of `segment_size`.
    // Returns false if the kernel refuses the run.
    [[nodiscard]] bool sendSegmented(sockaddr_in to, std::span<iovec> const iovs, uint16_t const segment_size) const
    {
        alignas(cmsghdr) auto control = std::array<unsigned char, CMSG_SPACE(sizeof(segment_size))>{};
        auto msg = msghdr{};
        msg.msg_name = &to;
        msg.msg_namelen = sizeof(to);
        msg.msg_iov = std::data(iovs);
        msg.msg_iovlen = std::size(iovs);
        msg.msg_control = std::data(control);
        msg.msg_controllen = std::size(control);
        auto* const cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_UDP;
        cmsg->cmsg_type = UDP_SEGMENT;
        cmsg->cmsg_len = CMSG_LEN(sizeof(segment_size));
        std::memcpy(CMSG_DATA(cmsg), &segment_size, sizeof(segment_size));
        return sendmsg(tx_, &msg, 0) >= 0;
    }

    // Opens tx_ and checks that a run sent with UDP_SEGMENT arrives as datagrams of the segment size.
    // Returns why it doesn't, or nothing if it does. qemu-user hands the segment size to the host
    // kernel in the guest's byte order, so on a big-endian guest the run arrives whole.
    [[nodiscard]] std::optional<std::string> segmentationProblem()
    {
        tx_ = socket(AF_INET, SOCK_DGRAM, 0);
        if (!is_valid_socket(tx_)) {
            return tr_net_strerror(sockerrno);
        }

        auto to = sockaddr_in{};
        bindReceiver(receivers_.emplace_back(TR_BAD_SOCKET), to);
        if (::testing::Test::HasFatalFailure()) {
            return "no receiver";
        }

        auto run = std::array<uint8_t, 200>{};
        auto iov = iovec{ .iov_base = std::data(run), .iov_len = std::size(run) };
        if (!sendSegmented(to, std::span{ &iov, 1U }, 100U)) {
            return "the kernel can't segment: " + tr_net_strerror(sockerrno);
        }

        if (auto const n = recv(receivers_.back(), std::data(run), std::size(run), 0); n != 100) {
            return fmt::format("a run segmented into 100-byte datagrams arrives as {} bytes (qemu-user?)", n);
        }

        return {};
    }

    // Opens tx_ and checks that a run sent from it reaches the session as one coalesced read.
    // Returns why it doesn't, or nothing if it does.
    [[nodiscard]] std::optional<std::string> coalescedReadProblem()
    {
#ifdef UDP_GRO
        // Without UDP_GRO, the kernel splits the run before the session reads it, and nothing is tested.
        auto gro = int{};
        auto gro_len = socklen_t{ sizeof(gro) };
        if (getsockopt(udpCore()->socket4(), IPPROTO_UDP, UDP_GRO, &gro, &gro_len) != 0 || gro == 0) {
            return "the session's socket doesn't coalesce reads (no recvmmsg() or UDP_GRO)";
        }
#endif
        return segmentationProblem();
    }
#endif

    // A UDP tracker message: a 32-bit action between 0 and 3, then `tag` to the end.
    [[nodiscard]] static std::vector<uint8_t> trackerMessage(size_t const size, uint8_t const tag)
    {
        auto msg = std::vector<uint8_t>(size, tag);
        msg[0] = msg[1] = msg[2] = 0U;
        msg[3] = 1U;
        return msg;
    }

#ifdef __linux__
    // `N` loopback addresses nothing listens on: each bound, then closed.
    template<size_t N>
    static std::array<sockaddr_in, N> closedPorts()
    {
        auto socks = std::array<tr_socket_t, N>{};
        socks.fill(TR_BAD_SOCKET);
        auto addrs = std::array<sockaddr_in, N>{};
        for (size_t i = 0; i < N; ++i) {
            bindReceiver(socks[i], addrs[i]);
        }
        for (auto const sock : socks) {
            if (is_valid_socket(sock)) {
                tr_net_close_socket(sock);
            }
        }
        return addrs;
    }

    // Queues a "port unreachable" on the session's IPv4 socket, which fails its next send once.
    // `send` sends a tracker message to a receiver after that; the message must arrive, and
    // nothing be logged at warn level. Runs in the session thread, so the report stays queued.
    void checkSendAfterIcmpError(std::function<void(std::vector<uint8_t> const&, sockaddr_in const&)> const& send)
    {
        recordLog(TR_LOG_WARN);
        auto to = sockaddr_in{};
        bindReceiver(receivers_.emplace_back(TR_BAD_SOCKET), to);
        auto const [closed] = closedPorts<1>();
        ASSERT_FALSE(HasFatalFailure());

        auto const msg = trackerMessage(100U, 7U);
        blockingRunInSessionThread([&] {
            auto const probe = std::array<uint8_t, 30>{};
            udpCore()->sendto(std::data(probe), std::size(probe), reinterpret_cast<sockaddr const*>(&closed), sizeof(closed));
            auto pfd = pollfd{ .fd = udpCore()->socket4(), .events = 0, .revents = 0 };
            EXPECT_EQ(1, poll(&pfd, 1, 1000)) << tr_net_strerror(sockerrno);
            EXPECT_NE(0, pfd.revents & POLLERR) << "no ICMP error queued";
            send(msg, to);
        });

        auto buf = std::array<uint8_t, 200>{};
        EXPECT_EQ(std::ssize(msg), recv(receivers_.back(), std::data(buf), std::size(buf), 0)) << tr_net_strerror(sockerrno);
        for (auto const& logged : tr_logGetQueue()) {
            ADD_FAILURE() << "logged: " << logged.message;
        }
    }
#endif

#if defined(__linux__) && defined(WITH_UTP)
    // Opens a µTP connection to `to` whose error goes to utp_errors_. Session thread only.
    void utpConnect(sockaddr_in const& to)
    {
        utpConnect(reinterpret_cast<sockaddr const*>(&to));
    }

    void utpConnect(sockaddr const* const to)
    {
        auto const address = tr_socket_address::from_sockaddr(to);
        ASSERT_TRUE(address);
        auto sock = tr_peer_socket_utp::create(
            *address,
            session_->utp_context,
            session_->timerMaker(),
            session_->utp_receive_window,
            false);
        ASSERT_TRUE(sock);
        sock->set_error_cb([this](tr_error const& error) { utp_errors_.push_back(error.code()); });
        utp_sockets_.push_back(std::move(sock));
    }

    std::vector<std::shared_ptr<tr_peer_socket_utp>> utp_sockets_; // session thread only
    std::vector<int> utp_errors_; // written on the session thread
#endif

    tr_socket_t rx_ = TR_BAD_SOCKET;
    tr_socket_t tx_ = TR_BAD_SOCKET;
    Messages tracker_messages_; // written on the session thread
    Messages dht_messages_; // written on the session thread

    std::vector<tr_socket_t> receivers_;

private:
    bool recording_ = false;
    std::optional<tr_log_level> old_log_level_;
    std::unique_ptr<tr_announcer_udp> announcer_udp_;
    std::unique_ptr<tr_dht> dht_;
};
} // namespace

// A datagram larger than any µTP packet still reaches its handler whole.
TEST_F(UdpTest, readsALargeDatagramWhole)
{
    recordMessages();

    tx_ = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(is_valid_socket(tx_)) << tr_net_strerror(sockerrno);
    auto const to = sessionAddress();
    auto const msg = trackerMessage(9000U, 7U);
    ASSERT_EQ(
        static_cast<TR_IF_WIN32(int, ssize_t)>(std::size(msg)),
        sendto(
            tx_,
            reinterpret_cast<char const*>(std::data(msg)),
            static_cast<TR_IF_WIN32(int, size_t)>(std::size(msg)),
            0,
            reinterpret_cast<sockaddr const*>(&to),
            sizeof(to)))
        << tr_net_strerror(sockerrno);

    ASSERT_TRUE(waitForInSessionThread([this] { return !std::empty(tracker_messages_); }, 5000));
    auto const received = blockingRunInSessionThread([this] { return tracker_messages_; });
    ASSERT_EQ(1U, std::size(received));
    EXPECT_EQ(msg, received.front());
}

// One coalesced read holding datagrams of one size, the last shorter, reaches each handler as
// the datagrams that were sent. A DHT message is zero-terminated after its end, which must not
// overwrite the next datagram's first byte.
TEST_F(UdpTest, splitsACoalescedReadIntoItsDatagrams)
{
#ifdef UDP_SEGMENT
    if (auto const problem = coalescedReadProblem()) {
        GTEST_SKIP() << *problem;
    }
    recordMessages();

    auto dht1 = std::vector<uint8_t>(100U, 'd');
    auto dht2 = std::vector<uint8_t>(100U, 'e');
    dht2[0] = 'd';
    auto tracker = trackerMessage(60U, 9U);

    auto iovs = std::array<iovec, 3>{ {
        { .iov_base = std::data(dht1), .iov_len = std::size(dht1) },
        { .iov_base = std::data(dht2), .iov_len = std::size(dht2) },
        { .iov_base = std::data(tracker), .iov_len = std::size(tracker) },
    } };
    ASSERT_TRUE(sendSegmented(sessionAddress(), iovs, 100U)) << tr_net_strerror(sockerrno);

    ASSERT_TRUE(waitForInSessionThread([this] { return std::size(dht_messages_) + std::size(tracker_messages_) >= 3U; }, 5000));
    EXPECT_EQ((Messages{ dht1, dht2 }), blockingRunInSessionThread([this] { return dht_messages_; }));
    EXPECT_EQ(Messages{ tracker }, blockingRunInSessionThread([this] { return tracker_messages_; }));
#else
    GTEST_SKIP() << "no UDP_SEGMENT to send a coalescable run with";
#endif
}

// GRO merges datagrams of one flow and one size whatever protocol they carry, so a µTP packet and a
// DHT message of the same length can share a read. Each is routed by its own first byte.
TEST_F(UdpTest, routesEachDatagramOfACoalescedReadByItsOwnProtocol)
{
#ifdef UDP_SEGMENT
    if (auto const problem = coalescedReadProblem()) {
        GTEST_SKIP() << *problem;
    }
    recordMessages();

    // A µTP ST_DATA packet: a 20-byte header, then a 24-byte BitTorrent "request".
    auto utp = std::vector<uint8_t>(44U, 0U);
    utp[0] = 0x01U; // type ST_DATA (0), version 1
    // A DHT error message of the same length.
    auto const dht_str = std::string_view{ "d1:eli201e16:16 character msge1:t2:aa1:y1:ee" };
    auto dht = std::vector<uint8_t>(std::begin(dht_str), std::end(dht_str));
    ASSERT_EQ(std::size(utp), std::size(dht));

    auto iovs = std::array<iovec, 3>{ {
        { .iov_base = std::data(utp), .iov_len = std::size(utp) },
        { .iov_base = std::data(dht), .iov_len = std::size(dht) },
        { .iov_base = std::data(utp), .iov_len = std::size(utp) },
    } };
    ASSERT_TRUE(sendSegmented(sessionAddress(), iovs, static_cast<uint16_t>(std::size(utp)))) << tr_net_strerror(sockerrno);

    ASSERT_TRUE(waitForInSessionThread([this] { return !std::empty(dht_messages_); }, 5000));
    EXPECT_EQ(Messages{ dht }, blockingRunInSessionThread([this] { return dht_messages_; }));
#else
    GTEST_SKIP() << "no UDP_SEGMENT to send a coalescable run with";
#endif
}

// Batched sends must reach a receiver without UDP_GRO with every datagram's own size
// and payload, whatever mix of sizes goes out in one batch.
TEST_F(UdpTest, batchedSendsKeepDatagramBoundaries)
{
#ifdef UDP_SEGMENT
    // The session segments runs of these batches where the kernel can.
    if (auto const problem = segmentationProblem()) {
        GTEST_SKIP() << *problem;
    }
#endif

    auto addr = sockaddr_in{};
    ASSERT_NO_FATAL_FAILURE(bindReceiver(rx_, addr));

    auto const batches = std::vector<std::vector<size_t>>{
        { 44, 44, 36 }, // shorter last datagram
        { 44, 36, 44 }, // shorter datagram in the middle
        { 44, 36, 36, 44, 44 }, // run of shorter ones
        { 36, 44, 44 }, // longer after shorter
        { 1200, 1200, 1200, 20, 1200, 600, 1200 },
    };

    for (auto const& sizes : batches) {
        blockingRunInSessionThread([&] {
            auto tag = uint8_t{ 1 };
            for (auto const size : sizes) {
                auto const buf = std::vector<uint8_t>(size, tag++);
                udpCore()->sendto_soon(std::data(buf), std::size(buf), reinterpret_cast<sockaddr const*>(&addr), sizeof(addr));
            }
        });

        auto tag = uint8_t{ 1 };
        for (auto const size : sizes) {
            auto buf = std::array<uint8_t, 65536>{};
            auto const n = recv(
                rx_,
                reinterpret_cast<char*>(std::data(buf)),
                static_cast<TR_IF_WIN32(int, size_t)>(std::size(buf)),
                0);
            ASSERT_GE(n, 0) << tr_net_strerror(sockerrno);
            EXPECT_EQ(size, static_cast<size_t>(n));
            EXPECT_TRUE(std::all_of(std::data(buf), std::data(buf) + n, [tag](auto b) { return b == tag; }))
                << "datagram " << int{ tag } << " has bytes of another";
            ++tag;
        }
    }
}

// More datagrams than the send queue holds (SendQueue::Capacity, 64) flush it while they are being
// added; every datagram still arrives, in order.
TEST_F(UdpTest, sendsMoreDatagramsThanTheQueueHolds)
{
#ifdef UDP_SEGMENT
    // The session segments runs of these datagrams where the kernel can.
    if (auto const problem = segmentationProblem()) {
        GTEST_SKIP() << *problem;
    }
#endif

    auto addr = sockaddr_in{};
    ASSERT_NO_FATAL_FAILURE(bindReceiver(rx_, addr));

    // Two full queues and two more: two flushes while adding, then one by the flush event.
    static auto constexpr Count = size_t{ (64U * 2U) + 2U };
    blockingRunInSessionThread([&] {
        for (size_t i = 0; i < Count; ++i) {
            auto const buf = std::vector<uint8_t>(100U, static_cast<uint8_t>(i));
            udpCore()->sendto_soon(std::data(buf), std::size(buf), reinterpret_cast<sockaddr const*>(&addr), sizeof(addr));
        }
    });

    for (size_t i = 0; i < Count; ++i) {
        auto buf = std::array<uint8_t, 65536>{};
        auto const n = recv(
            rx_,
            reinterpret_cast<char*>(std::data(buf)),
            static_cast<TR_IF_WIN32(int, size_t)>(std::size(buf)),
            0);
        ASSERT_EQ(100, n) << "datagram " << i << ": " << tr_net_strerror(sockerrno);
        EXPECT_EQ(static_cast<uint8_t>(i), buf[0]) << "datagram " << i << " arrived out of order";
    }
}

// What one callback queues goes out before the next callback runs, even one that is already due.
TEST_F(UdpTest, sendsQueuedDatagramsBeforeTheNextCallback)
{
    auto const receiver = LoopbackReceiver{ "127.0.0.1"sv };
    ASSERT_TRUE(receiver.ok());

    auto buf = std::array<char, 100>{};
    auto received = std::promise<std::optional<size_t>>{};
    session_->queue_session_thread([&] {
        session_->queue_session_thread([&] { received.set_value(receiver.receive(buf, 2s)); });
        udpCore()->sendto_soon(std::data(buf), std::size(buf), receiver.addr(), receiver.addrLen());
    });
    EXPECT_EQ(std::size(buf), received.get_future().get());
}

// A datagram the kernel refuses is dropped alone: the datagrams queued before and after it arrive.
TEST_F(UdpTest, dropsOnlyTheDatagramThatFails)
{
#ifdef UDP_SEGMENT
    // The session segments runs of these datagrams where the kernel can.
    if (auto const problem = segmentationProblem()) {
        GTEST_SKIP() << *problem;
    }
#endif

    auto addr = sockaddr_in{};
    ASSERT_NO_FATAL_FAILURE(bindReceiver(rx_, addr));

    // Without SO_BROADCAST, the kernel refuses a send to the broadcast address (EACCES).
    auto broadcast = addr;
    broadcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    blockingRunInSessionThread([&] {
        for (uint8_t tag = 1; tag <= 7; ++tag) {
            auto const buf = std::vector<uint8_t>(100U, tag);
            auto const& to = tag == 4 ? broadcast : addr;
            udpCore()->sendto_soon(std::data(buf), std::size(buf), reinterpret_cast<sockaddr const*>(&to), sizeof(to));
        }
    });

    for (auto const tag : { 1, 2, 3, 5, 6, 7 }) {
        auto buf = std::array<uint8_t, 65536>{};
        auto const n = recv(
            rx_,
            reinterpret_cast<char*>(std::data(buf)),
            static_cast<TR_IF_WIN32(int, size_t)>(std::size(buf)),
            0);
        ASSERT_EQ(100, n) << "datagram " << tag << ": " << tr_net_strerror(sockerrno);
        EXPECT_EQ(tag, buf[0]);
    }
}

// A run the kernel refuses to segment goes out as single datagrams, and segmentation to that
// address is tried again 600 s later (SendQueue::GsoRetrySeconds).
TEST_F(UdpTest, retriesRefusedSegmentationLater)
{
#ifdef UDP_SEGMENT
    auto addr = sockaddr_in{};
    ASSERT_NO_FATAL_FAILURE(bindReceiver(receivers_.emplace_back(TR_BAD_SOCKET), addr));
    ASSERT_NO_FATAL_FAILURE(refuseSegmentation());

    auto const t0 = time(nullptr);
    if (sendRun(t0, 0, addr) != 1U) {
        GTEST_SKIP() << "the session doesn't segment sends (no sendmmsg() or UDP_SEGMENT)";
    }
    EXPECT_EQ(0U, sendRun(t0 + 599, 0, addr)) << "the refusal was forgotten early";
    EXPECT_EQ(1U, sendRun(t0 + 600, 0, addr)) << "segmentation wasn't tried again";

    blockingRunInSessionThread([] { tr_timeUpdate(time(nullptr)); });
#else
    GTEST_SKIP() << "no UDP_SEGMENT to refuse";
#endif
}

// Refusals from more addresses than the session keeps (8) turn segmentation off for the whole socket,
// until 600 s later.
TEST_F(UdpTest, stopsSegmentingWhenNineAddressesRefuse)
{
#ifdef UDP_SEGMENT
    auto addrs = std::array<sockaddr_in, 10>{};
    for (auto& addr : addrs) {
        ASSERT_NO_FATAL_FAILURE(bindReceiver(receivers_.emplace_back(TR_BAD_SOCKET), addr));
    }
    auto const unrefused = std::size(addrs) - 1U;
    ASSERT_NO_FATAL_FAILURE(refuseSegmentation());

    auto const t0 = time(nullptr);
    if (sendRun(t0, 0, addrs[0]) != 1U) {
        GTEST_SKIP() << "the session doesn't segment sends (no sendmmsg() or UDP_SEGMENT)";
    }
    for (size_t i = 1; i < unrefused; ++i) {
        EXPECT_EQ(1U, sendRun(t0, i, addrs[i])) << "address " << i;
    }

    EXPECT_EQ(0U, sendRun(t0, unrefused, addrs[unrefused])) << "an address that never refused still segments";
    EXPECT_EQ(1U, sendRun(t0 + 600, unrefused, addrs[unrefused])) << "segmentation wasn't tried again";

    blockingRunInSessionThread([] { tr_timeUpdate(time(nullptr)); });
#else
    GTEST_SKIP() << "no UDP_SEGMENT to refuse";
#endif
}
#ifdef WITH_UTP
// The UDP sockets open before the µTP context exists, so the context must still get the
// receive window that fits them: a whole window may arrive at once.
TEST_F(UdpTest, utpWindowsFitUdpSocketBuffers)
{
    struct Sizes {
        int rcvbuf = 0;
        int rcv_window = -1;
    };
    auto done = std::promise<Sizes>{};
    session_->run_in_session_thread([&] {
        auto sizes = Sizes{};
        if (session_->udp_core_) {
            sizes.rcvbuf = session_->udp_core_->receive_buffer();
        }
        if (session_->utp_context != nullptr) {
            sizes.rcv_window = session_->utp_receive_window;
        }
        done.set_value(sizes);
    });
    auto const sizes = done.get_future().get();

    ASSERT_GT(sizes.rcvbuf, 0);
    auto const rcv_window = tr_peer_socket_utp::socket_window(sizes.rcvbuf);
    if (rcv_window == tr_peer_socket_utp::socket_window(0)) {
        // libutp starts at this window, so a match would not show that it was applied
        GTEST_SKIP() << "the UDP sockets hold a full window (raised rmem_max, or CAP_NET_ADMIN)";
    }
    EXPECT_EQ(rcv_window, sizes.rcv_window);
}

// The same on any host: a receive buffer smaller than a full window lowers the receive
// window to fit it. UTP_RCVBUF, the data a connection may hold unread, and UTP_SNDBUF stay
// at libutp's full window.
TEST_F(SessionTest, utpWindowsFollowSmallUdpBuffers)
{
    static auto constexpr RcvBuf = 2 * 64 * 1024;

    struct Windows {
        int rcv = -1;
        int rcvbuf = -1;
        int sndbuf = -1;
    };
    auto done = std::promise<Windows>{};
    session_->run_in_session_thread([&] {
        auto* const ctx = session_->utp_context;
        if (ctx == nullptr) {
            done.set_value({});
            return;
        }
        tr_utp_set_udp_buffers(session_, RcvBuf);
        done.set_value(
            { .rcv = session_->utp_receive_window,
              .rcvbuf = utp_context_get_option(ctx, UTP_RCVBUF),
              .sndbuf = utp_context_get_option(ctx, UTP_SNDBUF) });
    });
    auto const windows = done.get_future().get();

    EXPECT_EQ(tr_peer_socket_utp::socket_window(RcvBuf), windows.rcv);
    EXPECT_EQ(tr_peer_socket_utp::socket_window(0), windows.rcvbuf);
    EXPECT_EQ(tr_peer_socket_utp::socket_window(0), windows.sndbuf);
}

// libutp asks for the ceiling at the SYN. A loopback route is the same from any bind address.
TEST_F(SessionTest, utpProbesUpToTheRouteMtu)
{
    if (!tr_net_dont_fragment_option(AF_INET) || !tr_net_dont_fragment_option(AF_INET6)) {
        GTEST_SKIP() << "no don't-fragment option for probes";
    }

    for (auto const address : { "127.0.0.1"sv, "::1"sv }) {
        auto const [ss, sslen] = tr_socket_address::to_sockaddr(*tr_address::from_string(address), tr_port::from_host(9));
        auto const* const to = reinterpret_cast<sockaddr const*>(&ss);
        auto args = utp_callback_arguments{};
        args.address = to; // NOLINT(cppcoreguidelines-pro-type-union-access)
        args.address_len = sslen; // NOLINT(cppcoreguidelines-pro-type-union-access)

        auto const ceiling = blockingRunInSessionThread([this, to, sslen] {
            auto* const sock = utp_create_socket(session_->utp_context);
            EXPECT_EQ(0, utp_connect(sock, to, sslen));
            auto const ret = utp_get_stats(sock)->mtu_ceiling;
            utp_close(sock);
            return ret;
        });
        EXPECT_EQ(utp_route_udp_mtu(&args), ceiling) << address;
    }
}
#endif

TEST_F(SessionTest, queuedTorrentStartsWhenASlotFrees)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);

    tr_sessionSetQueueEnabled(session_, tr_direction::Down, true);
    tr_sessionSetQueueSize(session_, tr_direction::Down, 0);
    tr_torrentStart(tor);
    EXPECT_TRUE(tor->is_queued(tr_direction::Down));

    tr_sessionSetQueueSize(session_, tr_direction::Down, 1);
    EXPECT_TRUE(waitForStart(tor));
}

// The kernel's "port unreachable" ends a µTP connect at once. Without it, libutp's first SYN timeout
// alone is 3 s.
TEST_F(UdpTest, utpConnectToClosedPortFailsFast)
{
#if defined(__linux__) && defined(WITH_UTP)
    auto const [to] = closedPorts<1>();
    ASSERT_FALSE(HasFatalFailure());
    blockingRunInSessionThread([&] { utpConnect(to); });

    ASSERT_TRUE(waitForInSessionThread([this] { return !std::empty(utp_errors_); }, 1000));
    EXPECT_EQ(std::vector{ ECONNREFUSED }, blockingRunInSessionThread([this] { return utp_errors_; }));
#else
    GTEST_SKIP() << "no kernel ICMP reports to read (IP_RECVERR), or no µTP";
#endif
}

// The same over IPv6: the report is ICMPv6, whose "port unreachable" is 1/4, not ICMP's 3/3.
TEST_F(UdpTest, utpConnectToClosedIpv6PortFailsFast)
{
#if defined(__linux__) && defined(WITH_UTP)
    if (!is_valid_socket(udpCore()->socket6())) {
        GTEST_SKIP() << "no IPv6 UDP socket";
    }
    // a loopback port nothing listens on: bound, then closed
    auto to = sockaddr_in6{};
    to.sin6_family = AF_INET6;
    to.sin6_addr = in6addr_loopback;
    auto const sock = socket(AF_INET6, SOCK_DGRAM, 0);
    ASSERT_TRUE(is_valid_socket(sock)) << tr_net_strerror(sockerrno);
    auto const bound = bind(sock, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0;
    auto tolen = socklen_t{ sizeof(to) };
    EXPECT_EQ(0, getsockname(sock, reinterpret_cast<sockaddr*>(&to), &tolen)) << tr_net_strerror(sockerrno);
    tr_net_close_socket(sock);
    if (!bound) {
        GTEST_SKIP() << "no IPv6 loopback";
    }

    blockingRunInSessionThread([&] { utpConnect(reinterpret_cast<sockaddr const*>(&to)); });

    ASSERT_TRUE(waitForInSessionThread([this] { return !std::empty(utp_errors_); }, 1000));
    EXPECT_EQ(std::vector{ ECONNREFUSED }, blockingRunInSessionThread([this] { return utp_errors_; }));
#else
    GTEST_SKIP() << "no kernel ICMP reports to read (IPV6_RECVERR), or no µTP";
#endif
}

// Reports queued together are all read in one wake-up, and a datagram queued with them still is.
TEST_F(UdpTest, drainsEveryQueuedIcmpReport)
{
#if defined(__linux__) && defined(WITH_UTP)
    recordMessages();
    tx_ = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(is_valid_socket(tx_)) << tr_net_strerror(sockerrno);
    auto const ports = closedPorts<3>();
    ASSERT_FALSE(HasFatalFailure());

    auto const msg = trackerMessage(100U, 7U);
    auto const session = sessionAddress();
    blockingRunInSessionThread([&] {
        for (auto const& to : ports) {
            utpConnect(to);
        }
        EXPECT_EQ(
            static_cast<ssize_t>(std::size(msg)),
            ::sendto(tx_, std::data(msg), std::size(msg), 0, reinterpret_cast<sockaddr const*>(&session), sizeof(session)))
            << tr_net_strerror(sockerrno);
    });

    ASSERT_TRUE(
        waitForInSessionThread([this] { return std::size(utp_errors_) == 3U && !std::empty(tracker_messages_); }, 1000));
    EXPECT_EQ(std::vector(3U, ECONNREFUSED), blockingRunInSessionThread([this] { return utp_errors_; }));
    EXPECT_EQ(msg, blockingRunInSessionThread([this] { return tracker_messages_.front(); }));
#else
    GTEST_SKIP() << "no kernel ICMP reports to read (IP_RECVERR), or no µTP";
#endif
}

// A queued report wakes the read callback until it is read: the callback must read it, not spin.
TEST_F(UdpTest, icmpReportDoesNotSpin)
{
#if defined(__linux__) && defined(WITH_UTP)
    auto const [to] = closedPorts<1>();
    ASSERT_FALSE(HasFatalFailure());
    blockingRunInSessionThread([&] { utpConnect(to); });
    // the report is queued on loopback well within this
    std::this_thread::sleep_for(100ms);

    // the session thread's own: the other threads of the test process do not count
    auto const cpu_time = [this] {
        return blockingRunInSessionThread([] {
            auto usage = rusage{};
            EXPECT_EQ(0, getrusage(RUSAGE_THREAD, &usage)) << tr_net_strerror(errno);
            auto const total = [](timeval const& tv) {
                return std::chrono::seconds{ tv.tv_sec } + std::chrono::microseconds{ tv.tv_usec };
            };
            return total(usage.ru_utime) + total(usage.ru_stime);
        });
    };
    auto const before = cpu_time();
    std::this_thread::sleep_for(300ms);
    EXPECT_LT(cpu_time() - before, 50ms);
#else
    GTEST_SKIP() << "no kernel ICMP reports to read (IP_RECVERR), or no µTP";
#endif
}

// A queued ICMP error fails the socket's next send once, whatever its address: the send is tried again.
TEST_F(UdpTest, sendAfterIcmpErrorIsNotLost)
{
#ifdef __linux__
    checkSendAfterIcmpError([this](std::vector<uint8_t> const& msg, sockaddr_in const& to) {
        udpCore()->sendto(std::data(msg), std::size(msg), reinterpret_cast<sockaddr const*>(&to), sizeof(to));
    });
#else
    GTEST_SKIP() << "no kernel ICMP reports (IP_RECVERR)";
#endif
}

// The same for the DHT, which sends on the session's socket itself.
TEST_F(UdpTest, dhtSendAfterIcmpErrorIsNotLost)
{
#ifdef __linux__
    checkSendAfterIcmpError([this](std::vector<uint8_t> const& msg, sockaddr_in const& to) {
        EXPECT_EQ(
            static_cast<int>(std::size(msg)),
            dht_sendto(
                udpCore()->socket4(),
                std::data(msg),
                static_cast<int>(std::size(msg)),
                0,
                reinterpret_cast<sockaddr const*>(&to),
                sizeof(to)))
            << tr_net_strerror(sockerrno);
    });
#else
    GTEST_SKIP() << "no kernel ICMP reports (IP_RECVERR)";
#endif
}

// The same for a batched send (sendmmsg()).
TEST_F(UdpTest, batchedSendAfterIcmpErrorIsNotLost)
{
#ifdef __linux__
    checkSendAfterIcmpError([this](std::vector<uint8_t> const& msg, sockaddr_in const& to) {
        udpCore()->sendto_soon(std::data(msg), std::size(msg), reinterpret_cast<sockaddr const*>(&to), sizeof(to));
    });
#else
    GTEST_SKIP() << "no kernel ICMP reports (IP_RECVERR)";
#endif
}

// A send whose retry fails again with the same error is dropped and logged once, at warn level: the
// error is the local stack's, not a queued report. The next datagram of the same flush still goes out.
// Linux fails a send to the loopback broadcast address without SO_BROADCAST with EACCES every time,
// an error a queued ICMP report can carry too.
TEST_F(UdpTest, sendRetriesOnlyOnce)
{
#ifdef __linux__
    recordLog(TR_LOG_DEBUG);
    auto to = sockaddr_in{};
    bindReceiver(receivers_.emplace_back(TR_BAD_SOCKET), to);
    ASSERT_FALSE(HasFatalFailure());
    auto broadcast = sockaddr_in{};
    broadcast.sin_family = AF_INET;
    broadcast.sin_port = htons(9);
    broadcast.sin_addr.s_addr = htonl(0x7fffffffU); // 127.255.255.255

    auto const msg = trackerMessage(100U, 7U);
    blockingRunInSessionThread([&] {
        udpCore()->sendto(std::data(msg), std::size(msg), reinterpret_cast<sockaddr const*>(&broadcast), sizeof(broadcast));
        udpCore()
            ->sendto_soon(std::data(msg), std::size(msg), reinterpret_cast<sockaddr const*>(&broadcast), sizeof(broadcast));
        udpCore()->sendto_soon(std::data(msg), std::size(msg), reinterpret_cast<sockaddr const*>(&to), sizeof(to));
    });

    auto buf = std::array<uint8_t, 200>{};
    EXPECT_EQ(std::ssize(msg), recv(receivers_.back(), std::data(buf), std::size(buf), 0)) << tr_net_strerror(sockerrno);
    auto const logged = tr_logGetQueue();
    auto const n_failed = std::ranges::count_if(logged, [](auto const& entry) {
        return entry.message.starts_with("Couldn't send to 127.255.255.255:9:");
    });
    EXPECT_EQ(2, n_failed) << "one line per failed send, sendto() and the batch";
    for (auto const& entry : logged) {
        if (entry.message.starts_with("Couldn't send to 127.255.255.255:9:")) {
            EXPECT_EQ(TR_LOG_WARN, entry.level) << entry.message;
        }
    }
#else
    GTEST_SKIP() << "no kernel ICMP reports (IP_RECVERR)";
#endif
}

} // namespace tr::test
