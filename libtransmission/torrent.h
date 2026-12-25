// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <algorithm>
#include <atomic>
#include <cstddef> // size_t
#include <cstdint> // uint64_t, uint16_t
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <sigslot/signal.hpp>

#include <small/set.hpp>
#include <small/vector.hpp>

#include "libtransmission/announce-list.h"
#include "libtransmission/bandwidth.h"
#include "libtransmission/bitfield.h"
#include "libtransmission/block-info.h"
#include "libtransmission/completion.h"
#include "libtransmission/crypto-utils.h" // tr_rand_obj()
#include "libtransmission/file-piece-map.h"
#include "libtransmission/local-data.h"
#include "libtransmission/log.h"
#include "libtransmission/session.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/torrent-files.h"
#include "libtransmission/torrent-magnet.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"

struct tr_torrent_builder;
class tr_swarm;
struct tr_error;
struct tr_torrent;
struct tr_torrent_announcer;

namespace tr
{
struct StorageDescriptor;
}

// --- Package-visible

void tr_torrentFreeInSessionThread(tr_torrent* tor);

// ---

void tr_torrentChangeMyPort(tr_torrent* tor);

namespace tr::test
{

class RenameTest_multifileTorrent_Test;
class RenameTest_singleFilenameTorrent_Test;
class TorrentDiskIoTest_hashResultForInvalidatedPieceIsDropped_Test;
class TorrentDiskIoTest_lazyCheckOfALostPieceIsDropped_Test;
class TorrentDiskIoTest_stoppingCancelsInFlightLazyPieceCheckAndClosesFiles_Test;
class TorrentDiskIoTest_canceledLazyPieceCheckDoesNotSettleLaterWaiter_Test;
class TorrentDiskIoTest_aSeedChecksAPieceAgainstItsTorrentFile_Test;
class TorrentDiskIoTest_aLazyCheckWithoutTheTorrentFileSendsNothing_Test;
class TorrentDiskIoTest_aTrackerEditDuringAPieceCheckKeepsThePiece_Test;
class TorrentDiskIoWorkersTest_cancelledVerificationRestoresDeferredPieceHashes_Test;
class UploadTest;

} // namespace tr::test

/** @brief Torrent object */
struct tr_torrent {
    using Speed = tr::Values::Speed;

    class ResumeHelper
    {
    public:
        void load_checked_pieces(tr_bitfield const& checked, time_t const* mtimes /*file_count()*/);
        void load_blocks(tr_bitfield blocks);
        void load_completion_move_pending(bool val) noexcept;
        void load_date_added(time_t when) noexcept;
        void load_date_done(time_t when) noexcept;
        void load_download_dir(std::string_view dir) noexcept;
        void load_incomplete_dir(std::string_view dir) noexcept;
        void load_seconds_downloading_before_current_start(time_t when) noexcept;
        void load_seconds_seeding_before_current_start(time_t when) noexcept;
        void load_start_when_stable(bool val) noexcept;

        [[nodiscard]] tr_bitfield const& blocks() const noexcept;
        [[nodiscard]] tr_bitfield const& checked_pieces() const noexcept;
        [[nodiscard]] std::vector<time_t> const& file_mtimes() const noexcept;
        [[nodiscard]] time_t date_active() const noexcept;
        [[nodiscard]] time_t date_added() const noexcept;
        [[nodiscard]] time_t date_done() const noexcept;
        [[nodiscard]] time_t seconds_downloading(time_t now) const noexcept;
        [[nodiscard]] time_t seconds_seeding(time_t now) const noexcept;
        [[nodiscard]] bool start_when_stable() const noexcept;

    private:
        friend class tr::test::RenameTest_multifileTorrent_Test;
        friend class tr::test::RenameTest_singleFilenameTorrent_Test;
        friend class tr::test::UploadTest;
        friend struct tr_torrent;

        explicit ResumeHelper(tr_torrent& tor)
            : tor_{ tor }
        {
        }

        tr_torrent& tor_;
    };

    class CumulativeCount
    {
    public:
        [[nodiscard]] constexpr auto start_new_session() noexcept
        {
            prev_ += cur_;
            cur_ = {};
        }

        [[nodiscard]] constexpr auto during_this_session() const noexcept
        {
            return cur_;
        }

        [[nodiscard]] constexpr auto ever() const noexcept
        {
            return cur_ + prev_;
        }

        constexpr auto& operator+=(uint64_t count) noexcept
        {
            cur_ += count;
            return *this;
        }

        constexpr void reduce(uint64_t count) // subtract w/underflow guard
        {
            cur_ = cur_ >= count ? cur_ - count : 0U;
        }

        constexpr void set_prev(uint64_t count) noexcept
        {
            prev_ = count;
        }

    private:
        uint64_t prev_ = {};
        uint64_t cur_ = {};
    };

    // ---

    explicit tr_torrent(tr_torrent_metainfo&& tm)
        : metainfo_{ std::move(tm) }
        , completion_{ this, &metainfo_.block_info() }
    {
    }

    void set_location(std::string_view location, bool move_from_old_path, int volatile* setme_state);

    void rename_path(std::string_view oldpath, std::string_view newname, tr_torrent_rename_done_func&& callback);

    // these functions should become private when possible,
    // but more refactoring is needed before that can happen
    // because much of tr_torrent's impl is in the non-member C bindings

    // Used to add metainfo to a magnet torrent.
    void set_metainfo(tr_torrent_metainfo tm);

    [[nodiscard]] auto unique_lock() const
    {
        return session->unique_lock();
    }

    void save_resume_file();

    [[nodiscard]] constexpr auto started_recently(time_t const now, time_t recent_secs = 120) const noexcept
    {
        return now - date_started_ <= recent_secs;
    }

    /// SPEED LIMIT

    [[nodiscard]] constexpr auto& bandwidth() noexcept
    {
        return bandwidth_;
    }

    [[nodiscard]] constexpr auto const& bandwidth() const noexcept
    {
        return bandwidth_;
    }

    constexpr void set_speed_limit(tr_direction dir, Speed limit)
    {
        if (bandwidth().set_desired_speed(dir, limit)) {
            set_dirty();
        }
    }

    constexpr void use_speed_limit(tr_direction dir, bool do_use)
    {
        if (bandwidth().set_limited(dir, do_use)) {
            set_dirty();
        }
    }

    constexpr void use_session_limits(bool const do_use) noexcept
    {
        auto const changed_up = bandwidth().honor_parent_limits(tr_direction::Up, do_use);
        auto const changed_down = bandwidth().honor_parent_limits(tr_direction::Down, do_use);
        if (changed_up || changed_down) {
            set_dirty();
        }
    }

    [[nodiscard]] constexpr auto speed_limit(tr_direction dir) const
    {
        return bandwidth().get_desired_speed(dir);
    }

    [[nodiscard]] constexpr auto uses_session_limits() const noexcept
    {
        return bandwidth().are_parent_limits_honored(tr_direction::Up);
    }

    [[nodiscard]] constexpr auto uses_speed_limit(tr_direction dir) const noexcept
    {
        return bandwidth().is_limited(dir);
    }

    /// BLOCK INFO

    [[nodiscard]] constexpr auto const& block_info() const noexcept
    {
        return metainfo_.block_info();
    }

    [[nodiscard]] constexpr auto block_count() const noexcept
    {
        return metainfo_.block_count();
    }
    [[nodiscard]] constexpr auto byte_loc(uint64_t byte) const noexcept
    {
        return metainfo_.byte_loc(byte);
    }
    [[nodiscard]] constexpr auto block_loc(tr_block_index_t block) const noexcept
    {
        return metainfo_.block_loc(block);
    }
    [[nodiscard]] constexpr auto block_last_loc(tr_block_index_t block) const noexcept
    {
        return metainfo_.block_last_loc(block);
    }
    [[nodiscard]] constexpr auto piece_loc(tr_piece_index_t piece, uint32_t offset = 0, uint32_t length = 0) const noexcept
    {
        return metainfo_.piece_loc(piece, offset, length);
    }
    [[nodiscard]] constexpr auto block_size(tr_block_index_t block) const noexcept
    {
        return metainfo_.block_size(block);
    }
    [[nodiscard]] constexpr auto block_span_for_piece(tr_piece_index_t piece) const noexcept
    {
        return metainfo_.block_span_for_piece(piece);
    }
    [[nodiscard]] constexpr auto piece_count() const noexcept
    {
        return metainfo_.piece_count();
    }
    [[nodiscard]] constexpr auto piece_size() const noexcept
    {
        return metainfo_.piece_size();
    }
    [[nodiscard]] constexpr auto piece_size(tr_piece_index_t piece) const noexcept
    {
        return metainfo_.piece_size(piece);
    }
    [[nodiscard]] auto size_of_pieces(tr_bitfield const& pieces) const noexcept
    {
        return metainfo_.size_of_pieces(pieces);
    }
    [[nodiscard]] constexpr auto total_size() const noexcept
    {
        return metainfo_.total_size();
    }

    [[nodiscard]] tr_block_span_t block_span_for_file(tr_file_index_t file) const noexcept;

    /// COMPLETION

    [[nodiscard]] auto left_until_done() const
    {
        return completion_.left_until_done();
    }

    [[nodiscard]] auto size_when_done() const
    {
        return completion_.size_when_done();
    }

    // O(1) after its first call, unlike left_until_done(); see tr_completion.
    [[nodiscard]] size_t count_missing_wanted_blocks() const
    {
        return completion_.count_missing_wanted_blocks();
    }

    [[nodiscard]] constexpr auto has_metainfo() const noexcept
    {
        return completion_.has_metainfo();
    }

    [[nodiscard]] constexpr auto has_all() const noexcept
    {
        return completion_.has_all();
    }

    [[nodiscard]] constexpr auto has_none() const noexcept
    {
        return completion_.has_none();
    }

    [[nodiscard]] auto count_has_bytes_in_file(tr_file_index_t const file) const noexcept
    {
        return completion_.count_has_bytes_in_span(byte_span_for_file(file));
    }

    // True if every byte of the file is ours, which an empty file's are.
    [[nodiscard]] bool has_file(tr_file_index_t file) const noexcept;

    [[nodiscard]] auto has_piece(tr_piece_index_t piece) const
    {
        return completion_.has_piece(piece);
    }

    [[nodiscard]] constexpr bool is_piece_checked(tr_piece_index_t const piece) const
    {
        return checked_pieces_.test(piece);
    }

    [[nodiscard]] constexpr auto has_block(tr_block_index_t block) const
    {
        return completion_.has_block(block);
    }

    // True if the block is ours, or will be once its write or its
    // piece's hash finishes. Peers use this instead of has_block() to
    // tell whether they still need a block.
    [[nodiscard]] bool has_block_or_pending(tr_block_index_t const block) const
    {
        return has_block(block) || blocks_pending_write_.contains(block) || blocks_awaiting_hash_.contains(block);
    }

    // Blocks has_block_or_pending() counts but has_block() does not yet:
    // still in left_until_done(), though no longer requested from anyone.
    [[nodiscard]] size_t count_pending_blocks() const noexcept
    {
        return std::size(blocks_pending_write_) + std::size(blocks_awaiting_hash_);
    }

    // count_pending_blocks() in wanted pieces, by is_block_wanted(). A block
    // of a piece deselected while it was pending is in no left count.
    // Recounted on a file selection change.
    [[nodiscard]] constexpr size_t count_pending_wanted_blocks() const noexcept
    {
        return n_pending_wanted_blocks_;
    }

    [[nodiscard]] auto has_blocks(tr_block_span_t span) const
    {
        return completion_.has_blocks(span);
    }

    [[nodiscard]] auto count_missing_blocks_in_piece(tr_piece_index_t piece) const
    {
        return completion_.count_missing_blocks_in_piece(piece);
    }

    [[nodiscard]] auto count_missing_bytes_in_piece(tr_piece_index_t piece) const
    {
        return completion_.count_missing_bytes_in_piece(piece);
    }

    [[nodiscard]] constexpr auto has_total() const
    {
        return completion_.has_total();
    }

    [[nodiscard]] auto create_piece_bitfield() const
    {
        return completion_.create_piece_bitfield();
    }

    [[nodiscard]] constexpr bool is_done() const noexcept
    {
        return completeness_ != TR_LEECH;
    }

    // Whether a completed torrent's files are leaving the incomplete dir.
    // This stays set until the done step runs.
    [[nodiscard]] constexpr bool completion_move_pending() const noexcept
    {
        return completion_move_pending_;
    }

    [[nodiscard]] constexpr bool is_seed() const noexcept
    {
        return completeness_ == TR_SEED;
    }

    [[nodiscard]] constexpr bool is_partial_seed() const noexcept
    {
        return completeness_ == TR_PARTIAL_SEED;
    }

    void amount_done_bins(std::span<float> const tab) const
    {
        completion_.amount_done(tab);
    }

    /// FILE <-> PIECE

    [[nodiscard]] auto piece_span_for_file(tr_file_index_t file) const
    {
        return fpm_->piece_span_for_file(file);
    }

    [[nodiscard]] auto file_offset(tr_block_info::Location const loc) const noexcept
    {
        return fpm_->file_offset(loc.byte);
    }

    /// WANTED

    [[nodiscard]] bool piece_is_wanted(tr_piece_index_t piece) const
    {
        return files_wanted_.piece_wanted(piece);
    }

    // a block that straddles two pieces is wanted if either is
    [[nodiscard]] bool is_block_wanted(tr_block_index_t const block) const
    {
        return completion_.is_block_wanted(block);
    }

    [[nodiscard]] constexpr bool file_is_wanted(tr_file_index_t file) const
    {
        return files_wanted_.file_wanted(file);
    }

    void init_files_wanted(std::span<tr_file_index_t const> files, bool wanted)
    {
        set_files_wanted(files, wanted, /*is_bootstrapping*/ true);
    }

    void set_files_wanted(std::span<tr_file_index_t const> files, bool wanted)
    {
        set_files_wanted(files, wanted, /*is_bootstrapping*/ false);
    }

    /// PRIORITIES

    [[nodiscard]] constexpr tr_priority_t piece_priority(tr_piece_index_t const piece) const
    {
        return file_priorities_.piece_priority(piece);
    }

    [[nodiscard]] constexpr tr_priority_t file_priority(tr_file_index_t const file) const noexcept
    {
        return file_priorities_.file_priority(file);
    }

    void set_file_priorities(std::span<tr_file_index_t const> files, tr_priority_t priority);

    /// LOCATION

    [[nodiscard]] constexpr auto const& current_dir() const noexcept
    {
        return current_dir_;
    }

    [[nodiscard]] constexpr auto const& download_dir() const noexcept
    {
        return download_dir_;
    }

    [[nodiscard]] constexpr auto const& incomplete_dir() const noexcept
    {
        return incomplete_dir_;
    }

    /// METAINFO

    [[nodiscard]] constexpr auto const& metainfo() const noexcept
    {
        return metainfo_;
    }

    /// METAINFO - FILES

    [[nodiscard]] auto const& files() const noexcept
    {
        return metainfo_.files();
    }

    [[nodiscard]] auto file_count() const noexcept
    {
        return metainfo_.file_count();
    }

    /** Whether the torrent's content lands in a directory of its own, either
        because it holds more than one file or because its one file sits in a
        subdirectory. */
    [[nodiscard]] bool is_folder() const;

    [[nodiscard]] auto const& file_subpath(tr_file_index_t i) const
    {
        return metainfo_.file_subpath(i);
    }

    [[nodiscard]] auto file_size(tr_file_index_t i) const
    {
        return metainfo_.file_size(i);
    }

    void set_files(tr_torrent_files files)
    {
        metainfo_.set_files(std::move(files));
        invalidate_storage_descriptor();
    }

    // The views refer to the torrent's directories, not to the returned container.
    [[nodiscard]] small::max_size_vector<std::string_view, 2> search_paths() const;

    [[nodiscard]] std::optional<tr_torrent_files::FoundFile> find_file(tr_file_index_t file_index) const;

    // A snapshot of this torrent's on-disk layout for disk IO, cached until
    // something in it changes. The session lock guards the cache.
    [[nodiscard]] std::shared_ptr<tr::StorageDescriptor const> storage_descriptor() const;

    // Call after changing anything that affects where this torrent's data
    // lives on disk: dirs, file subpaths, wanted files, or the metainfo.
    //
    // Dirs and file subpaths change inside disk-IO barriers, so no op in
    // flight holds a stale layout, except that tr_torrentSetDownloadDir()
    // changes the download dir at once, on the caller's thread. Wanted
    // files, the preallocation mode, and the partial-file suffix may
    // change at any time. They only decide how a missing file gets
    // created, and an op in flight at worst creates it the old way.
    void invalidate_storage_descriptor();

    [[nodiscard]] bool has_any_local_data() const;

    /// METAINFO - TRACKERS

    [[nodiscard]] constexpr auto const& announce_list() const noexcept
    {
        return metainfo_.announce_list();
    }

    [[nodiscard]] bool set_announce_list(tr_announce_list announce_list);

    [[nodiscard]] bool set_announce_list(std::string_view announce_list_str);

    /// METAINFO - WEBSEEDS

    [[nodiscard]] constexpr auto webseed_count() const noexcept
    {
        return metainfo_.webseed_count();
    }

    [[nodiscard]] constexpr auto const& webseed(size_t i) const
    {
        return metainfo_.webseed(i);
    }

    /// METAINFO - OTHER

    void set_name(std::string_view name)
    {
        metainfo_.set_name(name);
        invalidate_storage_descriptor();
    }

    [[nodiscard]] constexpr auto const& name() const noexcept
    {
        return metainfo_.name();
    }

    [[nodiscard]] constexpr auto const& info_hash() const noexcept
    {
        return metainfo_.info_hash();
    }

    [[nodiscard]] constexpr auto is_private() const noexcept
    {
        return metainfo_.is_private();
    }

    [[nodiscard]] constexpr auto is_public() const noexcept
    {
        return !this->is_private();
    }

    [[nodiscard]] constexpr auto const& info_hash_string() const noexcept
    {
        return metainfo_.info_hash_string();
    }

    [[nodiscard]] constexpr auto date_created() const noexcept
    {
        return metainfo_.date_created();
    }

    [[nodiscard]] auto torrent_filename() const
    {
        return metainfo_.torrent_file();
    }

    [[nodiscard]] auto magnet_filename() const
    {
        return metainfo_.magnet_file();
    }

    [[nodiscard]] auto store_filename() const
    {
        return has_metainfo() ? torrent_filename() : magnet_filename();
    }

    [[nodiscard]] auto torrent_file() const
    {
        return metainfo_.torrent_file(session->torrentDir());
    }

    [[nodiscard]] auto magnet_file() const
    {
        return metainfo_.magnet_file(session->torrentDir());
    }

    [[nodiscard]] auto store_file() const
    {
        return has_metainfo() ? torrent_file() : magnet_file();
    }

    [[nodiscard]] auto resume_file() const
    {
        return metainfo_.resume_file(session->resumeDir());
    }

    [[nodiscard]] auto magnet() const
    {
        return metainfo_.magnet();
    }

    [[nodiscard]] constexpr auto const& comment() const noexcept
    {
        return metainfo_.comment();
    }

    [[nodiscard]] constexpr auto const& creator() const noexcept
    {
        return metainfo_.creator();
    }

    [[nodiscard]] constexpr auto const& source() const noexcept
    {
        return metainfo_.source();
    }

    [[nodiscard]] constexpr auto info_dict_size() const noexcept
    {
        return metainfo_.info_dict_size();
    }

    [[nodiscard]] constexpr auto info_dict_offset() const noexcept
    {
        return metainfo_.info_dict_offset();
    }

    /// METAINFO - PIECE CHECKSUMS

    // Reads `length` bytes at `offset` in a piece we have, to send to a
    // peer. A piece whose files changed since it was last checked is
    // hashed first, as a tr::LocalData data op. If that check fails, so
    // does the read, and a failed hash sets the torrent's local error.
    // `on_read` may run before this returns.
    void read_piece_data(tr_piece_index_t piece, uint32_t offset, uint32_t length, tr::LocalData::OnRead on_read);

    /// METAINFO - MAGNET

    [[nodiscard]] std::optional<tr_metadata_piece> get_metadata_piece(int64_t piece) const;

    // `size` is the metadata size announced by the peer that sent the piece
    void set_metadata_piece(int64_t size, int64_t piece, void const* data, size_t len);

    // `size` is the metadata size announced by the peer that will be asked
    [[nodiscard]] std::optional<int64_t> get_next_metadata_request(int64_t size, time_t now);

    [[nodiscard]] tr::Values::Percent get_metadata_percent() const noexcept;

    ///

    [[nodiscard]] tr_stat stats() const;

    [[nodiscard]] constexpr auto queue_direction() const noexcept
    {
        return is_done() ? tr_direction::Up : tr_direction::Down;
    }

    [[nodiscard]] constexpr auto is_queued(tr_direction const dir) const noexcept
    {
        return is_queued_ && dir == queue_direction();
    }

    void set_is_queued(bool queued = true) noexcept
    {
        if (is_queued_ != queued) {
            is_queued_ = queued;
            mark_changed();
            set_dirty();
        }
    }

    [[nodiscard]] constexpr auto allows_pex() const noexcept
    {
        return this->is_public() && this->session->allows_pex();
    }

    [[nodiscard]] constexpr auto allows_dht() const noexcept
    {
        return this->is_public() && this->session->allowsDHT();
    }

    [[nodiscard]] constexpr auto allows_lpd() const noexcept // local peer discovery
    {
        return this->is_public() && this->session->allowsLPD();
    }

    [[nodiscard]] auto allows_holepunch() const noexcept
    {
        return this->is_public() && this->session->allowsUTP();
    }

    [[nodiscard]] constexpr bool client_can_download() const
    {
        return this->is_piece_transfer_allowed(tr_direction::PeerToClient);
    }

    [[nodiscard]] constexpr bool client_can_upload() const
    {
        return this->is_piece_transfer_allowed(tr_direction::ClientToPeer);
    }

    void set_download_dir(std::string_view path, bool is_new_torrent = false);

    // `first_found_dir` is the dir a lookup found the first file in, empty if
    // it found none. Without it, the short lane looks, and the incomplete dir
    // stands in until it has.
    void refresh_current_dir(std::optional<tr::shared_string> const& first_found_dir = {});

    [[nodiscard]] constexpr auto id() const noexcept
    {
        return unique_id_;
    }

    void init_id(tr_torrent_id_t id) noexcept
    {
        TR_ASSERT(unique_id_ == tr_torrent_id_t{});
        TR_ASSERT(id != tr_torrent_id_t{});
        unique_id_ = id;
    }

    constexpr void set_date_active(time_t when) noexcept
    {
        this->date_active_ = when;

        bump_date_changed(when);
        set_dirty();
    }

    void add_uploaded(uint32_t const n_bytes, time_t const now) noexcept
    {
        bytes_uploaded_ += n_bytes;
        set_date_active(now);
        session->add_uploaded(n_bytes, now);
    }

    void add_downloaded(uint32_t const n_bytes, time_t const now) noexcept
    {
        bytes_downloaded_ += n_bytes;
        set_date_active(now);
        session->add_downloaded(n_bytes, now);
    }

    [[nodiscard]] constexpr auto activity() const noexcept
    {
        if (verify_state_ == VerifyState::Active) {
            return TR_STATUS_CHECK;
        }

        if (verify_state_ == VerifyState::Queued) {
            return TR_STATUS_CHECK_WAIT;
        }

        if (is_running()) {
            return is_done() ? TR_STATUS_SEED : TR_STATUS_DOWNLOAD;
        }

        if (is_queued(tr_direction::Up) && session->queueEnabled(tr_direction::Up)) {
            return TR_STATUS_SEED_WAIT;
        }

        if (is_queued(tr_direction::Down) && session->queueEnabled(tr_direction::Down)) {
            return TR_STATUS_DOWNLOAD_WAIT;
        }

        return TR_STATUS_STOPPED;
    }

    [[nodiscard]] constexpr auto const& labels() const noexcept
    {
        return labels_;
    }

    void set_labels(tr_labels_t const& new_labels);

    /** Return the mime-type (e.g. "audio/x-flac") that matches more of the
        torrent's content than any other mime-type. */
    [[nodiscard]] std::string_view primary_mime_type() const;

    void set_sequential_download(bool is_sequential) noexcept
    {
        if (is_sequential != sequential_download_) {
            sequential_download_ = is_sequential;
            sequential_download_changed_(this, is_sequential);
            set_dirty();
        }
    }

    [[nodiscard]] constexpr auto is_sequential_download() const noexcept
    {
        return sequential_download_;
    }

    bool set_sequential_download_from_piece(tr_piece_index_t piece) noexcept
    {
        auto const is_valid = piece < piece_count();
        if (is_valid && piece != sequential_download_from_piece_) {
            sequential_download_from_piece_ = piece;
            sequential_download_from_piece_changed_(this, piece);
            return true;
        }
        return false;
    }

    [[nodiscard]] constexpr auto sequential_download_from_piece() const noexcept
    {
        return sequential_download_from_piece_;
    }

    [[nodiscard]] constexpr bool is_running() const noexcept
    {
        return is_running_;
    }

    [[nodiscard]] constexpr auto is_stopping() const noexcept
    {
        return is_stopping_;
    }

    // Whether `tr_torrentRemove()` has been called. Set on the caller's thread,
    // before the session thread queues the removal, so RPC leaves the torrent
    // out of its replies from then on, even one that runs in between.
    [[nodiscard]] auto is_deleting() const noexcept
    {
        return is_deleting_.load();
    }

    constexpr void stop_soon() noexcept
    {
        is_stopping_ = true;
    }

    void start(bool bypass_queue, std::optional<bool> has_any_local_data);

    // Stops the torrent's peers, webseeds, and announces, then closes its
    // files and saves its resume file once its disk IO in flight has landed.
    void stop_now();

    [[nodiscard]] constexpr auto has_changed_since(time_t when) const noexcept
    {
        return date_changed_ > when;
    }

    void set_bandwidth_group(std::string_view group_name);

    [[nodiscard]] constexpr auto get_priority() const noexcept
    {
        return bandwidth().get_priority();
    }

    constexpr void set_priority(tr_priority_t const priority) noexcept
    {
        if (get_priority() != priority) {
            bandwidth().set_priority(priority);
            set_dirty();
        }
    }

    [[nodiscard]] constexpr auto const& bandwidth_group() const noexcept
    {
        return bandwidth_group_;
    }

    [[nodiscard]] constexpr auto peer_limit() const noexcept
    {
        return max_connected_peers_;
    }

    constexpr void set_peer_limit(uint16_t val) noexcept
    {
        if (max_connected_peers_ != val) {
            max_connected_peers_ = val;
            set_dirty();
        }
    }

    // --- idleness

    void set_idle_limit_mode(tr_idlelimit mode) noexcept
    {
        // RPC and resume files pass modes through unchecked, so ignore an invalid one.
        auto const is_valid = mode == TR_IDLELIMIT_GLOBAL || mode == TR_IDLELIMIT_SINGLE || mode == TR_IDLELIMIT_UNLIMITED;
        if (idle_limit_mode_ != mode && is_valid) {
            idle_limit_mode_ = mode;
            set_dirty();
        }
    }

    [[nodiscard]] constexpr auto idle_limit_mode() const noexcept
    {
        return idle_limit_mode_;
    }

    constexpr void set_idle_limit_minutes(uint16_t idle_minutes) noexcept
    {
        if ((idle_limit_minutes_ != idle_minutes) && (idle_minutes > 0)) {
            idle_limit_minutes_ = idle_minutes;
            set_dirty();
        }
    }

    [[nodiscard]] constexpr auto idle_limit_minutes() const noexcept
    {
        return idle_limit_minutes_;
    }

    [[nodiscard]] constexpr std::optional<time_t> idle_seconds(time_t now) const noexcept
    {
        auto const activity = this->activity();

        if (activity == TR_STATUS_DOWNLOAD || activity == TR_STATUS_SEED) {
            if (auto const latest = std::max(date_started_, date_active_); latest != 0) {
                return std::max(now - latest, time_t{ 0 });
            }
        }

        return {};
    }

    // --- seed ratio

    constexpr void set_seed_ratio_mode(tr_ratiolimit mode) noexcept
    {
        // RPC and resume files pass modes through unchecked, so ignore an invalid one.
        auto const is_valid = mode == TR_RATIOLIMIT_GLOBAL || mode == TR_RATIOLIMIT_SINGLE || mode == TR_RATIOLIMIT_UNLIMITED;
        if (seed_ratio_mode_ != mode && is_valid) {
            seed_ratio_mode_ = mode;
            set_dirty();
        }
    }

    [[nodiscard]] constexpr auto seed_ratio_mode() const noexcept
    {
        return seed_ratio_mode_;
    }

    constexpr void set_seed_ratio(double desired_ratio)
    {
        if (static_cast<int>(seed_ratio_ * 100.0) != static_cast<int>(desired_ratio * 100.0)) {
            seed_ratio_ = desired_ratio;
            set_dirty();
        }
    }

    [[nodiscard]] auto seed_ratio() const noexcept
    {
        return seed_ratio_;
    }

    [[nodiscard]] constexpr std::optional<double> effective_seed_ratio() const noexcept
    {
        auto const mode = seed_ratio_mode();

        if (mode == TR_RATIOLIMIT_SINGLE) {
            return seed_ratio_;
        }

        if (mode == TR_RATIOLIMIT_GLOBAL && session->isRatioLimited()) {
            return session->desiredRatio();
        }

        return {};
    }

    // ---

    void do_idle_work()
    {
        if (needs_completeness_check_) {
            needs_completeness_check_ = false;
            recheck_completeness();
        }

        if (is_stopping_) {
            tr_torrentStop(this);
        }
    }

    [[nodiscard]] constexpr auto announce_key() const noexcept
    {
        return announce_key_;
    }

    [[nodiscard]] constexpr tr_peer_id_t const& peer_id() const noexcept
    {
        return peer_id_;
    }

    // Call this when a block arrives from a peer.
    // Returns false if the block can't be saved now: we have it or are
    // saving it, the torrent is being verified, or an admin op on the
    // whole torrent is pending. Discard the data in that case.
    [[nodiscard]] bool on_block_received(tr_block_index_t block);

    // Writes a block that on_block_received() accepted.
    // The block doesn't count as ours until the write finishes.
    // See on_block_written().
    void save_block(tr_block_index_t block, std::unique_ptr<tr::LocalData::BlockData> data);

    void on_block_written(tr_block_index_t block, tr_error const& error);

    [[nodiscard]] constexpr auto& error() noexcept
    {
        return error_;
    }

    [[nodiscard]] constexpr auto const& error() const noexcept
    {
        return error_;
    }

    void stop_if_seed_limit_reached();

    [[nodiscard]] constexpr auto obfuscated_hash_equals(tr_sha1_digest_t const& test) const noexcept
    {
        return obfuscated_hash_ == test;
    }

    // --- queue position

    [[nodiscard]] auto queue_position() const noexcept
    {
        return session->torrent_queue().get_pos(id());
    }

    void set_queue_position(size_t const new_pos) // NOLINT(readability-make-member-function-const)
    {
        for (auto const& changed_id : session->torrent_queue().set_pos(id(), new_pos)) {
            if (auto* const tor = session->torrents().get(changed_id)) {
                tor->mark_changed();
            }
        }
    }

    static void queue_move_top(std::span<tr_torrent* const> torrents);

    static void queue_move_up(std::span<tr_torrent* const> torrents);

    static void queue_move_down(std::span<tr_torrent* const> torrents);

    static void queue_move_bottom(std::span<tr_torrent* const> torrents);

    static constexpr struct {
        bool operator()(tr_torrent const* a, tr_torrent const* b) const noexcept
        {
            return a->queue_position() < b->queue_position();
        }
    } CompareQueuePosition{};

    // ---

    sigslot::signal<tr_torrent*, bool /*because_downloaded_last_piece*/> done_;
    sigslot::signal<tr_torrent*, tr_piece_index_t> got_bad_piece_;
    sigslot::signal<tr_torrent*, tr_piece_index_t> piece_completed_;
    sigslot::signal<tr_torrent*> doomed_;
    sigslot::signal<tr_torrent*> got_metainfo_;
    sigslot::signal<tr_torrent*> started_;
    sigslot::signal<tr_torrent*> stopped_;
    sigslot::signal<tr_torrent*> swarm_is_all_upload_only_;
    sigslot::signal<tr_torrent*> undone_; // is_done() became false
    sigslot::signal<tr_torrent*, std::span<tr_file_index_t const>, bool> files_wanted_changed_;
    sigslot::signal<tr_torrent*, std::span<tr_file_index_t const>, tr_priority_t> priority_changed_;
    sigslot::signal<tr_torrent*, bool> sequential_download_changed_;
    sigslot::signal<tr_torrent*, tr_piece_index_t> sequential_download_from_piece_changed_;

    CumulativeCount bytes_corrupt_;
    CumulativeCount bytes_downloaded_;
    CumulativeCount bytes_uploaded_;

    tr_session* session = nullptr;

    tr_torrent_announcer* torrent_announcer = nullptr;

    tr_swarm* swarm = nullptr;

    time_t lpdAnnounceAt = 0;

private:
    friend class tr::test::TorrentDiskIoTest_hashResultForInvalidatedPieceIsDropped_Test;
    friend class tr::test::TorrentDiskIoTest_lazyCheckOfALostPieceIsDropped_Test;
    friend class tr::test::TorrentDiskIoTest_stoppingCancelsInFlightLazyPieceCheckAndClosesFiles_Test;
    friend class tr::test::TorrentDiskIoTest_canceledLazyPieceCheckDoesNotSettleLaterWaiter_Test;
    friend class tr::test::TorrentDiskIoTest_aSeedChecksAPieceAgainstItsTorrentFile_Test;
    friend class tr::test::TorrentDiskIoTest_aLazyCheckWithoutTheTorrentFileSendsNothing_Test;
    friend class tr::test::TorrentDiskIoTest_aTrackerEditDuringAPieceCheckKeepsThePiece_Test;
    friend class tr::test::TorrentDiskIoWorkersTest_cancelledVerificationRestoresDeferredPieceHashes_Test;
    friend class tr::test::UploadTest;
    friend bool tr_torrentSetMetainfoFromFile(tr_torrent* tor, tr_torrent_metainfo const* metainfo, char const* filename);
    friend tr_torrent* tr_torrentNew(tr_torrent_builder* builder, tr_torrent** setme_duplicate_of);
    friend void tr_torrentFreeInSessionThread(tr_torrent* tor);
    friend void tr_torrentRemoveInSessionThread(tr_torrent* tor, bool delete_flag);
    friend void tr_torrentRemove(tr_torrent* tor, bool delete_flag);
    friend void tr_torrentStart(tr_torrent* tor);
    friend void tr_torrentStartNow(tr_torrent* tor);
    friend void tr_torrentStop(tr_torrent* tor);
    friend void tr_torrentVerify(tr_torrent* tor);

    enum class VerifyState : uint8_t { None, Queued, Active };

    // Tracks a torrent's error state, either local (e.g. file IO errors)
    // or tracker errors (e.g. warnings returned by a tracker).
    class Error
    {
    public:
        [[nodiscard]] constexpr auto empty() const noexcept
        {
            return error_type_ == tr_stat::Error::Ok;
        }

        [[nodiscard]] constexpr auto error_type() const noexcept
        {
            return error_type_;
        }

        [[nodiscard]] constexpr auto is_local_error() const noexcept
        {
            return error_type_ == tr_stat::Error::LocalError;
        }

        [[nodiscard]] constexpr auto is_tracker() const noexcept
        {
            return error_type_ == tr_stat::Error::TrackerError || error_type_ == tr_stat::Error::TrackerWarning;
        }

        [[nodiscard]] constexpr auto const& announce_url() const noexcept
        {
            return announce_url_;
        }

        [[nodiscard]] constexpr auto const& errmsg() const noexcept
        {
            return errmsg_;
        }

        void set_tracker_warning(tr::shared_string announce_url, std::string_view errmsg);
        void set_tracker_error(tr::shared_string announce_url, std::string_view errmsg);
        void set_local_error(std::string_view errmsg);

        void clear() noexcept;
        void clear_if_tracker() noexcept;

    private:
        tr::shared_string announce_url_; // the source for tracker errors/warnings
        std::string errmsg_;
        tr_stat::Error error_type_ = tr_stat::Error::Ok;
    };

    // Helper class to smooth out speed estimates.
    // Used to prevent temporary speed changes from skewing the ETA too much.
    class SimpleSmoothedSpeed
    {
    public:
        constexpr auto update(uint64_t time_msec, Speed speed) noexcept
        {
            // If the old speed is too old, just replace it
            if (timestamp_msec_ + MaxAgeMSec <= time_msec) {
                timestamp_msec_ = time_msec;
                speed_ = speed;
            }

            // To prevent the smoothing from being overwhelmed by frequent calls
            // to update(), do nothing if not enough time elapsed since last update.
            else if (timestamp_msec_ + MinUpdateMSec <= time_msec) {
                timestamp_msec_ = time_msec;
                speed_ = (speed_ * 4U + speed) / 5U;
            }

            return speed_;
        }

    private:
        static auto constexpr MaxAgeMSec = 4000U;
        static auto constexpr MinUpdateMSec = 800U;

        uint64_t timestamp_msec_ = {};
        Speed speed_;
    };

    [[nodiscard]] constexpr auto seconds_downloading(time_t now) const noexcept
    {
        auto n_secs = seconds_downloading_before_current_start_;

        if (is_running()) {
            if (date_done_ > date_started_) {
                n_secs += date_done_ - date_started_;
            } else if (date_done_ == time_t{}) {
                n_secs += now - date_started_;
            }
        }

        return n_secs;
    }

    [[nodiscard]] constexpr auto seconds_seeding(time_t now) const noexcept
    {
        auto n_secs = seconds_seeding_before_current_start_;

        if (is_running()) {
            if (date_done_ > date_started_) {
                n_secs += now - date_done_;
            } else if (date_done_ != time_t{}) {
                n_secs += now - date_started_;
            }
        }

        return n_secs;
    }

    // Hashes pieces we just finished downloading and records the results.
    // An answer arrives later, by which time its piece may have been
    // invalidated and downloaded again. A token says which version of a
    // piece was hashed, so a hash of an older version is dropped. While a
    // verify is queued, it only records the tokens: see hash_tokens_.
    void test_pieces(std::span<tr_piece_index_t const> pieces);

    // The blocks in `span` that are held back until a hash passes, in order.
    [[nodiscard]] auto blocks_awaiting_hash_in(tr_block_span_t span) const;
    void maybe_end_write_hold();

    // True if each of the piece's blocks is written: counted, or held
    // back until the piece's hash passes.
    [[nodiscard]] bool is_piece_written(tr_piece_index_t piece) const;

    // Counts the held-back blocks in `span` that no hash in flight still
    // covers, and completes the pieces that they finish.
    void count_written_blocks(tr_block_span_t span);

    [[nodiscard]] constexpr std::optional<uint16_t> effective_idle_limit_minutes() const noexcept
    {
        auto const mode = idle_limit_mode();

        if (mode == TR_IDLELIMIT_SINGLE) {
            return idle_limit_minutes();
        }

        if (mode == TR_IDLELIMIT_GLOBAL && session->isIdleLimited()) {
            return session->idleLimitMinutes();
        }

        return {};
    }

    [[nodiscard]] constexpr std::optional<time_t> idle_seconds_left(time_t now) const noexcept
    {
        auto const idle_limit_minutes = effective_idle_limit_minutes();
        if (!idle_limit_minutes) {
            return {};
        }

        auto const idle_seconds = this->idle_seconds(now);
        if (!idle_seconds) {
            return {};
        }

        auto const idle_limit_seconds = static_cast<time_t>(*idle_limit_minutes * 60U);
        return idle_limit_seconds > *idle_seconds ? idle_limit_seconds - *idle_seconds : time_t{ 0U };
    }

    [[nodiscard]] constexpr bool is_piece_transfer_allowed(tr_direction direction) const noexcept
    {
        if (!is_running()) {
            return false;
        }

        if (uses_speed_limit(direction) && speed_limit(direction).is_zero()) {
            return false;
        }

        if (uses_session_limits()) {
            if (auto const limit = session->active_speed_limit(direction); limit && limit->is_zero()) {
                return false;
            }
        }

        return true;
    }

    constexpr void set_needs_completeness_check() noexcept
    {
        needs_completeness_check_ = true;
    }

    void set_files_wanted(std::span<tr_file_index_t const> files, bool wanted, bool is_bootstrapping);

    void set_verify_state(VerifyState state);

    // tr_verifier's view of the torrent. Defined in torrent.cc.
    class VerifyMediator;

    // Ends a verify, whether waiting for its close, queued, or running.
    // The piece hashes it held back start.
    void cancel_verify();

    [[nodiscard]] constexpr std::optional<tr::Values::Percent> verify_progress() const noexcept
    {
        if (verify_state_ != VerifyState::Active) {
            return {};
        }

        // the last piece can be short; min() trims it
        auto const checked = std::min(uint64_t{ verify_checked_pieces_ } * piece_size(), total_size());
        return tr::Values::Percent{ checked, total_size() };
    }

    // must be called after the torrent's announce list changes.
    void on_announce_list_changed();

    [[nodiscard]] tr_byte_span_t byte_span_for_file(tr_file_index_t file) const
    {
        return fpm_->byte_span_for_file(file);
    }

    bool use_metainfo_from_file(tr_torrent_metainfo const* metainfo, char const* filename, tr_error* error);

    // ---

    void set_has_piece(tr_piece_index_t piece, bool has);

    // Keep n_pending_wanted_blocks_ in step as a block joins or leaves
    // blocks_pending_write_ or blocks_awaiting_hash_.
    void on_pending_block_added(tr_block_index_t block);
    void on_pending_block_removed(tr_block_index_t block);
    void recount_pending_wanted_blocks();

    constexpr void bump_date_changed(time_t when)
    {
        date_changed_ = std::max(date_changed_, when);
    }

    void mark_changed();

    constexpr void bump_date_edited(time_t when)
    {
        date_edited_ = std::max(date_edited_, when);
    }

    void mark_edited();

    constexpr void set_dirty(bool dirty = true) noexcept
    {
        is_dirty_ = dirty;
    }

    [[nodiscard]] constexpr auto is_dirty() const noexcept
    {
        return is_dirty_;
    }

    void init(tr_torrent_builder const& builder);

    void on_metainfo_updated();
    void on_metainfo_completed();
    void on_have_all_metainfo(int64_t size);
    void on_piece_completed(tr_piece_index_t piece);
    void on_piece_failed(tr_piece_index_t piece);

    using OnPieceChecked = std::function<void(bool ok)>;

    struct PieceCheckWaiters {
        uint64_t token = 0U;
        std::vector<OnPieceChecked> waiters;
    };

    // Hashes the piece as a tr::LocalData data op, and reports to
    // `on_checked`, maybe before this returns.
    void check_piece_lazily(tr_piece_index_t piece, OnPieceChecked on_checked);
    void on_piece_checked(tr_piece_index_t piece, uint64_t token, std::optional<tr_sha1_digest_t> const& hash);
    void cancel_piece_checks();
    void on_file_completed(tr_file_index_t file) const;
    void on_tracker_response(tr_tracker_event const* event);

    void recheck_completeness();

    [[nodiscard]] bool use_new_metainfo(std::vector<char> const& metadata, tr_error* error);

    // With `clear_killed_move`, the move also clears the copies that an
    // earlier move, killed partway, left at the old location.
    void set_location_in_session_thread(
        std::function<std::string()> path,
        bool move_from_old_path,
        int volatile* setme_state,
        bool clear_killed_move = false,
        std::function<void(tr_torrent_id_t, tr_error const&)> on_finished = {});

    // The two session-thread halves of rename_path(), on either side of the disk work.
    [[nodiscard]] tr_error check_rename(std::string_view oldpath, std::string_view newname) const;
    void apply_rename(std::string_view oldpath, std::string_view newname);

    // Moves a done torrent's files to where they end up, then runs the done step.
    // `after_kill` says a kill interrupted this move in an earlier session.
    // Only then are same-named files left in the incomplete dir known to be
    // this torrent's copies, and cleared.
    void finish_completion(bool recent_change, bool was_running, bool after_kill = false) const;

    // Once the short lane has looked at the files, unchecks the pieces of
    // those changed since the resume file was saved, picks the current dir
    // from where they are, and calls `then` with whether it found any.
    void check_files_at_startup(std::function<void(tr_torrent*, bool has_any_local_data)> then);

    // What start() changed, for a start that finds no data to put back.
    struct StartUndo {
        // the seed ratio mode start() lifted, if any
        std::optional<tr_ratiolimit> ratio_mode;
        time_t date_started = {};
    };

    void start_in_session_thread(std::optional<bool> has_any_local_data, StartUndo undo);
    void maybe_finish_stop_close();

    // Stops the torrent and verifies it. With `new_torrent`, a torrent whose
    // files all look complete hashes only its first piece, and is a seed if
    // that passes, unless the session fully verifies added torrents.
    // With `run_added_script`, it runs once the torrent's dir is known.
    void queue_verify(bool new_torrent, bool run_added_script = false);
    void with_piece_hashes(std::function<void(bool)> then);
    [[nodiscard]] bool is_piece_hash(tr_piece_index_t piece, std::optional<tr_sha1_digest_t> const& hash) const noexcept;
    void maybe_drop_piece_hashes() noexcept;
    void on_piece_hashes_unreadable(tr_error const& read_error);

    void check_new_seed(uint64_t token, std::vector<time_t> mtimes);
    void start_verifier(bool has_local_data, std::vector<time_t> mtimes);

    //tr_stat stats_ = {};

    Error error_;

    // true iff the piece was verified more recently than any of the piece's
    // files' mtimes (file_mtimes_). If checked_pieces_.test(piece) is false,
    // it means that piece needs to be checked before its data is used.
    tr_bitfield checked_pieces_ = tr_bitfield{ 0 };

    // blocks we've received and are writing to disk.
    // A block leaves this set when its write finishes.
    // Not a tr_bitfield: each time that fills from empty, it reallocates and zeroes
    // an array covering every block index up to the one set, up to hundreds of KB.
    std::unordered_set<tr_block_index_t> blocks_pending_write_;

    // Written blocks that complete a piece whose hash hasn't passed.
    // completion_ counts them once no piece they belong to is being
    // hashed, so it never counts a piece that might be bad.
    small::set<tr_block_index_t> blocks_awaiting_hash_;

    // count_pending_wanted_blocks()
    size_t n_pending_wanted_blocks_ = 0U;

    // Which version of a piece each hash is checking. An entry lives until
    // its hash's result arrives or the piece loses a block. While a verify
    // is queued, test_pieces() adds entries without starting their hashes;
    // cancelling the verify starts them, and starting it drops them.
    std::unordered_map<tr_piece_index_t, uint64_t> hash_tokens_;
    uint64_t next_hash_token_ = 0U;

    // Who's waiting on each piece's lazy check, tagged with a generation token
    // so a canceled check's result can't settle a later check's waiters.
    std::unordered_map<tr_piece_index_t, PieceCheckWaiters> piece_check_waiters_;
    uint64_t next_piece_check_token_ = 0U;

    // What to call once the piece hashes are read from the .torrent file.
    // See with_piece_hashes().
    std::vector<std::function<void(bool)>> piece_hashes_waiters_;

    tr_labels_t labels_;

    tr_torrent_metainfo metainfo_;

    // A magnet link's info dict downloads, keyed by the size that peers announced.
    // A peer announcing a wrong size stalls only its own.
    std::map<int64_t, tr_metadata_download> metadata_downloads_;

    tr_bandwidth bandwidth_;

    tr_completion completion_;

    std::shared_ptr<tr_file_piece_map const> fpm_ = tr_file_piece_map::empty_shared();

    // see storage_descriptor()
    mutable std::shared_ptr<tr::StorageDescriptor const> storage_descriptor_;

    // when Transmission thinks the torrent's files were last changed
    std::vector<time_t> file_mtimes_;

    tr::shared_string bandwidth_group_;

    // Where the files are when the torrent is complete.
    tr::shared_string download_dir_;

    // Where the files are when the torrent is incomplete.
    // An empty value indicates the 'incomplete_dir' feature is unused.
    tr::shared_string incomplete_dir_;

    // Where the files are now.
    // Will equal either download_dir or incomplete_dir
    tr::shared_string current_dir_;

    tr_sha1_digest_t obfuscated_hash_ = {};

    mutable SimpleSmoothedSpeed eta_speed_;

    tr_files_wanted files_wanted_{ fpm_.get() };
    tr_file_priorities file_priorities_{ fpm_.get() };

    /* If the initiator of the connection receives a handshake in which the
     * peer_id does not match the expected peerid, then the initiator is
     * expected to drop the connection. Note that the initiator presumably
     * received the peer information from the tracker, which includes the
     * peer_id that was registered by the peer. The peer_id from the tracker
     * and in the handshake are expected to match.
     */
    tr_peer_id_t peer_id_ = tr_peerIdInit();

    time_t date_active_ = 0;
    time_t date_added_ = 0;
    time_t date_changed_ = 0;
    time_t date_done_ = 0;
    time_t date_edited_ = 0;
    time_t date_started_ = 0;

    time_t seconds_downloading_before_current_start_ = 0;
    time_t seconds_seeding_before_current_start_ = 0;

    tr_piece_index_t verify_checked_pieces_ = 0;
    double seed_ratio_ = 0.0;

    tr_announce_key_t announce_key_ = tr_rand_obj<tr_announce_key_t>();

    tr_torrent_id_t unique_id_ = 0;

    tr_ratiolimit seed_ratio_mode_ = TR_RATIOLIMIT_GLOBAL;

    tr_idlelimit idle_limit_mode_ = TR_IDLELIMIT_GLOBAL;

    VerifyState verify_state_ = VerifyState::None;
    uint64_t verify_token_ = 0U;

    // Changes with each start(), so a file lookup can tell it's stale.
    uint64_t start_token_ = 0U;

    // Changes with each refresh_current_dir(), so a file lookup can tell it's stale.
    uint64_t current_dir_token_ = 0U;

    tr_completeness completeness_ = TR_LEECH;
    // Changes with completeness_, so a deferred done step can tell it's stale.
    uint64_t completeness_token_ = 0U;

    uint16_t idle_limit_minutes_ = 0;

    uint16_t max_connected_peers_ = TrDefaultPeerLimitTorrent;

    // Saved in the resume file, so a restart can finish what a kill interrupts.
    bool completion_move_pending_ = false;

    // Whether torrent_file() holds metainfo_ in a config dir this session owns,
    // so the piece hashes can be read from it.
    bool has_torrent_file_ = false;

    std::atomic<bool> is_deleting_ = false;
    bool removal_queued_ = false;
    bool pending_stop_close_ = false;
    bool is_dirty_ = false;
    bool is_queued_ = false;
    bool is_running_ = false;
    bool is_stopping_ = false;

    bool finished_seeding_by_idle_ = false;

    bool needs_completeness_check_ = true;

    bool sequential_download_ = false;

    tr_piece_index_t sequential_download_from_piece_ = 0;

    // start the torrent after all the startup scaffolding is done,
    // e.g. fetching metadata from peers and/or verifying the torrent
    bool start_when_stable_ = false;
};

// ---

[[nodiscard]] constexpr bool tr_isTorrent(tr_torrent const* tor) noexcept
{
    return tor != nullptr && tor->session != nullptr;
}

#define tr_logAddCriticalTor(tor, msg) tr_logAddCritical(msg, (tor)->name())
#define tr_logAddErrorTor(tor, msg) tr_logAddError(msg, (tor)->name())
#define tr_logAddWarnTor(tor, msg) tr_logAddWarn(msg, (tor)->name())
#define tr_logAddInfoTor(tor, msg) tr_logAddInfo(msg, (tor)->name())
#define tr_logAddDebugTor(tor, msg) tr_logAddDebug(msg, (tor)->name())
#define tr_logAddTraceTor(tor, msg) tr_logAddTrace(msg, (tor)->name())
