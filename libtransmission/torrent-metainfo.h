// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // std::byte
#include <cstdint> // uint32_t, uint64_t
#include <ctime>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libtransmission/block-info.h"
#include "libtransmission/macros.h"
#include "libtransmission/magnet-metainfo.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/torrent-files.h"
#include "libtransmission/types.h"
#include "libtransmission/variant.h"

struct tr_error;

struct tr_torrent_metainfo : public tr_magnet_metainfo {
public:
    [[nodiscard]] auto empty() const noexcept
    {
        return std::empty(*files_);
    }

    // Without `include_piece_hashes`, piece_hashes() is null afterwards,
    // and piece_hashes_in() can copy them out of `benc` later.
    bool parse_benc(std::string_view benc, tr_error* error = nullptr, bool include_piece_hashes = true);

    // Helper function wrapper around parseBenc().
    // If you're looping through several files, passing in a non-nullptr
    // `contents` can reduce the number of memory allocations needed to
    // load multiple files.
    [[nodiscard]] bool parse_torrent_file(
        std::string_view benc_filename,
        std::vector<char>* contents = nullptr,
        tr_error* error = nullptr,
        bool include_piece_hashes = true);

    // Writes announce_list() into `benc_filename`, this torrent's .torrent file.
    // Also updates info_dict_offset(), since the announce keys precede the info dict.
    // On failure, the file is left unchanged.
    [[nodiscard]] bool save_announce_list(std::string_view benc_filename, tr_error* error = nullptr);

    // A .torrent file of `top`'s keys and an 'info' key whose value is
    // `info_dict`, copied as it is, since re-encoding a dict whose keys
    // aren't sorted changes its info hash. Also returns where `info_dict` starts.
    // `top` must not have an 'info' key.
    [[nodiscard]] static std::pair<std::string, uint64_t> make_benc(tr_variant::Map top, std::string_view info_dict);

    // FILES

    [[nodiscard]] auto const& files() const noexcept TR_LIFETIMEBOUND
    {
        return *files_;
    }
    [[nodiscard]] auto const& shared_files() const noexcept
    {
        return files_;
    }
    [[nodiscard]] auto file_count() const noexcept
    {
        return files().file_count();
    }
    [[nodiscard]] auto file_size(tr_file_index_t i) const
    {
        return files().file_size(i);
    }
    [[nodiscard]] auto const& file_subpath(tr_file_index_t i) const
    {
        return files().path(i);
    }

    void set_file_subpaths(std::span<std::pair<tr_file_index_t, std::string_view> const> subpaths);

    /// BLOCK INFO

    [[nodiscard]] constexpr auto const& block_info() const noexcept
    {
        return block_info_;
    }

    [[nodiscard]] constexpr auto block_count() const noexcept
    {
        return block_info().block_count();
    }
    [[nodiscard]] constexpr auto byte_loc(uint64_t nth_byte) const noexcept
    {
        return block_info().byte_loc(nth_byte);
    }
    [[nodiscard]] constexpr auto block_loc(tr_block_index_t block) const noexcept
    {
        return block_info().block_loc(block);
    }
    [[nodiscard]] constexpr auto block_last_loc(tr_block_index_t block) const noexcept
    {
        return block_info().block_last_loc(block);
    }
    [[nodiscard]] constexpr auto piece_loc(tr_piece_index_t piece, uint32_t offset = 0, uint32_t length = 0) const noexcept
    {
        return block_info().piece_loc(piece, offset, length);
    }
    [[nodiscard]] constexpr auto block_size(tr_block_index_t block) const noexcept
    {
        return block_info().block_size(block);
    }
    [[nodiscard]] constexpr auto block_span_for_piece(tr_piece_index_t piece) const noexcept
    {
        return block_info().block_span_for_piece(piece);
    }
    [[nodiscard]] constexpr auto piece_count() const noexcept
    {
        return block_info().piece_count();
    }
    [[nodiscard]] constexpr auto piece_size() const noexcept
    {
        return block_info().piece_size();
    }
    [[nodiscard]] constexpr auto piece_size(tr_piece_index_t piece) const noexcept
    {
        return block_info().piece_size(piece);
    }
    [[nodiscard]] auto size_of_pieces(tr_bitfield const& pieces) const noexcept
    {
        return block_info().size_of_pieces(pieces);
    }
    [[nodiscard]] constexpr auto total_size() const noexcept
    {
        return block_info().total_size();
    }

    // OTHER PROPERTIES

    [[nodiscard]] constexpr auto const& comment() const noexcept
    {
        return comment_;
    }
    [[nodiscard]] constexpr auto const& creator() const noexcept
    {
        return creator_;
    }
    [[nodiscard]] constexpr auto const& source() const noexcept
    {
        return source_;
    }

    [[nodiscard]] constexpr auto is_private() const noexcept
    {
        return is_private_;
    }

    // The 'pieces' hashes, or null if they were let go.
    [[nodiscard]] constexpr auto const& piece_hashes() const noexcept
    {
        return piece_hashes_;
    }

    [[nodiscard]] tr_sha1_digest_t const& piece_hash(tr_piece_index_t const piece) const noexcept
    {
        TR_ASSERT(piece_hashes_);
        return (*piece_hashes_)[piece];
    }

    // Null lets them go. The .torrent file still has them, at piece_hashes_offset().
    void set_piece_hashes(std::shared_ptr<std::vector<tr_sha1_digest_t> const> hashes) noexcept
    {
        piece_hashes_ = std::move(hashes);
    }

    // Where the 'pieces' hashes start in the .torrent file.
    [[nodiscard]] constexpr uint64_t piece_hashes_offset() const noexcept
    {
        return info_dict_offset_ + pieces_offset_in_info_dict_;
    }

    // Copies the 'pieces' hashes out of `benc`, the bytes this was parsed from.
    [[nodiscard]] std::shared_ptr<std::vector<tr_sha1_digest_t> const> piece_hashes_in(std::string_view benc) const;

    // Reads one piece's hash from `benc_filename`, first at `piece_hashes_offset`,
    // falling back to parsing `benc_filename` and checking `info_hash`.
    // Sets `error` only if it returns nothing.
    [[nodiscard]] static std::optional<tr_sha1_digest_t> read_piece_hash(
        std::string_view benc_filename,
        tr_sha1_digest_t const& info_hash,
        tr_piece_index_t piece_count,
        uint64_t piece_hashes_offset,
        tr_piece_index_t piece,
        tr_error* error = nullptr);

    // Reads every piece's hash from `benc_filename`, checked against `info_hash`
    // and `piece_count`. Sets `error` only if it returns null.
    [[nodiscard]] static std::shared_ptr<std::vector<tr_sha1_digest_t> const> read_piece_hashes(
        std::string_view benc_filename,
        tr_sha1_digest_t const& info_hash,
        tr_piece_index_t piece_count,
        tr_error* error = nullptr);

    // Fills `setme` with the bytes at `offset` in `benc_filename`, such as
    // a piece of the info dict for BEP 9 peers.
    [[nodiscard]] static bool read_file_bytes(
        std::string_view benc_filename,
        uint64_t offset,
        std::span<std::byte> setme,
        tr_error* error = nullptr);

    [[nodiscard]] constexpr bool has_v1_metadata() const noexcept
    {
        // need 'pieces' field and 'files' or 'length'
        // TODO check for 'files' or 'length'
        return pieces_offset_in_info_dict_ != 0U;
    }

    [[nodiscard]] constexpr bool has_v2_metadata() const noexcept
    {
        return is_v2_;
    }

    [[nodiscard]] constexpr auto const& date_created() const noexcept
    {
        return date_created_;
    }

    [[nodiscard]] constexpr auto info_dict_size() const noexcept
    {
        return info_dict_size_;
    }

    [[nodiscard]] constexpr auto info_dict_offset() const noexcept
    {
        return info_dict_offset_;
    }

    // UTILS

    [[nodiscard]] auto torrent_file(std::string_view const torrent_dir = {}) const
    {
        return make_filename(torrent_dir, ".torrent");
    }

    [[nodiscard]] auto magnet_file(std::string_view const torrent_dir = {}) const
    {
        return make_filename(torrent_dir, ".magnet");
    }

    [[nodiscard]] auto resume_file(std::string_view const resume_dir = {}) const
    {
        return make_filename(resume_dir, ".resume");
    }

    // These write, copy, rename, and remove a torrent's stored files while
    // no read above has the file open, which Windows requires.

    [[nodiscard]] static bool save_file(std::string_view benc_filename, std::string_view benc, tr_error* error = nullptr);

    // Copies `src_filename` to `benc_filename`, which keeps its old
    // contents until the copy is whole.
    [[nodiscard]] static bool copy_file(
        std::string_view src_filename,
        std::string_view benc_filename,
        tr_error* error = nullptr);

    // Where Transmission 3.00 stored the .torrent and .resume files.
    // migrate_file() renames them to torrent_file() and resume_file().
    [[nodiscard]] auto legacy_torrent_file(std::string_view const torrent_dir) const
    {
        return make_legacy_filename(torrent_dir, ".torrent");
    }

    [[nodiscard]] auto legacy_resume_file(std::string_view const resume_dir) const
    {
        return make_legacy_filename(resume_dir, ".resume");
    }

    // Renames the file Transmission 3.00 named, and returns whether it did.
    // If a file already has the current name, removes the old one instead.
    static bool migrate_file(
        std::string_view dirname,
        std::string_view name,
        std::string_view info_hash_string,
        std::string_view suffix);

    static void remove_file(
        std::string_view dirname,
        std::string_view name,
        std::string_view info_hash_string,
        std::string_view suffix);

private:
    friend struct MetainfoHandler;
    [[nodiscard]] static bool parse_impl(tr_torrent_metainfo& setme, std::string_view benc, tr_error* error);
    [[nodiscard]] static std::string fix_webseed_url(tr_torrent_metainfo const& tm, std::string_view url);

    [[nodiscard]] std::string make_filename(std::string_view dirname, std::string_view suffix) const;
    [[nodiscard]] std::string make_legacy_filename(std::string_view dirname, std::string_view suffix) const;

    tr_block_info block_info_ = tr_block_info{ 0, 0 };

    std::shared_ptr<tr_torrent_files const> files_ = tr_torrent_files::empty_shared();

    std::shared_ptr<std::vector<tr_sha1_digest_t> const> piece_hashes_;

    tr::shared_string comment_;
    tr::shared_string creator_;
    tr::shared_string source_;

    time_t date_created_ = 0;

    // Offset + size of the bencoded info dict subset of the bencoded data.
    // Used when loading pieces of it to sent to magnet peers.
    // See https://www.bittorrent.org/beps/bep_0009.html
    uint64_t info_dict_size_ = 0;
    uint64_t info_dict_offset_ = 0;

    // 0 if the info dict has no hashes; otherwise past its leading 'd'
    uint64_t pieces_offset_in_info_dict_ = 0;

    bool has_magnet_info_hash_ = false;
    bool is_private_ = false;
    bool is_v2_ = false;
};
