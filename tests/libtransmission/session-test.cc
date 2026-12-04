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
#include <functional>
#include <future>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/time.h> // timeval
#endif

#include <gtest/gtest.h>

#ifdef WITH_UTP
#include <libutp/utp.h> // UTP_UDP_DONTFRAG
#endif

#include <libtransmission/transmission.h>

#include <libtransmission/bandwidth.h>
#include <libtransmission/constants.h>
#include <libtransmission/crypto-utils.h>
#include <libtransmission/file-utils.h> // tr_file_read(), tr_file_save()
#include <libtransmission/file.h>
#include <libtransmission/net.h>
#include <libtransmission/quark.h>
#include <libtransmission/session-id.h>
#include <libtransmission/session.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/tr-utp.h>
#include <libtransmission/utils.h>
#include <libtransmission/values.h>
#include <libtransmission/variant.h>
#include <libtransmission/version.h>

#include "test-fixtures.h"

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

TEST_F(SessionTest, honorsSettings)
{
    // Baseline: confirm that these settings are disabled by default
    EXPECT_FALSE(session_->isPortRandom());
    EXPECT_FALSE(tr_sessionUsesAltSpeedTime(session_));
    EXPECT_FALSE(tr_sessionIsRPCEnabled(session_));

    // Choose a setting from each of [tr_session, tr_session_alt_speeds, tr_rpc_server] to test all of them.
    // These are all `false` by default
    auto settings = tr_sessionGetDefaultSettings();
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

        // Windows can't send from the session's IPv6 address, a global one, to ::1
        blockingRunInSessionThread(
            [&] { udpCore()->sendto(std::data(Payload), std::size(Payload), receiver.addr(), receiver.addrLen(), false); });
        if (receiver.receive(buf, 1s) != std::size(Payload)) {
            continue;
        }

        auto const [before, after] = blockingRunInSessionThread([&] {
            auto const old = get_option();
            udpCore()->sendto(std::data(Payload), std::size(Payload), receiver.addr(), receiver.addrLen(), true);
            return std::pair{ old, get_option() };
        });
        EXPECT_EQ(before, after);

        // the datagram went out
        ASSERT_EQ(std::size(Payload), receiver.receive(buf, 5s));
        EXPECT_EQ(0, std::memcmp(std::data(Payload), std::data(buf), std::size(Payload)));
        ++n_checked;
    }

    if (n_checked == 0) {
        GTEST_SKIP() << "no don't-fragment option, or the session's UDP sockets can't reach loopback";
    }
}

namespace
{
class DontFragmentTest : public SessionTest
{
protected:
    void SetUp() override
    {
        SessionTest::SetUp();
#ifdef _WIN32
        GTEST_SKIP() << "Windows loopback delivers a datagram above its MTU whole, with or without don't-fragment";
#endif
    }

    // Sends `payload` to `to` from the session's UDP socket.
    using Send = std::function<void(std::vector<char> const& payload, LoopbackReceiver const& to, bool dont_fragment)>;

    // A datagram larger than loopback's MTU goes out in fragments, unless `send` sets don't-fragment.
    void expectDroppedOnlyWithDontFragment(Send const& send)
    {
        if (!is_valid_socket(udpCore()->socket6())) {
            GTEST_SKIP() << "no UDP IPv6 socket";
        }

        auto const receiver = LoopbackReceiver{ "::1" };
        if (!receiver.ok()) {
            GTEST_SKIP() << "no IPv6 loopback";
        }

        // A 65548-byte IPv6 packet: above loopback's MTU on Linux (65536), macOS and FreeBSD (16384).
        // IPv4 can't go above Linux's: its packets end at 65535 bytes.
        auto const payload = std::vector<char>(65500U, 'x');
        auto buf = std::vector<char>(std::size(payload) + 1U);
        auto const send_and_receive = [&](bool const dont_fragment) {
            blockingRunInSessionThread([&] { send(payload, receiver, dont_fragment); });
            return receiver.receive(buf, 500ms);
        };

        if (send_and_receive(false) != std::size(payload)) {
            GTEST_SKIP() << "this system doesn't send a fragmented datagram this large";
        }
        EXPECT_EQ(std::nullopt, send_and_receive(true));
    }
};
} // namespace

TEST_F(DontFragmentTest, udpSendIsNotFragmented)
{
    expectDroppedOnlyWithDontFragment([this](auto const& payload, auto const& to, bool const dont_fragment) {
        udpCore()->sendto(std::data(payload), std::size(payload), to.addr(), to.addrLen(), dont_fragment);
    });
}

#ifdef WITH_UTP
// libutp marks its MTU probes UTP_UDP_DONTFRAG.
TEST_F(DontFragmentTest, utpProbeIsNotFragmented)
{
    expectDroppedOnlyWithDontFragment([this](auto const& payload, auto const& to, bool const dont_fragment) {
        tr_utp_send_to(
            session_,
            reinterpret_cast<uint8_t const*>(std::data(payload)),
            std::size(payload),
            to.addr(),
            to.addrLen(),
            dont_fragment ? uint32_t{ UTP_UDP_DONTFRAG } : 0U);
    });
}

// The session refuses an incoming µTP connection while µTP is off or the peer limit is reached.
TEST_F(SessionTest, utpRefusesSynWhenNotAccepting)
{
    // Whether the session answers a µTP SYN from a fresh loopback socket.
    auto const answers_syn = [this] {
        auto const peer = LoopbackReceiver{ "127.0.0.1" };
        EXPECT_TRUE(peer.ok());

        // A BEP 29 header: version 1, type ST_SYN (4), no extensions, connection id 0x1234;
        // timestamps, window, seq_nr and ack_nr zero.
        auto const syn = std::array<uint8_t, 20>{ 0x41, 0x00, 0x12, 0x34 };
        blockingRunInSessionThread(
            [&] { (void)tr_utp_packet(std::data(syn), std::size(syn), peer.addr(), peer.addrLen(), session_); });

        // the reply to an accepted SYN is an ST_STATE; a refused SYN gets none
        auto buf = std::array<char, 1500>{};
        return peer.receive(buf, 500ms).has_value();
    };

    if (!answers_syn()) {
        GTEST_SKIP() << "the session's UDP socket can't reach IPv4 loopback";
    }

    tr_sessionSetUTPEnabled(session_, false);
    EXPECT_FALSE(answers_syn());
    tr_sessionSetUTPEnabled(session_, true);

    // queued after the re-enable, which writes back a copy of all settings
    blockingRunInSessionThread([this] { tr_sessionSetPeerLimit(session_, 0); });
    EXPECT_FALSE(answers_syn());
}
#endif

} // namespace tr::test
