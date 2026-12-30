// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <atomic>
#include <cstddef> // size_t
#include <cstdint> // int64_t, uint32_t, uint64_t
#include <ctime> // time_t
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include <libtransmission/file.h>
#include <libtransmission/quark.h>
#include <libtransmission/resume.h>
#include <libtransmission/session.h>
#include <libtransmission/torrent-builder.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/variant.h>

#include "session-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{
auto constexpr PieceSize = uint32_t{ 32768U };
auto constexpr SmallPieceSize = uint32_t{ 8192U };
auto constexpr Sha1Len = size_t{ 20U };

[[nodiscard]] std::string bencStr(std::string_view const sv)
{
    return fmt::format("{:d}:{:s}", std::size(sv), sv);
}

[[nodiscard]] std::string subpath(size_t const i)
{
    return fmt::format("root/f{:d}", i);
}

// A torrent named "root" whose files are "root/f0", "root/f1", ... with the
// given sizes. Nothing here hashes the payload, so the piece hashes are filler.
[[nodiscard]] std::string makeTorrentBenc(std::vector<uint64_t> const& file_sizes, uint32_t const piece_size = PieceSize)
{
    auto files = std::string{};
    auto total_size = uint64_t{};
    for (size_t i = 0, n = std::size(file_sizes); i < n; ++i) {
        files += fmt::format("d6:lengthi{:d}e4:pathl{:s}ee", file_sizes[i], bencStr(fmt::format("f{:d}", i)));
        total_size += file_sizes[i];
    }

    auto const n_pieces = (total_size + piece_size - 1U) / piece_size;
    auto const pieces = std::string(n_pieces * Sha1Len, 'A');

    return fmt::format(
        "d4:infod5:filesl{:s}e4:name4:root12:piece lengthi{:d}e6:pieces{:s}ee",
        files,
        piece_size,
        bencStr(pieces));
}

[[nodiscard]] std::vector<std::string> canonicalSubpaths(size_t const n_files)
{
    auto ret = std::vector<std::string>{};
    ret.reserve(n_files);
    for (size_t i = 0; i < n_files; ++i) {
        ret.emplace_back(subpath(i));
    }
    return ret;
}

// The filename list saved by a Transmission that left zero-length files out of
// a torrent's file list.
[[nodiscard]] std::vector<std::string> legacySubpaths(std::vector<uint64_t> const& file_sizes)
{
    auto ret = std::vector<std::string>{};
    for (size_t i = 0, n = std::size(file_sizes); i < n; ++i) {
        if (file_sizes[i] != 0U) {
            ret.emplace_back(subpath(i));
        }
    }
    return ret;
}

[[nodiscard]] tr_variant::Map savedFilenames(std::vector<std::string> const& subpaths)
{
    auto list = tr_variant::Vector{};
    list.reserve(std::size(subpaths));
    for (auto const& subpath : subpaths) {
        list.emplace_back(subpath);
    }

    auto map = tr_variant::Map{ 1U };
    map.try_emplace(TR_KEY_files, std::move(list));
    return map;
}

[[nodiscard]] tr_variant::Vector dndList(std::vector<bool> const& dnd)
{
    auto ret = tr_variant::Vector{};
    ret.reserve(std::size(dnd));
    for (auto const flag : dnd) {
        ret.emplace_back(flag);
    }
    return ret;
}

struct Layout {
    std::string_view name;
    std::vector<uint64_t> file_sizes;
};

// The ways a torrent's zero-length files can sit among its other files.
[[nodiscard]] std::vector<Layout> layouts()
{
    return {
        { .name = "zero-length file first"sv, .file_sizes = { 0U, 1U, 1U, 1U } },
        { .name = "zero-length file in the middle"sv, .file_sizes = { 1U, 0U, 1U, 1U } },
        { .name = "zero-length file last, so nothing shifts"sv, .file_sizes = { 1U, 1U, 1U, 0U } },
        { .name = "two adjacent zero-length files"sv, .file_sizes = { 1U, 0U, 0U, 1U } },
        { .name = "two zero-length files apart"sv, .file_sizes = { 0U, 1U, 0U, 1U } },
    };
}

[[nodiscard]] tr_variant::Vector mtimeList(std::vector<time_t> const& mtimes)
{
    auto ret = tr_variant::Vector{};
    ret.reserve(std::size(mtimes));
    for (auto const mtime : mtimes) {
        ret.emplace_back(int64_t{ mtime });
    }
    return ret;
}

// A resume file whose 'progress' has every block and every piece checked,
// so that only the mtimes decide which pieces stay checked.
[[nodiscard]] tr_variant::Map checkedProgress(tr_variant::Vector&& mtimes)
{
    auto progress = tr_variant::Map{ 3U };
    progress.try_emplace(TR_KEY_mtimes, std::move(mtimes));
    progress.try_emplace(TR_KEY_pieces, tr_variant::unmanaged_string("all"sv));
    progress.try_emplace(TR_KEY_blocks, tr_variant::unmanaged_string("all"sv));

    auto map = tr_variant::Map{ 1U };
    map.try_emplace(TR_KEY_progress, std::move(progress));
    return map;
}

[[nodiscard]] tr_variant::Vector priorityList(std::vector<tr_priority_t> const& priorities)
{
    auto ret = tr_variant::Vector{};
    ret.reserve(std::size(priorities));
    for (auto const priority : priorities) {
        ret.emplace_back(static_cast<int64_t>(priority));
    }
    return ret;
}

class ResumeTest : public SessionTest
{
protected:
    // Add a torrent with the given file sizes, having first written `resume`
    // as its .resume file.
    [[nodiscard]] tr_torrent* torrentInit(
        tr_torrent_builder& builder,
        std::vector<uint64_t> const& file_sizes,
        tr_variant::Map&& resume,
        uint32_t const piece_size = PieceSize) const
    {
        auto const benc = makeTorrentBenc(file_sizes, piece_size);
        if (!resume.contains(TR_KEY_paused)) {
            builder.set_paused(true);
        }
        EXPECT_TRUE(builder.set_metainfo(benc));

        // Model an existing torrent with resume data. Save the metainfo first
        // so tr_torrentNew() does not start background verification.
        EXPECT_TRUE(builder.save(builder.metainfo().torrent_file(session_->torrentDir())));

        auto serde = tr_variant_serde::benc();
        auto const filename = builder.metainfo().resume_file(session_->resumeDir());
        EXPECT_TRUE(serde.to_file(tr_variant{ std::move(resume) }, filename)) << serde.error_;

        auto* const tor = tr_torrentNew(&builder, nullptr);
        EXPECT_NE(nullptr, tor);
        return tor;
    }

    // Waits until what loading `tor` queued for the session thread has
    // run, and until any move that it started has finished.
    void waitForLoadToSettle(tr_torrent const* const tor)
    {
        EXPECT_TRUE(waitForInSessionThread([this, tor] { return !session_->local_data.admin_op_pending(tor->id()); }, 5000));
    }

    void expectLegacyProgressRejected(tr_torrent const* const tor, std::string_view const reason = "Mismatched block size"sv)
    {
        waitForLoadToSettle(tor);
        EXPECT_FALSE(tor->is_running());
        EXPECT_EQ(TR_STATUS_STOPPED, tor->activity());
        EXPECT_TRUE(tor->error().is_local_error());
        auto const expected = fmt::format("Could not load progress from resume file! Please verify local data: {}", reason);
        EXPECT_EQ(expected, tor->error().errmsg());
        EXPECT_EQ(0U, tor->has_total());
    }

    static void expectSubpaths(tr_torrent const* tor, std::vector<std::string> const& expected)
    {
        ASSERT_EQ(std::size(expected), tor->file_count());
        for (tr_file_index_t i = 0, n = tor->file_count(); i < n; ++i) {
            EXPECT_EQ(expected[i], tor->file_subpath(i)) << " at file " << i;
        }
    }

    static void expectWantedAndPriorities(
        tr_torrent const* tor,
        std::vector<bool> const& wanted,
        std::vector<tr_priority_t> const& priorities)
    {
        ASSERT_EQ(std::size(wanted), tor->file_count());
        ASSERT_EQ(std::size(priorities), tor->file_count());
        for (tr_file_index_t i = 0, n = tor->file_count(); i < n; ++i) {
            auto const file = tr_torrentFile(tor, i);
            EXPECT_EQ(wanted[i], file.wanted) << " at file " << i;
            EXPECT_EQ(priorities[i], file.priority) << " at file " << i;
        }
    }

    // Write each file to the download dir and return its mtime, so that a
    // resume file can name the mtimes the files on disk actually have.
    [[nodiscard]] std::vector<time_t> createFiles(std::vector<uint64_t> const& file_sizes) const
    {
        auto ret = std::vector<time_t>{};
        ret.reserve(std::size(file_sizes));

        for (size_t i = 0, n = std::size(file_sizes); i < n; ++i) {
            auto const path = tr_pathbuf{ session_->downloadDir(), '/', subpath(i) };
            createFileWithContents(path, std::string(static_cast<size_t>(file_sizes[i]), 'x'));
            auto const info = tr_sys_path_get_info(path);
            EXPECT_TRUE(info) << path.c_str();
            ret.push_back(info ? info->last_modified_at : 0);
        }

        return ret;
    }
};
} // namespace

TEST_F(ResumeTest, finishesACompletionMoveThatAKillInterrupted)
{
    // root/f0 finished copying to the download dir before the kill, and root/f1 didn't.
    auto const incomplete = tr_pathbuf{ sandboxDir(), "/incomplete"sv };
    createFileWithContents(tr_pathbuf{ session_->downloadDir(), "/root/f0"sv }, "00000"sv);
    createFileWithContents(tr_pathbuf{ incomplete, "/root/f0"sv }, "00000"sv);
    createFileWithContents(tr_pathbuf{ incomplete, "/root/f1"sv }, "11111"sv);

    auto done_step_ran = std::atomic<bool>{ false };
    auto was_running = std::atomic<bool>{ true };
    tr_sessionSetCompletenessCallback(session_, [&](tr_torrent_id_t, tr_completeness, bool const running) {
        was_running = running;
        done_step_ran = true;
    });

    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    resume.try_emplace(TR_KEY_incomplete_dir, tr_variant::unmanaged_string(incomplete.sv()));
    resume.try_emplace(TR_KEY_completion_move_pending, true);
    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { 5U, 5U }, std::move(resume));
    ASSERT_NE(nullptr, tor);

    EXPECT_TRUE(waitFor([&done_step_ran] { return done_step_ran.load(); }, 5000));
    EXPECT_TRUE(waitForInSessionThread([tor] { return !tor->completion_move_pending(); }, 5000));
    EXPECT_FALSE(was_running);
    expectContents(tr_pathbuf{ session_->downloadDir(), "/root/f0"sv }, "00000"sv);
    expectContents(tr_pathbuf{ session_->downloadDir(), "/root/f1"sv }, "11111"sv);
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ incomplete, "/root"sv }));
    EXPECT_TRUE(std::empty(tor->incomplete_dir()));

    tr_sessionSetCompletenessCallback(session_, {});
    tr_torrentRemove(tor, false);
}

TEST_F(ResumeTest, leavesFilesInTheIncompleteDirUnlessAMoveWasInterrupted)
{
    // These could be another torrent's files. They just have the same names.
    auto const incomplete = tr_pathbuf{ sandboxDir(), "/incomplete"sv };
    createFileWithContents(tr_pathbuf{ session_->downloadDir(), "/root/f0"sv }, "00000"sv);
    createFileWithContents(tr_pathbuf{ incomplete, "/root/f0"sv }, "00000"sv);

    auto resume = checkedProgress(mtimeList({ 0 }));
    resume.try_emplace(TR_KEY_incomplete_dir, tr_variant::unmanaged_string(incomplete.sv()));
    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { 5U }, std::move(resume));
    ASSERT_NE(nullptr, tor);

    waitForLoadToSettle(tor);

    expectContents(tr_pathbuf{ incomplete, "/root/f0"sv }, "00000"sv);
    EXPECT_EQ(incomplete.sv(), tor->incomplete_dir().sv());

    tr_torrentRemove(tor, false);
}

TEST_F(ResumeTest, ignoresAPendingCompletionMoveUntilTheTorrentIsDone)
{
    auto const incomplete = tr_pathbuf{ sandboxDir(), "/incomplete"sv };
    createFileWithContents(tr_pathbuf{ incomplete, "/root/f0"sv }, "00000"sv);

    auto resume = tr_variant::Map{ 2U };
    resume.try_emplace(TR_KEY_incomplete_dir, tr_variant::unmanaged_string(incomplete.sv()));
    resume.try_emplace(TR_KEY_completion_move_pending, true);
    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { 5U }, std::move(resume));
    ASSERT_NE(nullptr, tor);

    EXPECT_FALSE(tor->completion_move_pending());

    waitForLoadToSettle(tor);
    expectContents(tr_pathbuf{ incomplete, "/root/f0"sv }, "00000"sv);

    tr_torrentRemove(tor, false);
}

TEST_F(ResumeTest, oldSmallPieceProgressDoesNotStart)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    resume.try_emplace(TR_KEY_paused, false);
    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor);
}

TEST_F(ResumeTest, oldPausedSmallPieceProgressGetsVerificationError)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    resume.try_emplace(TR_KEY_paused, true);
    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor);
}

TEST_F(ResumeTest, oldSmallPieceLegacyBitfieldDoesNotStart)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->erase(TR_KEY_blocks);
    static auto constexpr Raw = std::to_array<std::byte>({ std::byte{ 0xc0 } });
    progress->try_emplace(TR_KEY_bitfield, tr_variant::make_raw(Raw));
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor);
}

TEST_F(ResumeTest, oldSmallPieceInvalidBlocksDoesNotStart)
{
    static auto constexpr Oversized = std::to_array<std::byte>({ std::byte{ 0xff }, std::byte{ 0xff }, std::byte{ 0xff } });
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->insert_or_assign(TR_KEY_blocks, tr_variant::make_raw(Oversized));
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor);
}

TEST_F(ResumeTest, oldSmallPieceMissingBlocksDoesNotStart)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->erase(TR_KEY_blocks);
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor);
}

TEST_F(ResumeTest, oldSmallPieceProgressDoesNotStartWhenBuilderRequestsStart)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    resume.try_emplace(TR_KEY_paused, true);
    auto builder = tr_torrent_builder{ session_ };
    builder.set_paused(false);
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor);
}

TEST_F(ResumeTest, invalidBlocksPauseTorrent)
{
    static auto constexpr Oversized = std::to_array<std::byte>({ std::byte{ 0xff }, std::byte{ 0xff }, std::byte{ 0xff } });
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->insert_or_assign(TR_KEY_blocks, tr_variant::make_raw(Oversized));
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(resume));
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor, "Invalid value for 'blocks'");
}

TEST_F(ResumeTest, invalidLegacyBitfieldPausesTorrent)
{
    static auto constexpr Oversized = std::to_array<std::byte>({ std::byte{ 0xff }, std::byte{ 0xff }, std::byte{ 0xff } });
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->erase(TR_KEY_blocks);
    progress->try_emplace(TR_KEY_bitfield, tr_variant::make_raw(Oversized));
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(resume));
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor, "Invalid value for 'bitfield'");
}

TEST_F(ResumeTest, missingBlocksPauseTorrent)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->erase(TR_KEY_blocks);
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(resume));
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor, "Couldn't find 'blocks' or 'bitfield'");
}

TEST_F(ResumeTest, wrongTypeBlocksPauseTorrent)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->insert_or_assign(TR_KEY_blocks, true);
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(resume));
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor, "Invalid value for 'blocks'");
}

TEST_F(ResumeTest, wrongTypeLegacyBitfieldPausesTorrent)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->erase(TR_KEY_blocks);
    progress->try_emplace(TR_KEY_bitfield, true);
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(resume));
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor, "Invalid value for 'bitfield'");
}

TEST_F(ResumeTest, currentSmallPieceInvalidBlocksPauseTorrent)
{
    static auto constexpr Oversized = std::to_array<std::byte>({ std::byte{ 0xff }, std::byte{ 0xff }, std::byte{ 0xff } });
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->insert_or_assign(TR_KEY_blocks, tr_variant::make_raw(Oversized));
    resume.try_emplace(TR_KEY_completion_move_pending, false);
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor, "Invalid value for 'blocks'");
}

TEST_F(ResumeTest, invalidCheckedPiecesPauseTorrent)
{
    static auto constexpr Oversized = std::to_array<std::byte>({ std::byte{ 0xff }, std::byte{ 0xff }, std::byte{ 0xff } });
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->insert_or_assign(TR_KEY_pieces, tr_variant::make_raw(Oversized));
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(resume));
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor, "Invalid value for 'pieces'");
}

TEST_F(ResumeTest, wrongTypeCheckedPiecesPauseTorrent)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->insert_or_assign(TR_KEY_pieces, true);
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(resume));
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor, "Invalid value for 'pieces'");
}

TEST_F(ResumeTest, missingCheckedPiecesLoadsAndStarts)
{
    auto const mtimes = createFiles({ PieceSize, PieceSize });
    auto resume = checkedProgress(mtimeList(mtimes));
    auto* const progress = resume.find_if<tr_variant::Map>(TR_KEY_progress);
    ASSERT_NE(nullptr, progress);
    progress->erase(TR_KEY_pieces);
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(resume));
    ASSERT_NE(nullptr, tor);
    ASSERT_TRUE(waitForStart(tor));
    EXPECT_FALSE(tor->error().is_local_error());
    EXPECT_EQ(2U * PieceSize, tor->has_total());
}

TEST_F(ResumeTest, currentSmallPieceProgressLoadsAndStarts)
{
    auto const mtimes = createFiles({ SmallPieceSize, SmallPieceSize });
    auto resume = checkedProgress(mtimeList(mtimes));
    resume.try_emplace(TR_KEY_completion_move_pending, false);
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    ASSERT_TRUE(waitForStart(tor));
    EXPECT_FALSE(tor->error().is_local_error());
    EXPECT_EQ(2U * SmallPieceSize, tor->has_total());
}

TEST_F(ResumeTest, oldNormalPieceProgressLoadsAndStarts)
{
    auto const mtimes = createFiles({ PieceSize, PieceSize });
    auto resume = checkedProgress(mtimeList(mtimes));
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(resume));
    ASSERT_NE(nullptr, tor);
    ASSERT_TRUE(waitForStart(tor));
    EXPECT_FALSE(tor->error().is_local_error());
    EXPECT_EQ(2U * PieceSize, tor->has_total());
}

TEST_F(ResumeTest, smallPieceResumeWithoutProgressStartsFresh)
{
    auto resume = tr_variant::Map{ 1U };
    resume.try_emplace(TR_KEY_paused, false);
    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    ASSERT_TRUE(waitForStart(tor));
    EXPECT_FALSE(tor->error().is_local_error());
    EXPECT_EQ(0U, tor->has_total());
}

TEST_F(ResumeTest, rejectedSmallPieceProgressCanBeVerifiedAndStarted)
{
    auto resume = checkedProgress(mtimeList({ 0, 0 }));
    resume.try_emplace(TR_KEY_paused, false);
    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    expectLegacyProgressRejected(tor);

    ASSERT_TRUE(blockingTorrentVerify(tor));
    EXPECT_EQ(TR_STATUS_STOPPED, tor->activity());

    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));
    EXPECT_FALSE(tor->error().is_local_error());
}

TEST_F(ResumeTest, saveAlwaysWritesTheCurrentBlockLayoutMarker)
{
    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { PieceSize }, {});
    ASSERT_NE(nullptr, tor);
    tr_torrentSetPeerLimit(tor, 50U);
    blockingRunInSessionThread([tor] { tor->save_resume_file(); });

    auto const resume = tr_variant_serde::benc().parse_file(tor->resume_file());
    ASSERT_TRUE(resume);
    auto const* const map = resume->get_if<tr_variant::Map>();
    ASSERT_NE(nullptr, map);
    auto const marker = map->value_if<bool>(TR_KEY_completion_move_pending);
    ASSERT_TRUE(marker.has_value());
    EXPECT_FALSE(*marker);
}

TEST_F(ResumeTest, oldSmallPieceProgressStopsRunningTorrent)
{
    auto const mtimes = createFiles({ SmallPieceSize, SmallPieceSize });
    auto resume = checkedProgress(mtimeList(mtimes));
    resume.try_emplace(TR_KEY_completion_move_pending, false);
    resume.try_emplace(TR_KEY_paused, false);

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { SmallPieceSize, SmallPieceSize }, std::move(resume), SmallPieceSize);
    ASSERT_NE(nullptr, tor);
    ASSERT_TRUE(waitForStart(tor));
    ASSERT_EQ(2U * SmallPieceSize, tor->has_total());

    auto old_resume = checkedProgress(mtimeList(mtimes));
    old_resume.try_emplace(TR_KEY_paused, false);
    auto serde = tr_variant_serde::benc();
    ASSERT_TRUE(serde.to_file(tr_variant{ std::move(old_resume) }, tor->resume_file())) << serde.error_;

    blockingRunInSessionThread([tor] {
        auto helper = tr_torrent::ResumeHelper{ *tor };
        tr_resume::load(tor, helper, tr_resume::All);
    });

    EXPECT_TRUE(waitForInSessionThread([tor] { return !tor->is_running(); }, 5000));
    EXPECT_TRUE(tor->error().is_local_error());
    auto const expected = "Could not load progress from resume file! Please verify local data: Mismatched block size"sv;
    EXPECT_EQ(expected, tor->error().errmsg());
    EXPECT_EQ(0U, tor->has_total());
}

// ThreadSanitizer checks here that the periodic save locks what it reads.
TEST_F(ResumeTest, periodicSaveCatchesChangesMadeOnAnotherThread)
{
    static auto constexpr NumSaves = 20;

    auto builder = tr_torrent_builder{ session_ };
    auto* const tor = torrentInit(builder, { 5U, 5U }, {});
    ASSERT_NE(nullptr, tor);
    waitForLoadToSettle(tor);

    auto done = std::atomic<bool>{ false };
    auto wanted = true;
    auto client = std::thread{ [this, tor, &done, &wanted] {
        auto const file = tr_file_index_t{};
        for (auto running = true; running; running = !done) {
            wanted = !wanted;
            tr_torrentSetFileDLs(tor, { &file, 1U }, wanted);
            tor->set_bandwidth_group(wanted ? "wanted"sv : "unwanted"sv);
            tr_sessionClearStats(session_);
            std::this_thread::yield();
        }
    } };
    for (int i = 0; i < NumSaves; ++i) {
        runSaveTimer();
    }
    done = true;
    client.join();

    // the last change came after a save, or during one
    runSaveTimer();
    auto const resume = tr_variant_serde::benc().parse_file(tor->resume_file());
    ASSERT_TRUE(resume);
    auto const* const map = resume->get_if<tr_variant::Map>();
    ASSERT_NE(nullptr, map);
    EXPECT_EQ(wanted ? "wanted"sv : "unwanted"sv, map->value_if<std::string_view>(TR_KEY_group));
    auto const* const dnd = map->find_if<tr_variant::Vector>(TR_KEY_dnd);
    ASSERT_NE(nullptr, dnd);
    ASSERT_EQ(2U, std::size(*dnd));
    EXPECT_EQ(!wanted, dnd->front().value_if<bool>());
}

// A full-length list is the ordinary case: apply it verbatim. This is also
// what we save for a torrent that has zero-length files, so the zero-length
// files here must not send it down the realigning path below.
TEST_F(ResumeTest, savedFilenamesFullLengthList)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 0U, 1U, 1U };
    auto saved = canonicalSubpaths(std::size(file_sizes));
    saved[2] = "root/renamed";

    auto builder = tr_torrent_builder{ session_ };
    expectSubpaths(torrentInit(builder, file_sizes, savedFilenames(saved)), saved);
}

// Transmission 4.0.x omitted zero-length files from a torrent's file list, so
// the list it saved is short by exactly those files and every pathname after
// an omitted one sits at a lower position than its file index. Applying such a
// list by position shifts the names onto the wrong files and leaves the last
// name assigned to two file indices.
TEST_F(ResumeTest, savedFilenamesListWrittenWithoutZeroLengthFiles)
{
    for (auto const& [name, file_sizes] : layouts()) {
        SCOPED_TRACE(name);

        // Rename the list's last entry. It belongs to the last non-empty
        // file, which is the one a positional application of a short list
        // would leave duplicated onto an earlier file.
        auto saved = legacySubpaths(file_sizes);
        saved.back() = "root/renamed";

        auto expected = canonicalSubpaths(std::size(file_sizes));
        for (size_t i = std::size(file_sizes); i > 0U; --i) {
            if (file_sizes[i - 1U] != 0U) {
                expected[i - 1U] = "root/renamed";
                break;
            }
        }

        auto builder = tr_torrent_builder{ session_ };
        expectSubpaths(torrentInit(builder, file_sizes, savedFilenames(saved)), expected);
    }
}

// Without zero-length files to account for, a short list has no reading that
// pairs it up with the files, so none of it is applied.
TEST_F(ResumeTest, savedFilenamesShortListWithoutZeroLengthFiles)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 1U, 1U, 1U };
    auto const saved = std::vector<std::string>{ "root/renamed", "root/also-renamed", "root/f2" };

    auto builder = tr_torrent_builder{ session_ };
    expectSubpaths(torrentInit(builder, file_sizes, savedFilenames(saved)), canonicalSubpaths(std::size(file_sizes)));
}

// Nor is a list applied when it's short by more than the zero-length files: a
// partial mapping would point file indices at other files' data.
TEST_F(ResumeTest, savedFilenamesListOfUnusableLength)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 0U, 1U, 1U };
    auto const saved = std::vector<std::string>{ "root/renamed", "root/also-renamed" };

    auto builder = tr_torrent_builder{ session_ };
    expectSubpaths(torrentInit(builder, file_sizes, savedFilenames(saved)), canonicalSubpaths(std::size(file_sizes)));
}

// A list longer than the file count is unusable too.
TEST_F(ResumeTest, savedFilenamesListLongerThanFileCount)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 0U, 1U };
    auto const saved = std::vector<std::string>{ "root/renamed", "root/f1", "root/f2", "root/f3" };

    auto builder = tr_torrent_builder{ session_ };
    expectSubpaths(torrentInit(builder, file_sizes, savedFilenames(saved)), canonicalSubpaths(std::size(file_sizes)));
}

// A client that applied a legacy-length list by position saved the result back
// at full length, so the last pathname went to two files. Its length says
// nothing; the duplicate is what gives it away. None of the list is applied,
// not even the entries ahead of the duplicate: whatever produced one wrong
// pathname leaves no reason to trust the others.
TEST_F(ResumeTest, savedFilenamesFullLengthListWithDuplicate)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 0U, 1U, 1U };
    auto const saved = std::vector<std::string>{ "root/renamed", "root/f2", "root/f3", "root/f3" };

    auto builder = tr_torrent_builder{ session_ };
    expectSubpaths(torrentInit(builder, file_sizes, savedFilenames(saved)), canonicalSubpaths(std::size(file_sizes)));
}

// A file with no entry of its own still holds the pathname its metainfo gave
// it, so an entry that names that pathname collides with it.
TEST_F(ResumeTest, savedFilenamesEntryCollidingWithUnlistedFile)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 0U, 1U, 1U };
    auto const saved = std::vector<std::string>{ "root/f1", "root/f2", "root/f3" };

    auto builder = tr_torrent_builder{ session_ };
    expectSubpaths(torrentInit(builder, file_sizes, savedFilenames(saved)), canonicalSubpaths(std::size(file_sizes)));
}

// An entry that isn't a usable pathname leaves that one file alone. It still
// holds a position, so the entries after it keep their alignment.
TEST_F(ResumeTest, savedFilenamesUnusableEntry)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 0U, 1U, 1U };

    auto list = tr_variant::Vector{};
    list.emplace_back("root/renamed"); // -> f0
    list.emplace_back(int64_t{ 0 }); // not a pathname; f2 keeps its own
    list.emplace_back("root/also-renamed"); // -> f3
    auto map = tr_variant::Map{ 1U };
    map.try_emplace(TR_KEY_files, std::move(list));

    auto expected = canonicalSubpaths(std::size(file_sizes));
    expected[0] = "root/renamed";
    expected[3] = "root/also-renamed";

    auto builder = tr_torrent_builder{ session_ };
    expectSubpaths(torrentInit(builder, file_sizes, std::move(map)), expected);
}

// Full-length dnd and priority lists are the ordinary case: apply them
// verbatim. The zero-length file here must not send them down the realigning
// path, so it gets back the settings saved for it.
TEST_F(ResumeTest, savedDndAndPrioritiesFullLengthLists)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 0U, 1U, 1U };

    auto map = savedFilenames(canonicalSubpaths(std::size(file_sizes)));
    map.try_emplace(TR_KEY_dnd, dndList({ false, true, false, true }));
    map.try_emplace(TR_KEY_priority, priorityList({ TR_PRI_NORMAL, TR_PRI_HIGH, TR_PRI_LOW, TR_PRI_NORMAL }));

    auto builder = tr_torrent_builder{ session_ };
    expectWantedAndPriorities(
        torrentInit(builder, file_sizes, std::move(map)),
        { true, false, true, false },
        { TR_PRI_NORMAL, TR_PRI_HIGH, TR_PRI_LOW, TR_PRI_NORMAL });
}

// The dnd and priority lists in a 4.0.x resume file are short by the same
// zero-length files as its filename list, and realign the same way. A file
// with no entry keeps what a fresh torrent gives it: wanted, normal priority.
TEST_F(ResumeTest, savedDndAndPrioritiesListsWrittenWithoutZeroLengthFiles)
{
    for (auto const& [name, file_sizes] : layouts()) {
        SCOPED_TRACE(name);

        // "don't download the last file, and give it high priority", as 4.0.x
        // would have saved it: one entry per nonempty file. Those settings
        // belong to the last nonempty file, which is the one a positional
        // application of a short list would leave on an earlier file.
        auto dnd = std::vector<bool>{};
        auto priorities = std::vector<tr_priority_t>{};
        for (auto const file_size : file_sizes) {
            if (file_size != 0U) {
                dnd.push_back(false);
                priorities.push_back(TR_PRI_NORMAL);
            }
        }
        dnd.back() = true;
        priorities.back() = TR_PRI_HIGH;

        auto expected_wanted = std::vector<bool>(std::size(file_sizes), true);
        auto expected_priorities = std::vector<tr_priority_t>(std::size(file_sizes), TR_PRI_NORMAL);
        for (size_t i = std::size(file_sizes); i > 0U; --i) {
            if (file_sizes[i - 1U] != 0U) {
                expected_wanted[i - 1U] = false;
                expected_priorities[i - 1U] = TR_PRI_HIGH;
                break;
            }
        }

        auto map = savedFilenames(legacySubpaths(file_sizes));
        map.try_emplace(TR_KEY_dnd, dndList(dnd));
        map.try_emplace(TR_KEY_priority, priorityList(priorities));

        auto builder = tr_torrent_builder{ session_ };
        expectWantedAndPriorities(torrentInit(builder, file_sizes, std::move(map)), expected_wanted, expected_priorities);
    }
}

// Without zero-length files to account for, short dnd and priority lists have
// no reading that pairs them up with the files, so none of them is applied.
TEST_F(ResumeTest, savedDndAndPrioritiesShortListsWithoutZeroLengthFiles)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 1U, 1U, 1U };

    auto map = savedFilenames(canonicalSubpaths(std::size(file_sizes)));
    map.try_emplace(TR_KEY_dnd, dndList({ false, true, false }));
    map.try_emplace(TR_KEY_priority, priorityList({ TR_PRI_HIGH, TR_PRI_HIGH, TR_PRI_HIGH }));

    auto builder = tr_torrent_builder{ session_ };
    expectWantedAndPriorities(
        torrentInit(builder, file_sizes, std::move(map)),
        { true, true, true, true },
        { TR_PRI_NORMAL, TR_PRI_NORMAL, TR_PRI_NORMAL, TR_PRI_NORMAL });
}

// Nor are they applied when they're short by more than the zero-length files.
TEST_F(ResumeTest, savedDndAndPrioritiesListsOfUnusableLength)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 0U, 1U, 1U };

    auto map = savedFilenames(canonicalSubpaths(std::size(file_sizes)));
    map.try_emplace(TR_KEY_dnd, dndList({ false, true }));
    map.try_emplace(TR_KEY_priority, priorityList({ TR_PRI_HIGH, TR_PRI_HIGH }));

    auto builder = tr_torrent_builder{ session_ };
    expectWantedAndPriorities(
        torrentInit(builder, file_sizes, std::move(map)),
        { true, true, true, true },
        { TR_PRI_NORMAL, TR_PRI_NORMAL, TR_PRI_NORMAL, TR_PRI_NORMAL });
}

TEST_F(ResumeTest, currentDirectoryUsesFirstFileFoundWhileLoadingProgress)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 1U, 1U };
    auto const incomplete = tr_pathbuf{ sandboxDir(), "/incomplete"sv };
    // File #0 is absent. The first match is partial and in downloadDir;
    // the later match in incompleteDir must not replace it.
    createFileWithContents(tr_pathbuf{ session_->downloadDir(), "/root/f1.part"sv }, "x"sv);
    createFileWithContents(tr_pathbuf{ incomplete, "/root/f2"sv }, "x"sv);

    auto mtimes = tr_variant::Vector{};
    for (size_t i = 0; i < std::size(file_sizes); ++i) {
        mtimes.emplace_back(int64_t{});
    }
    auto progress = tr_variant::Map{ 3U };
    progress.try_emplace(TR_KEY_mtimes, std::move(mtimes));
    progress.try_emplace(TR_KEY_pieces, tr_variant::unmanaged_string("none"sv));
    progress.try_emplace(TR_KEY_blocks, tr_variant::unmanaged_string("none"sv));

    auto map = savedFilenames(canonicalSubpaths(std::size(file_sizes)));
    map.try_emplace(TR_KEY_incomplete_dir, incomplete.sv());
    map.try_emplace(TR_KEY_progress, std::move(progress));
    auto builder = tr_torrent_builder{ session_ };
    auto const* const tor = torrentInit(builder, file_sizes, std::move(map));
    ASSERT_NE(nullptr, tor);
    waitForLoadToSettle(tor);
    EXPECT_EQ(incomplete.sv(), tor->incomplete_dir().sv());
    EXPECT_EQ(session_->downloadDir(), tor->current_dir().sv());
}

// The mtimes list in a resume file written without zero-length files realigns
// like the others. A file checked against another file's mtime looks changed,
// so applying such a list by position throws away the checked state of every
// piece after the torrent's first zero-length file and rehashes it.
TEST_F(ResumeTest, savedMtimesListWrittenWithoutZeroLengthFiles)
{
    // One piece per nonempty file, so that each file's mtime decides one
    // piece. The zero-length file has no piece of its own; it shares the one
    // that begins where it does, which is f2's.
    auto const file_sizes = std::vector<uint64_t>{ PieceSize, 0U, PieceSize, PieceSize, PieceSize };
    auto const mtimes = createFiles(file_sizes);

    // Save f4's real mtime and nobody else's: a file whose saved mtime is 0
    // counts as untested, so f4's piece is the only one that can stay checked,
    // and only if f4's entry lands back on f4.
    auto mtime_list = tr_variant::Vector{};
    mtime_list.emplace_back(int64_t{ 0 }); // f0
    mtime_list.emplace_back(int64_t{ 0 }); // f2
    mtime_list.emplace_back(int64_t{ 0 }); // f3
    mtime_list.emplace_back(int64_t{ mtimes.back() }); // f4

    auto progress = tr_variant::Map{ 3U };
    progress.try_emplace(TR_KEY_mtimes, std::move(mtime_list));
    progress.try_emplace(TR_KEY_pieces, tr_variant::unmanaged_string("all"sv));
    progress.try_emplace(TR_KEY_blocks, tr_variant::unmanaged_string("all"sv));

    auto map = savedFilenames(legacySubpaths(file_sizes));
    map.try_emplace(TR_KEY_progress, std::move(progress));

    auto builder = tr_torrent_builder{ session_ };
    auto const* const tor = torrentInit(builder, file_sizes, std::move(map));
    ASSERT_NE(nullptr, tor);
    waitForLoadToSettle(tor);

    EXPECT_FALSE(tor->is_piece_checked(0)); // f0
    EXPECT_FALSE(tor->is_piece_checked(1)); // f1 and f2
    EXPECT_FALSE(tor->is_piece_checked(2)); // f3
    EXPECT_TRUE(tor->is_piece_checked(3)); // f4
}

// An mtimes list short by more than the zero-length files can't be paired up
// with the files, so none of it is applied and every piece loads as unchecked.
// Applied by position, it would leave f0's and f1's pieces checked.
TEST_F(ResumeTest, savedMtimesListOfUnusableLength)
{
    auto const file_sizes = std::vector<uint64_t>{ PieceSize, PieceSize, PieceSize };
    auto mtimes = createFiles(file_sizes);
    mtimes.pop_back();

    auto builder = tr_torrent_builder{ session_ };
    auto const* const tor = torrentInit(builder, file_sizes, checkedProgress(mtimeList(mtimes)));
    ASSERT_NE(nullptr, tor);
    waitForLoadToSettle(tor);
    EXPECT_FALSE(tor->is_piece_checked(0));
    EXPECT_FALSE(tor->is_piece_checked(1));
    EXPECT_FALSE(tor->is_piece_checked(2));
}

// An mtimes list longer than the file count is unusable too.
TEST_F(ResumeTest, savedMtimesListLongerThanFileCount)
{
    auto const file_sizes = std::vector<uint64_t>{ PieceSize, PieceSize };
    auto mtimes = createFiles(file_sizes);
    mtimes.push_back(mtimes.back());

    auto builder = tr_torrent_builder{ session_ };
    auto const* const tor = torrentInit(builder, file_sizes, checkedProgress(mtimeList(mtimes)));
    ASSERT_NE(nullptr, tor);
    waitForLoadToSettle(tor);
    EXPECT_FALSE(tor->is_piece_checked(0));
    EXPECT_FALSE(tor->is_piece_checked(1));
}

// An mtimes entry that isn't an integer leaves only its own file unchecked.
// It still holds a position, so the entries after it keep their alignment.
TEST_F(ResumeTest, savedMtimesUnusableEntry)
{
    auto const file_sizes = std::vector<uint64_t>{ PieceSize, PieceSize, PieceSize };
    auto const mtimes = createFiles(file_sizes);

    auto mtime_list = mtimeList(mtimes);
    mtime_list[1] = tr_variant{ "not a time"sv };

    auto builder = tr_torrent_builder{ session_ };
    auto const* const tor = torrentInit(builder, file_sizes, checkedProgress(std::move(mtime_list)));
    ASSERT_NE(nullptr, tor);
    waitForLoadToSettle(tor);
    EXPECT_TRUE(tor->is_piece_checked(0));
    EXPECT_FALSE(tor->is_piece_checked(1));
    EXPECT_TRUE(tor->is_piece_checked(2));
}

// A saved file priority that isn't a valid priority leaves that one file alone.
// 2 is out of range, and 257 would pass for TR_PRI_HIGH if truncated to int8_t.
TEST_F(ResumeTest, savedFilePrioritiesOutOfRange)
{
    auto const file_sizes = std::vector<uint64_t>{ 1U, 1U, 1U };

    auto priorities = tr_variant::Vector{};
    priorities.emplace_back(int64_t{ 2 });
    priorities.emplace_back(int64_t{ 257 });
    priorities.emplace_back(int64_t{ TR_PRI_HIGH });

    auto map = savedFilenames(canonicalSubpaths(std::size(file_sizes)));
    map.try_emplace(TR_KEY_priority, std::move(priorities));

    auto builder = tr_torrent_builder{ session_ };
    expectWantedAndPriorities(
        torrentInit(builder, file_sizes, std::move(map)),
        { true, true, true },
        { TR_PRI_NORMAL, TR_PRI_NORMAL, TR_PRI_HIGH });
}

// A saved sequential-download start piece that doesn't fit in tr_piece_index_t
// is ignored. Truncated to 32 bits, 2^32 + 1 would pass for piece 1.
TEST_F(ResumeTest, savedSequentialDownloadFromPieceOutOfRange)
{
    auto map = tr_variant::Map{ 1U };
    map.try_emplace(TR_KEY_sequential_download_from_piece, int64_t{ 0x1'0000'0001 });

    auto builder = tr_torrent_builder{ session_ };
    auto const* const tor = torrentInit(builder, { PieceSize, PieceSize }, std::move(map));
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ(0U, tor->sequential_download_from_piece());
}

// A saved peer limit that doesn't fit in uint16_t is ignored, so the torrent
// keeps the session's default. Truncated to 16 bits, 70000 would load as 4464
// and -1 as 65535.
TEST_F(ResumeTest, savedMaxPeersOutOfRange)
{
    auto const saved_values = std::array{ int64_t{ 70000 }, int64_t{ -1 } };

    for (size_t i = 0; i < std::size(saved_values); ++i) {
        SCOPED_TRACE(saved_values[i]);

        auto map = tr_variant::Map{ 1U };
        map.try_emplace(TR_KEY_max_peers, saved_values[i]);

        // The file size sets the info hash, so each value gets a torrent of its own.
        auto builder = tr_torrent_builder{ session_ };
        auto const* const tor = torrentInit(builder, { i + 1U }, std::move(map));
        ASSERT_NE(nullptr, tor);
        EXPECT_EQ(session_->peerLimitPerTorrent(), tor->peer_limit());
    }
}

// Saved byte counts that are negative are ignored, so the counts start at zero.
// Converted to uint64_t, -1 would load as 2^64 - 1.
TEST_F(ResumeTest, savedByteCountsNegative)
{
    auto map = tr_variant::Map{ 3U };
    map.try_emplace(TR_KEY_corrupt, int64_t{ -1 });
    map.try_emplace(TR_KEY_downloaded, int64_t{ -1 });
    map.try_emplace(TR_KEY_uploaded, int64_t{ -1 });

    auto builder = tr_torrent_builder{ session_ };
    auto const* const tor = torrentInit(builder, { 1U }, std::move(map));
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ(0U, tor->bytes_corrupt_.ever());
    EXPECT_EQ(0U, tor->bytes_downloaded_.ever());
    EXPECT_EQ(0U, tor->bytes_uploaded_.ever());
}

// A saved bandwidth priority that doesn't fit in tr_priority_t is ignored.
// Truncated to int8_t, 257 would pass for TR_PRI_HIGH.
TEST_F(ResumeTest, savedBandwidthPriorityOutOfRange)
{
    auto map = tr_variant::Map{ 1U };
    map.try_emplace(TR_KEY_bandwidth_priority, int64_t{ 257 });

    auto builder = tr_torrent_builder{ session_ };
    auto const* const tor = torrentInit(builder, { 1U }, std::move(map));
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ(TR_PRI_NORMAL, tor->get_priority());
}

// A saved ratio mode that isn't a tr_ratiolimit loads as TR_RATIOLIMIT_GLOBAL.
// Truncated to uint8_t, 257 would pass for TR_RATIOLIMIT_SINGLE.
TEST_F(ResumeTest, savedRatioModeOutOfRange)
{
    auto const saved_values = std::array{ int64_t{ 7 }, int64_t{ 257 } };

    for (size_t i = 0; i < std::size(saved_values); ++i) {
        SCOPED_TRACE(saved_values[i]);

        auto ratio = tr_variant::Map{ 1U };
        ratio.try_emplace(TR_KEY_ratio_mode, saved_values[i]);
        auto map = tr_variant::Map{ 1U };
        map.try_emplace(TR_KEY_seed_ratio_limit, std::move(ratio));

        // The file size sets the info hash, so each value gets a torrent of its own.
        auto builder = tr_torrent_builder{ session_ };
        auto const* const tor = torrentInit(builder, { i + 1U }, std::move(map));
        ASSERT_NE(nullptr, tor);
        EXPECT_EQ(TR_RATIOLIMIT_GLOBAL, tor->seed_ratio_mode());
    }
}

// A saved idle mode that isn't a tr_idlelimit loads as TR_IDLELIMIT_GLOBAL.
// Truncated to uint8_t, 257 would pass for TR_IDLELIMIT_SINGLE.
TEST_F(ResumeTest, savedIdleModeOutOfRange)
{
    auto const saved_values = std::array{ int64_t{ 7 }, int64_t{ 257 } };

    for (size_t i = 0; i < std::size(saved_values); ++i) {
        SCOPED_TRACE(saved_values[i]);

        auto idle = tr_variant::Map{ 1U };
        idle.try_emplace(TR_KEY_idle_mode, saved_values[i]);
        auto map = tr_variant::Map{ 1U };
        map.try_emplace(TR_KEY_idle_limit, std::move(idle));

        // The file size sets the info hash, so each value gets a torrent of its own.
        auto builder = tr_torrent_builder{ session_ };
        auto const* const tor = torrentInit(builder, { i + 1U }, std::move(map));
        ASSERT_NE(nullptr, tor);
        EXPECT_EQ(TR_IDLELIMIT_GLOBAL, tor->idle_limit_mode());
    }
}

} // namespace tr::test
