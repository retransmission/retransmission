// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno> // EINVAL
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <libtransmission/transmission.h>

#include <libtransmission/block-data.h>
#include <libtransmission/error.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/log.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/types.h>
#include <libtransmission/values.h>
#include <libtransmission/variant.h>

#include "session-fixtures.h"

using TorrentTest = tr::test::SessionTest;
using tr::Values::Percent;
using tr::Values::Ratio;

namespace
{
auto constexpr TorFilenames = std::array{
    "Android-x86 8.1 r6 iso.torrent"sv,
    "debian-11.2.0-amd64-DVD-1.iso.torrent"sv,
    "ubuntu-18.04.6-desktop-amd64.iso.torrent"sv,
    "ubuntu-20.04.4-desktop-amd64.iso.torrent"sv,
};

[[nodiscard]] std::future<std::vector<tr_stat>> statAsync(tr_session* const session)
{
    // shared, so that a callback that runs after the caller stops waiting still has its promise
    auto const promise = std::make_shared<std::promise<std::vector<tr_stat>>>();
    auto future = promise->get_future();
    tr_torrentStatAsync(session, [promise](std::vector<tr_stat> stats) { promise->set_value(std::move(stats)); });
    return future;
}

void writeBytesAt(std::string_view const path, uint64_t const offset, uint64_t const size, uint8_t const value)
{
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);
    auto const buf = std::vector<uint8_t>(size, value);
    EXPECT_TRUE(tr_sys_file_write_at(fd, std::data(buf), std::size(buf), offset, nullptr));
    EXPECT_TRUE(tr_sys_file_close(fd));
}

void saveZeroPiece(tr_torrent* const tor, tr_piece_index_t const piece)
{
    auto const [begin, end] = tor->block_span_for_piece(piece);
    for (auto block = begin; block < end; ++block) {
        ASSERT_TRUE(tor->on_block_received(block));
        auto data = std::make_unique<tr::LocalData::BlockData>();
        data->resize(tor->block_size(block));
        std::ranges::fill(*data, uint8_t{ 0U });
        tor->save_block(block, std::move(data));
    }
}
} // namespace

TEST_F(TorrentTest, verifyOnCompletionPreservesRunningState)
{
    tr_sessionSetCompleteVerifyEnabled(session_, true);
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);

    auto const was_running = std::make_shared<std::promise<bool>>();
    auto result = was_running->get_future();
    tr_sessionSetCompletenessCallback(
        session_,
        [was_running](tr_torrent_id_t, tr_completeness const status, bool const running) {
            EXPECT_EQ(TR_SEED, status);
            was_running->set_value(running);
        });

    auto started = std::atomic<bool>{ false };
    auto const started_conn = tor->started_.connect_scoped([&started](tr_torrent*) { started = true; });
    tr_torrentStartNow(tor);
    ASSERT_TRUE(tr::test::waitFor([&started] { return started.load(); }, 5000));

    auto const verifies_before = verifiedCount();
    blockingRunInSessionThread([tor] { saveZeroPiece(tor, 0U); });

    ASSERT_EQ(std::future_status::ready, result.wait_for(5s));
    EXPECT_TRUE(result.get());
    EXPECT_TRUE(waitForVerify(tor, verifies_before));

    tr_sessionSetCompletenessCallback(session_, nullptr);
    tr_torrentRemove(tor, true);
}

TEST_F(TorrentTest, manualVerifyOfPausedTorrentReportsNotRunning)
{
    tr_sessionSetCompleteVerifyEnabled(session_, true);
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);

    auto const file = tor->find_file(0U);
    ASSERT_TRUE(file);
    writeBytesAt(file->filename(), 0U, tor->piece_size(0U), uint8_t{ 0U });

    auto const was_running = std::make_shared<std::promise<bool>>();
    auto result = was_running->get_future();
    tr_sessionSetCompletenessCallback(
        session_,
        [was_running](tr_torrent_id_t, tr_completeness const status, bool const running) {
            EXPECT_EQ(TR_SEED, status);
            was_running->set_value(running);
        });

    tr_torrentVerify(tor);

    ASSERT_EQ(std::future_status::ready, result.wait_for(5s));
    EXPECT_FALSE(result.get());

    tr_sessionSetCompletenessCallback(session_, nullptr);
    tr_torrentRemove(tor, true);
}

TEST_F(TorrentTest, verifyOnCompletionSkipsCallbackWhenCorrupt)
{
    tr_sessionSetCompleteVerifyEnabled(session_, true);
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);

    // Corrupt a piece the torrent thinks it already has so automatic verification fails.
    auto const file = tor->find_file(0U);
    ASSERT_TRUE(file);
    writeBytesAt(file->filename(), tor->piece_size(0U), 1U, uint8_t{ 1U });

    auto completeness_called = std::atomic<bool>{ false };
    tr_sessionSetCompletenessCallback(session_, [&completeness_called](tr_torrent_id_t, tr_completeness, bool) {
        completeness_called = true;
    });

    auto started = std::atomic<bool>{ false };
    auto const started_conn = tor->started_.connect_scoped([&started](tr_torrent*) { started = true; });
    tr_torrentStartNow(tor);
    ASSERT_TRUE(tr::test::waitFor([&started] { return started.load(); }, 5000));

    auto const verifies_before = verifiedCount();
    blockingRunInSessionThread([tor] { saveZeroPiece(tor, 0U); });

    ASSERT_TRUE(waitForVerify(tor, verifies_before));
    blockingRunInSessionThread([tor, &completeness_called] {
        EXPECT_FALSE(completeness_called.load());
        EXPECT_FALSE(tor->is_done());
    });

    tr_sessionSetCompletenessCallback(session_, nullptr);
    tr_torrentRemove(tor, true);
}

TEST_F(TorrentTest, queueMoveUp)
{
    static constexpr auto ExpectedQueuePosition = std::array{ 0, 1, 3, 2 };
    auto builder = tr_torrent_builder{ session_ };
    auto torrents = std::array<tr_torrent*, TorFilenames.size()>{};
    std::ranges::transform(TorFilenames, torrents.begin(), [this](auto const filename) {
        return torrentInitFromFile(filename);
    });
    auto const move_torrents = std::array{ torrents[0], torrents[1], torrents[3] };

    // Pre-test sanity checks
    for (size_t i = 0; i < torrents.size(); ++i) {
        ASSERT_EQ(i, torrents[i]->queue_position());
        ASSERT_EQ(i + 1U, torrents[i]->id());
    }

    blockingRunInSessionThread([&] { tr_torrent::queue_move_up(move_torrents); });

    for (size_t i = 0; i < ExpectedQueuePosition.size(); ++i) {
        EXPECT_EQ(ExpectedQueuePosition[i], torrents[i]->queue_position()) << i;
    }
}

TEST_F(TorrentTest, queueMoveDown)
{
    static constexpr auto ExpectedQueuePosition = std::array{ 1, 0, 2, 3 };
    auto builder = tr_torrent_builder{ session_ };
    auto torrents = std::array<tr_torrent*, TorFilenames.size()>{};
    std::ranges::transform(TorFilenames, torrents.begin(), [this](auto const filename) {
        return torrentInitFromFile(filename);
    });
    auto const move_torrents = std::array{ torrents[0], torrents[2], torrents[3] };

    // Pre-test sanity checks
    for (size_t i = 0; i < torrents.size(); ++i) {
        ASSERT_EQ(i, torrents[i]->queue_position());
        ASSERT_EQ(i + 1U, torrents[i]->id());
    }

    blockingRunInSessionThread([&] { tr_torrent::queue_move_down(move_torrents); });

    for (size_t i = 0; i < ExpectedQueuePosition.size(); ++i) {
        EXPECT_EQ(ExpectedQueuePosition[i], torrents[i]->queue_position()) << i;
    }
}

TEST_F(TorrentTest, useSessionLimitsAffectsBothDirections)
{
    auto* const tor = torrentInitFromFile(TorFilenames[0]);
    ASSERT_NE(nullptr, tor);

    EXPECT_TRUE(tor->bandwidth().are_parent_limits_honored(tr_direction::Up));
    EXPECT_TRUE(tor->bandwidth().are_parent_limits_honored(tr_direction::Down));

    tr_torrentUseSessionLimits(tor, false);
    EXPECT_FALSE(tor->bandwidth().are_parent_limits_honored(tr_direction::Up));
    EXPECT_FALSE(tor->bandwidth().are_parent_limits_honored(tr_direction::Down));

    tr_torrentUseSessionLimits(tor, true);
    EXPECT_TRUE(tor->bandwidth().are_parent_limits_honored(tr_direction::Up));
    EXPECT_TRUE(tor->bandwidth().are_parent_limits_honored(tr_direction::Down));
}

TEST_F(TorrentTest, groupLimitOfZeroStopsTransfers)
{
    auto* const tor = torrentInitFromFile(TorFilenames[0]);
    ASSERT_NE(nullptr, tor);
    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));

    blockingRunInSessionThread([this, tor] {
        auto& group = session_->getBandwidthGroup("group"sv);
        tor->set_bandwidth_group("group"sv);
        EXPECT_TRUE(tor->client_can_download());

        group.set_desired_speed(tr_direction::Down, {});
        group.set_limited(tr_direction::Down, true);
        EXPECT_FALSE(tor->client_can_download());
        EXPECT_TRUE(tor->client_can_upload());

        // the torrent ignores its group's limits, too
        tor->use_session_limits(false);
        EXPECT_TRUE(tor->client_can_download());
    });
}

TEST_F(TorrentTest, queueMoveTop)
{
    static constexpr auto ExpectedQueuePosition = std::array{ 0, 3, 1, 2 };
    auto builder = tr_torrent_builder{ session_ };
    auto torrents = std::array<tr_torrent*, TorFilenames.size()>{};
    std::ranges::transform(TorFilenames, torrents.begin(), [this](auto const filename) {
        return torrentInitFromFile(filename);
    });
    auto const move_torrents = std::array{ torrents[0], torrents[2], torrents[3] };

    // Pre-test sanity checks
    for (size_t i = 0; i < torrents.size(); ++i) {
        ASSERT_EQ(i, torrents[i]->queue_position());
        ASSERT_EQ(i + 1U, torrents[i]->id());
    }

    blockingRunInSessionThread([&] { tr_torrent::queue_move_top(move_torrents); });

    for (size_t i = 0; i < ExpectedQueuePosition.size(); ++i) {
        EXPECT_EQ(ExpectedQueuePosition[i], torrents[i]->queue_position()) << i;
    }
}

TEST_F(TorrentTest, queueMoveBottom)
{
    static constexpr auto ExpectedQueuePosition = std::array{ 1, 2, 0, 3 };
    auto builder = tr_torrent_builder{ session_ };
    auto torrents = std::array<tr_torrent*, TorFilenames.size()>{};
    std::ranges::transform(TorFilenames, torrents.begin(), [this](auto const filename) {
        return torrentInitFromFile(filename);
    });
    auto const move_torrents = std::array{ torrents[0], torrents[1], torrents[3] };

    // Pre-test sanity checks
    for (size_t i = 0; i < torrents.size(); ++i) {
        ASSERT_EQ(i, torrents[i]->queue_position());
        ASSERT_EQ(i + 1U, torrents[i]->id());
    }

    blockingRunInSessionThread([&] { tr_torrent::queue_move_bottom(move_torrents); });

    for (size_t i = 0; i < ExpectedQueuePosition.size(); ++i) {
        EXPECT_EQ(ExpectedQueuePosition[i], torrents[i]->queue_position()) << i;
    }
}

TEST_F(TorrentTest, workQueuedBehindRemovalSkipsFreedTorrent)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    auto const name = tr_torrentName(tor);
    auto const target_dir = tr_pathbuf{ sandboxDir(), "/target"sv };

    // Hold the session thread, so that each call below queues its work.
    auto release = std::promise<void>{};
    session_->queue_session_thread([released = release.get_future().share()] { released.wait(); });

    // `tor` is valid for every call, but the first removal frees it before the rest of the work runs.
    // Only a sanitizer build checks the work that reports nothing.
    tr_torrentRemove(tor, false);
    tr_torrentStart(tor);
    tr_torrentStop(tor);
    tr_torrentVerify(tor);
    tr_torrentManualUpdate(tor);
    auto location_state = -1;
    tr_torrentSetLocation(tor, target_dir, true, &location_state);
    auto rename_error = std::optional<tr_error::code_t>{};
    tr_torrentRenamePath(
        tor,
        name,
        "renamed"sv,
        [&rename_error](
            tr_torrent_id_t const /*tor_id*/,
            std::string_view const /*oldpath*/,
            std::string_view const /*newname*/,
            tr_error const& error) { rename_error = error.code(); });
    auto peer_count = std::optional<size_t>{};
    tr_torrentPeersAsync(tor, [&peer_count](std::vector<tr_peer_stat> const& peers) { peer_count = std::size(peers); });
    tr_torrentRemove(tor, false);

    release.set_value();
    blockingRunInSessionThread([] {}); // runs after the work queued above

    // The work that reports back reports an error or no peers.
    EXPECT_EQ(TR_LOC_ERROR, location_state);
    EXPECT_EQ(EINVAL, rename_error);
    EXPECT_EQ(0U, peer_count);
}

TEST_F(TorrentTest, restartKeepsSeedRatioLimit)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    tr_torrentStartNow(tor);
    ASSERT_TRUE(waitForInSessionThread([tor] { return tor->activity() == TR_STATUS_SEED; }, 5000));

    // A ratio of 0 is reached at once, but only the next rechoke pulse stops
    // the torrent. Restarting before then must leave the limit in place.
    auto const [is_running, ratio_mode] = blockingRunInSessionThread([tor] {
        tr_torrentSetRatioMode(tor, TR_RATIOLIMIT_SINGLE);
        tr_torrentSetRatioLimit(tor, 0.0);
        EXPECT_TRUE(tor->stop_for_restart());
        tor->start_after_restart();
        return std::pair{ tor->is_running(), tr_torrentGetRatioMode(tor) };
    });
    EXPECT_TRUE(is_running);
    EXPECT_EQ(TR_RATIOLIMIT_SINGLE, ratio_mode);
}

TEST_F(TorrentTest, restartFinishesPendingStop)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    tr_torrentStartNow(tor);
    ASSERT_TRUE(waitForInSessionThread([tor] { return tor->activity() == TR_STATUS_SEED; }, 5000));

    // The seed limits stop a torrent on the next pulse. A restart in
    // between must stop it at once, and leave it stopped.
    auto const is_running = blockingRunInSessionThread([tor] {
        tor->stop_soon();
        EXPECT_FALSE(tor->stop_for_restart());
        return tor->is_running();
    });
    EXPECT_FALSE(is_running);
}

// A restart that interrupts start()'s search for the files must not skip it.
TEST_F(TorrentTest, restartKeepsMissingFilesCheck)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    ASSERT_NE(0U, tor->has_total());
    for (tr_file_index_t i = 0U, n = tor->file_count(); i < n; ++i) {
        auto const path = tr_torrentFindFile(tor, i);
        ASSERT_FALSE(std::empty(path));
        ASSERT_TRUE(tr_sys_path_remove(path));
    }

    auto const date_started = blockingRunInSessionThread([tor] {
        auto const before = tr_torrentStat(tor).start_date;
        tr_torrentStartNow(tor);
        EXPECT_TRUE(tor->is_running());
        EXPECT_TRUE(tor->stop_for_restart());
        tor->start_after_restart();
        return before;
    });

    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->error().is_local_error(); }, 5000));
    EXPECT_FALSE(blockingRunInSessionThread([tor] { return tor->is_running(); }));
    EXPECT_EQ(date_started, blockingRunInSessionThread([tor] { return tr_torrentStat(tor).start_date; }));
}

TEST_F(TorrentTest, restartLeavesRemovedTorrentStopped)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    tr_torrentStartNow(tor);
    ASSERT_TRUE(waitForInSessionThread([tor] { return tor->activity() == TR_STATUS_SEED; }, 5000));

    // Ask for the removal on this thread while the session thread is between
    // the stop and the start, so the removal itself runs only after both.
    auto stopped = std::promise<void>{};
    auto removing = std::promise<void>{};
    auto is_running = std::promise<bool>{};
    session_->queue_session_thread([&] {
        EXPECT_TRUE(tor->stop_for_restart());
        stopped.set_value();
        removing.get_future().wait();
        tor->start_after_restart();
        is_running.set_value(tor->is_running());
    });

    stopped.get_future().wait();
    tr_torrentRemove(tor, false);
    removing.set_value();
    EXPECT_FALSE(is_running.get_future().get());
}

TEST_F(TorrentTest, setAnnounceListReportsSaveFailure)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);

    // the trackers can't be saved into a .torrent file that has no info dict
    auto error = tr_error{};
    EXPECT_TRUE(tr_file_save(tor->torrent_file(), "d7:comment3:fooe", &error)) << error;
    EXPECT_FALSE(tor->set_announce_list("https://a.example.com/announce"));
    EXPECT_TRUE(tor->error().is_local_error());
    EXPECT_NE(std::string::npos, tor->error().errmsg().find("torrent file has changed"));
}

// --- tr_sessionInit()'s remove func

namespace
{

class TorrentRemoveTest : public TorrentTest
{
protected:
    // Paths the session's remove func was asked to remove.
    // Read only after waiting for the torrent to be gone: a removal
    // may run on a disk thread, and the torrent outlives it.
    std::vector<std::string> removed_;

    void SetUp() override
    {
        session_remove_func_ = [this](std::string_view const filename, tr_error* const error) {
            removed_.emplace_back(filename);
            return tr_sys_path_remove(filename, error);
        };
        TorrentTest::SetUp();
    }

    // adds a complete zero torrent and returns it with its data folder, which must exist
    [[nodiscard]] std::pair<tr_torrent*, tr_pathbuf> addCompleteTorrent()
    {
        auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
        auto dir = tr_pathbuf{ tr_torrentGetCurrentDir(tor), '/', tr_torrentName(tor) };
        EXPECT_TRUE(tr_sys_path_exists(dir));
        return { tor, std::move(dir) };
    }

    [[nodiscard]] bool waitUntilRemoved(tr_torrent_id_t const id)
    {
        return waitForInSessionThread([this, id] { return tr_torrentFindFromId(session_, id) == nullptr; }, 10'000);
    }
};

} // namespace

TEST_F(TorrentRemoveTest, deletesLocalDataWithTheSessionRemoveFunc)
{
    auto const [tor, dir] = addCompleteTorrent();
    auto const id = tr_torrentId(tor);
    auto const name = std::string{ tr_torrentName(tor) };
    tr_torrentRemove(tor, true);
    ASSERT_TRUE(waitUntilRemoved(id));

    // The top-level folder comes first, so a trash can keep the hierarchy.
    ASSERT_FALSE(std::empty(removed_));
    EXPECT_EQ(name, tr_sys_path_basename(removed_.front()));
    EXPECT_FALSE(tr_sys_path_exists(dir));
}

// Clients that talk RPC, such as the Qt client, reach the remove func this way.
TEST_F(TorrentRemoveTest, rpcRemovalDeletesLocalDataWithTheSessionRemoveFunc)
{
    auto const [tor, dir] = addCompleteTorrent();
    auto const id = tr_torrentId(tor);

    auto params = tr_variant::Map{ 2U };
    params.try_emplace(TR_KEY_ids, id);
    params.try_emplace(TR_KEY_delete_local_data, true);
    auto request = tr_variant::Map{ 4U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_remove));
    request.try_emplace(TR_KEY_id, 1);
    request.try_emplace(TR_KEY_params, std::move(params));
    tr_rpc_request_exec(session_, std::move(request));
    ASSERT_TRUE(waitUntilRemoved(id));

    EXPECT_FALSE(std::empty(removed_));
    EXPECT_FALSE(tr_sys_path_exists(dir));
}

TEST_F(TorrentRemoveTest, leavesLocalDataAloneWhenNotDeleting)
{
    auto const [tor, dir] = addCompleteTorrent();
    auto const id = tr_torrentId(tor);
    tr_torrentRemove(tor, false);
    ASSERT_TRUE(waitUntilRemoved(id));

    EXPECT_TRUE(std::empty(removed_));
    EXPECT_TRUE(tr_sys_path_exists(dir));
}

TEST_F(TorrentTest, statBuildsProgressFromCounts)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);

    auto const st = tr_torrentStat(tor);
    auto const have = st.have_valid + st.have_unchecked;
    EXPECT_FALSE(st.percent_done.is_complete());
    EXPECT_EQ((Percent{ have, st.size_when_done }), st.percent_done);
    EXPECT_EQ((Percent{ have, tor->total_size() }), st.percent_complete);
    EXPECT_EQ((Ratio{ st.uploaded_ever, st.size_when_done }), st.upload_ratio);
    EXPECT_TRUE(st.metadata_percent_complete.is_complete());
    EXPECT_TRUE(st.seed_ratio_percent_done.is_complete()); // no seed ratio applies
    EXPECT_EQ(Percent{}, st.recheck_progress); // not verifying

    auto const file = tr_torrentFile(tor, 0);
    EXPECT_FALSE(file.progress.is_complete());
    EXPECT_EQ((Percent{ file.have, file.length }), file.progress);

    tr_torrentRemove(tor, false);
}

TEST_F(TorrentTest, statOfACompleteTorrentIsComplete)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);

    auto const st = tr_torrentStat(tor);
    EXPECT_TRUE(st.percent_done.is_complete());
    EXPECT_TRUE(st.percent_complete.is_complete());
    EXPECT_TRUE(tr_torrentFile(tor, 0).progress.is_complete());

    tr_torrentRemove(tor, false);
}

TEST_F(TorrentTest, statOfAMagnetHasUnknownTotals)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);

    auto const st = tr_torrentStat(tor);
    EXPECT_EQ(Percent{}, st.percent_done);
    EXPECT_EQ(Percent{}, st.percent_complete);
    EXPECT_EQ(Percent{}, st.metadata_percent_complete);
    EXPECT_TRUE(st.upload_ratio.is_none());

    tr_torrentRemove(tor, false);
}

TEST_F(TorrentTest, statAsyncCallsBackOnTheSessionThread)
{
    auto const on_session_thread = std::make_shared<std::promise<bool>>();
    auto future = on_session_thread->get_future();
    tr_torrentStatAsync(session_, [session = session_, on_session_thread](std::vector<tr_stat> const& /*stats*/) {
        on_session_thread->set_value(session->am_in_session_thread());
    });

    ASSERT_EQ(std::future_status::ready, future.wait_for(5s));
    EXPECT_TRUE(future.get());
}

TEST_F(TorrentTest, statAsyncRunsAfterQueuedWork)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    tr_torrentStartNow(tor);
    ASSERT_EQ(TR_STATUS_SEED, tr_torrentStat(tor).activity);

    // Hold the session thread, so that the stop is still queued when the stats are requested.
    auto release = std::promise<void>{};
    session_->queue_session_thread([released = release.get_future().share()] { released.wait(); });
    tr_torrentStop(tor);
    EXPECT_EQ(TR_STATUS_SEED, tr_torrentStat(tor).activity); // a synchronous stat runs ahead of the stop
    auto future = statAsync(session_);
    release.set_value();

    ASSERT_EQ(std::future_status::ready, future.wait_for(5s));
    auto const stats = future.get();
    ASSERT_EQ(1U, std::size(stats));
    EXPECT_EQ(TR_STATUS_STOPPED, stats.front().activity);

    tr_torrentRemove(tor, false);
}

TEST_F(TorrentTest, statAsyncReportsEveryTorrentById)
{
    auto torrents = std::array<tr_torrent*, TorFilenames.size()>{};
    std::ranges::transform(TorFilenames, torrents.begin(), [this](auto const filename) {
        return torrentInitFromFile(filename);
    });

    auto future = statAsync(session_);
    ASSERT_EQ(std::future_status::ready, future.wait_for(5s));
    auto stats = future.get();
    ASSERT_EQ(std::size(torrents), std::size(stats));
    for (auto const* const tor : torrents) {
        auto const iter = std::ranges::find(stats, tor->id(), &tr_stat::id);
        ASSERT_NE(std::end(stats), iter);
        EXPECT_EQ(tor->total_size(), iter->size_when_done); // each torrent has a different size
    }

    // the request queues behind the removal
    auto const removed_id = torrents.front()->id();
    tr_torrentRemove(torrents.front(), false);
    future = statAsync(session_);
    ASSERT_EQ(std::future_status::ready, future.wait_for(5s));
    stats = future.get();
    EXPECT_EQ(std::size(torrents) - 1U, std::size(stats));
    EXPECT_EQ(std::end(stats), std::ranges::find(stats, removed_id, &tr_stat::id));
}

TEST_F(TorrentTest, statAsyncIgnoresAnEmptyCallback)
{
    auto const old_level = tr_logGetLevel();
    tr_logClearQueue();
    tr_logSetLevel(TR_LOG_WARN);
    tr_logSetQueueEnabled(true);

    tr_torrentStatAsync(session_, {});
    auto const msgs = tr_logGetQueue();
    EXPECT_NE(std::end(msgs), std::ranges::find(msgs, "callback != nullptr"sv, &tr_log_message::message));

    // the session thread survives to answer the next request
    auto future = statAsync(session_);
    ASSERT_EQ(std::future_status::ready, future.wait_for(5s));
    EXPECT_TRUE(std::empty(future.get()));

    tr_logSetQueueEnabled(false);
    tr_logSetLevel(old_level);
}

TEST_F(TorrentTest, peersAsyncCallsBackOnTheSessionThread)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);

    auto const on_session_thread = std::make_shared<std::promise<bool>>();
    auto future = on_session_thread->get_future();
    tr_torrentPeersAsync(tor, [session = session_, on_session_thread](std::vector<tr_peer_stat> const& peers) {
        EXPECT_TRUE(std::empty(peers)); // nothing is connected
        on_session_thread->set_value(session->am_in_session_thread());
    });
    ASSERT_EQ(std::future_status::ready, future.wait_for(5s));
    EXPECT_TRUE(future.get());
}
