// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno> // for EINVAL
#include <cstddef>
#include <cstdint>
#include <functional> // std::hash
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <tuple> // std::tuple_size_v
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/benc.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/error.h"
#include "libtransmission/file-utils.h"
#include "libtransmission/file.h"
#include "libtransmission/log.h"
#include "libtransmission/quark.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/torrent-files.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/types.h"
#include "libtransmission/variant.h"

using namespace std::literals;

/**
 * @brief Ensure that the URLs for multfile torrents end in a slash.
 *
 * See https://www.bittorrent.org/beps/bep_0019.html#metadata-extension
 * for background on how the trailing slash is used for "url-list"
 * fields.
 *
 * This function is to workaround some .torrent generators, such as
 * mktorrent and very old versions of utorrent, that don't add the
 * trailing slash for multifile torrents if omitted by the end user.
 */
std::string tr_torrent_metainfo::fix_webseed_url(tr_torrent_metainfo const& tm, std::string_view url)
{
    url = tr_strv_strip(url);

    if (tm.file_count() > 1U && !std::empty(url) && url.back() != '/') {
        return std::string{ url } + '/';
    }

    return std::string{ url };
}

namespace
{
auto constexpr MaxBencDepth = 32;

// Reads of a stored .torrent file take this shared, and its rewrites and
// removals take it unique, since Windows won't replace or remove an open file.
// Every path to a stored file shares its basename, so stripes go by basename.
[[nodiscard]] std::shared_mutex& torrent_file_mutex(std::string_view const filename)
{
    // Leaked on purpose, so a worker thread still reading during static
    // destruction never meets a destroyed mutex.
    static auto* const mutexes = new std::array<std::shared_mutex, 64>{};
    return (*mutexes)[std::hash<std::string_view>{}(tr_sys_path_basename(filename)) % std::size(*mutexes)];
}

[[nodiscard]] std::shared_ptr<std::vector<tr_sha1_digest_t> const> copy_piece_hashes(char const* const src, size_t const n)
{
    auto hashes = std::vector<tr_sha1_digest_t>(n);
    if (n != 0U) {
        std::copy_n(src, n * sizeof(tr_sha1_digest_t), reinterpret_cast<char*>(std::data(hashes)));
    }
    return std::make_shared<std::vector<tr_sha1_digest_t> const>(std::move(hashes));
}
} // namespace

struct MetainfoHandler final : public tr::benc::BasicHandler<MaxBencDepth> {
    using BasicHandler = tr::benc::BasicHandler<MaxBencDepth>;

    tr_torrent_metainfo& tm_;
    bool const include_piece_hashes_;
    tr_torrent_files files_;
    size_t n_pieces_ = 0;
    uint32_t piece_size_ = {};
    int64_t length_ = 0;
    std::string encoding_ = "UTF-8";
    std::string_view info_dict_begin_;
    bool seen_info_dict_ = false;
    tr_tracker_tier_t tier_ = 0;
    std::string file_subpath_;
    int64_t file_length_ = 0;

    enum class State : uint8_t {
        UsePath,
        FileTree,
        Files,
        FilesIgnored,
        PieceLayers,
    };
    State state_ = State::UsePath;

    MetainfoHandler(tr_torrent_metainfo& tm, bool const include_piece_hashes)
        : tm_{ tm }
        , include_piece_hashes_{ include_piece_hashes }
    {
    }

    bool Key(std::string_view key, Context const& context) override
    {
        return BasicHandler::Key(key, context);
    }

    bool StartDict(Context const& context) override
    {
        // TODO Bittorrent v2. For now just parse and throw away.
        if (state_ == State::FileTree) {
            auto const path_element = currentKey();
            if (!path_element) {
                return false;
            }

            addSubpath(*path_element);
        } else if (pathIs(InfoKey)) {
            if (seen_info_dict_) {
                context.error.set(EINVAL, "duplicate 'info' dict");
                return false;
            }

            seen_info_dict_ = true;
            info_dict_begin_ = context.raw();
            tm_.info_dict_offset_ = context.tokenSpan().first;
        } else if (pathIs(InfoKey, FileTreeKey)) {
            state_ = State::FileTree;
            file_subpath_.clear();
            file_length_ = 0;
        } else if (pathIs(PieceLayersKey)) {
            state_ = State::PieceLayers;
        }

        return BasicHandler::StartDict(context);
    }

    bool EndDict(Context const& context) override
    {
        BasicHandler::EndDict(context);

        if (pathIs(InfoKey)) {
            return finishInfoDict(context);
        }

        if (depth() == 0) // top
        {
            return finish(context);
        }

        if (state_ == State::FileTree) // bittorrent v2 format
        {
            // v2, ignore for today
            tr_logAddInfo("'file tree' is ignored");
            state_ = State::UsePath;
        } else if (state_ == State::Files) // bittorrent v1 format
        {
            if (!addFile(context)) {
                return false;
            }

            file_subpath_.clear();
        } else if (state_ == State::PieceLayers) {
            state_ = State::UsePath;
        }

        return depth() > 0;
    }

    bool StartArray(Context const& context) override
    {
        if (pathIs(InfoKey, FilesKey)) {
            state_ = std::empty(files_) ? State::Files : State::FilesIgnored;
            file_subpath_.clear();
            file_length_ = 0;
        } else if (pathStartsWith(InfoKey, FilesKey, ArrayKey, PathUtf8Key)) {
            // torrent has a utf8 path, drop the other one due to probable non-utf8 encoding
            file_subpath_.clear();
        }

        return BasicHandler::StartArray(context);
    }

    bool EndArray(Context const& context) override
    {
        BasicHandler::EndArray(context);

        if ((state_ == State::Files || state_ == State::FilesIgnored) && currentKey() == FilesKey) // bittorrent v1 format
        {
            state_ = State::UsePath;
            return true;
        }

        if (depth() == 2 && key(1) == AnnounceListKey) {
            ++tier_;
        }

        return true;
    }

    bool Int64(int64_t value, Context const& /*context*/) override
    {
        auto unhandled = false;

        if (state_ == State::FilesIgnored) {
            // no-op
        } else if (state_ == State::FileTree || state_ == State::Files) {
            if (currentKey() == LengthKey) {
                file_length_ = value;
            } else if (pathIs(InfoKey, FilesKey, ArrayKey, MtimeKey)) {
                // unused by Transmission
            } else {
                unhandled = true;
            }
        } else if (pathIs(CreationDateKey) || pathIs(InfoKey, CreationDateKey)) {
            tm_.date_created_ = value;
        } else if (pathIs(InfoKey, PrivateKey)) {
            tm_.is_private_ = value != 0;
        } else if (pathIs(PieceLengthKey) || pathIs(InfoKey, PieceLengthKey)) {
            piece_size_ = static_cast<uint32_t>(value);
        } else if (pathIs(InfoKey, LengthKey)) {
            length_ = value;
        } else if (pathIs(InfoKey, MetaVersionKey)) {
            // currently unused. TODO support for bittorrent v2
            // TODO https://github.com/transmission/transmission/issues/458
            tm_.is_v2_ = value == 2;
        } else if (
            pathIs(CodepageKey) || //
            pathIs(DurationKey) || //
            pathIs(EncodedRateKey) || //
            pathIs(HeightKey) || //
            pathIs(InfoKey, EntropyKey) || //
            pathIs(InfoKey, UniqueKey) || //
            pathIs(ProfilesKey, HeightKey) || //
            pathIs(ProfilesKey, WidthKey) || //
            pathIs(UidKey) || //
            pathIs(WidthKey) || //
            pathStartsWith(AzureusPropertiesKey) || //
            pathStartsWith(InfoKey, FileDurationKey) || //
            pathStartsWith(InfoKey, FileMediaKey) || //
            pathStartsWith(InfoKey, ProfilesKey) || //
            pathStartsWith(LibtorrentResumeKey) || //
            pathStartsWith(NodesKey)) {
            // unused by Transmission
        } else {
            unhandled = true;
        }

        if (unhandled) {
            tr_logAddWarn(fmt::format("unexpected: path '{}', int '{}'", path(), value));
        }

        return true;
    }

    bool String(std::string_view value, Context const& context) override
    {
        auto const curdepth = depth();
        auto const current_key = currentKey();
        auto unhandled = false;

        if (state_ == State::FilesIgnored) {
            // no-op
        } else if (state_ == State::FileTree) {
            if (current_key == AttrKey || current_key == PiecesRootKey) {
                // currently unused. TODO support for BEP0047
                // TODO https://github.com/transmission/transmission/issues/3387
            } else {
                unhandled = true;
            }
        } else if (state_ == State::Files) {
            if (curdepth > 1 && (key(curdepth - 1) == PathKey || key(curdepth - 1) == PathUtf8Key)) {
                addSubpath(value);
            } else if (current_key == AttrKey) {
                // currently unused. TODO support for BEP0047
                // TODO https://github.com/transmission/transmission/issues/3387
            } else if (
                pathIs(InfoKey, FilesKey, ArrayKey, Crc32Key) || //
                pathIs(InfoKey, FilesKey, ArrayKey, Ed2kKey) || //
                pathIs(InfoKey, FilesKey, ArrayKey, FilehashKey) || //
                pathIs(InfoKey, FilesKey, ArrayKey, Md5Key) || //
                pathIs(InfoKey, FilesKey, ArrayKey, Md5sumKey) || //
                pathIs(InfoKey, FilesKey, ArrayKey, MtimeKey) || // (why a string?)
                pathIs(InfoKey, FilesKey, ArrayKey, Sha1Key)) {
                // unused by Transmission
            } else {
                unhandled = true;
            }
        } else if (pathIs(CommentKey) || pathIs(CommentUtf8Key)) {
            tm_.comment_ = tr_strv_to_utf8_string(value);
        } else if (pathIs(CreatedByKey) || pathIs(CreatedByUtf8Key)) {
            tm_.creator_ = tr_strv_to_utf8_string(value);
        } else if (
            pathIs(SourceKey) || pathIs(InfoKey, SourceKey) || //
            pathIs(PublisherKey) || pathIs(InfoKey, PublisherKey) || //
            pathIs(PublisherUtf8Key) || pathIs(InfoKey, PublisherUtf8Key)) {
            // “publisher” is rare, but used by BitComet and appears
            // to have the same use as the 'source' key
            // http://wiki.bitcomet.com/inside_bitcomet

            tm_.source_ = tr_strv_to_utf8_string(value);
        } else if (pathIs(AnnounceKey)) {
            tm_.announce_list().add(value, tier_);
        } else if (pathIs(EncodingKey)) {
            encoding_ = tr_strv_strip(value);
        } else if (pathIs(UrlListKey)) {
            tm_.add_webseed(value);
        } else if (pathIs(InfoKey, NameKey) || pathIs(InfoKey, NameUtf8Key)) {
            tm_.set_name(value);
        } else if (pathIs(InfoKey, PiecesKey)) {
            if (tm_.has_v1_metadata()) {
                context.error.set(EINVAL, "invalid duplicate 'pieces'");
                return false;
            }

            static auto constexpr Sha1Len = std::tuple_size_v<tr_sha1_digest_t>;
            auto const len = std::size(value);
            if (len % Sha1Len != 0U) {
                context.error.set(EINVAL, fmt::format("invalid 'pieces' size: {}", len));
                return false;
            }

            n_pieces_ = len / Sha1Len;
            if (include_piece_hashes_) {
                tm_.piece_hashes_ = copy_piece_hashes(std::data(value), n_pieces_);
            }
            if (len != 0U) {
                tm_.pieces_offset_in_info_dict_ = static_cast<uint64_t>(context.tokenSpan().second) - len -
                    tm_.info_dict_offset_;
            }
        } else if (pathStartsWith(PieceLayersKey)) {
            // currently unused. TODO support for bittorrent v2
            // TODO https://github.com/transmission/transmission/issues/458
        } else if (pathStartsWith(AnnounceListKey)) {
            tm_.announce_list().add(value, tier_);
        } else if (curdepth == 2 && (pathStartsWith(HttpSeedsKey) || pathStartsWith(UrlListKey))) {
            tm_.add_webseed(value);
        } else if (pathIs(MagnetInfoKey, DisplayNameKey) && std::empty(tm_.name())) {
            // compatibility with Transmission <= 3.0
            tm_.set_name(value);
        } else if (pathIs(MagnetInfoKey, InfoHashKey)) {
            // compatibility with Transmission <= 3.0
            if (value.length() == sizeof(tr_sha1_digest_t)) {
                std::copy_n(std::data(value), sizeof(tr_sha1_digest_t), reinterpret_cast<char*>(std::data(tm_.info_hash_)));
                tm_.info_hash_str_ = tr_sha1_string{ tm_.info_hash_ };
                tm_.has_magnet_info_hash_ = true;
            }
        } else if (
            pathIs(ChecksumKey) || //
            pathIs(ErrCallbackKey) || //
            pathIs(InfoKey, AttrKey) || //
            pathIs(InfoKey, CrossSeedEntryKey) || //
            pathIs(InfoKey, Ed2kKey) || //
            pathIs(InfoKey, EntropyKey) || //
            pathIs(InfoKey, Md5sumKey) || //
            pathIs(InfoKey, PublisherUrlKey) || //
            pathIs(InfoKey, PublisherUrlUtf8Key) || //
            pathIs(InfoKey, Sha1Key) || //
            pathIs(InfoKey, UniqueKey) || //
            pathIs(InfoKey, XCrossSeedKey) || //
            pathIs(LocaleKey) || //
            pathIs(LogCallbackKey) || //
            pathIs(PublisherUrlKey) || //
            pathIs(PublisherUrlUtf8Key) || //
            pathIs(TitleKey) || //
            pathIs(UidKey) || //
            pathStartsWith(AzureusPrivatePropertiesKey) || //
            pathStartsWith(AzureusPropertiesKey) || //
            pathStartsWith(InfoKey, CollectionsKey) || //
            pathStartsWith(InfoKey, FileDurationKey) || //
            pathStartsWith(InfoKey, ProfilesKey) || //
            pathStartsWith(LibtorrentResumeKey) || //
            pathStartsWith(MagnetInfoKey) || //
            pathStartsWith(NodesKey)) {
            // unused by Transmission
        } else {
            unhandled = true;
        }

        if (unhandled) {
            tr_logAddWarn(fmt::format("unexpected: path '{}', str '{}'", path(), value));
        }

        return true;
    }

private:
    void addSubpath(std::string_view const subpath)
    {
        if (!std::empty(file_subpath_)) {
            file_subpath_ += '/';
        }
        // BEP-3 and BEP-52 says strings are UTF-8, so mask non-conformant path strings
        tr_torrent_files::sanitize_subpath(tr_strv_to_utf8_string(subpath), file_subpath_);
        if (file_subpath_.ends_with('/')) {
            // don't add path separator if this subpath is empty
            file_subpath_.resize(file_subpath_.size() - 1U);
        }
    }

    [[nodiscard]] bool addFile(Context const& context)
    {
        bool ok = true;

        if (std::empty(file_subpath_)) {
            context.error.set(EINVAL, fmt::format("invalid path [{:s}]", file_subpath_));
            ok = false;
        } else {
            files_.add(file_subpath_, file_length_);
        }

        file_length_ = 0;
        // NB: let caller decide how to clear file_tree_.
        // if we're in "files" mode we clear it; if in "file tree" we pop it
        return ok;
    }

    [[nodiscard]] bool finishInfoDict(Context const& context)
    {
        if (std::empty(info_dict_begin_)) {
            context.error.set(EINVAL, "no info_dict found");
            return false;
        }

        if (!tm_.has_v1_metadata()) {
            context.error.set(EINVAL, "missing v1 metadata");
            return false;
        }

        // FIXME: update for hybrid torrents with duplicate info between "file tree" and "files"
        // when "file tree" (bittorrent v2) supported
        if (auto const dupe = files_.find_duplicate_path()) {
            context.error.set(EINVAL, fmt::format("duplicate path [{:s}]", *dupe));
            return false;
        }

        if (auto const root = tr_torrent_files::sanitize_subpath(tm_.name_); !std::empty(root)) {
            files_.insert_subpath_prefix(root);
        }

        TR_ASSERT(info_dict_begin_[0] == 'd');
        TR_ASSERT(context.raw().back() == 'e');
        char const* const begin = &info_dict_begin_.front();
        char const* const end = &context.raw().back() + 1;
        auto const info_dict_benc = std::string_view{ begin, static_cast<size_t>(end - begin) };
        tm_.info_hash_ = tr_sha1::digest(info_dict_benc);
        tm_.info_hash_str_ = tr_sha1_string{ tm_.info_hash_ };

        // only v2 and hybrid torrents have a v2 info hash
        if (tm_.has_v2_metadata()) {
            tm_.info_hash2_ = tr_sha256::digest(info_dict_benc);
            tm_.info_hash2_str_ = tr_sha256_string{ tm_.info_hash2_ };
        }

        tm_.info_dict_size_ = std::size(info_dict_benc);
        return true;
    }

    [[nodiscard]] bool finish(Context const& context)
    {
        // bittorrent 1.0 spec
        // https://www.bittorrent.org/beps/bep_0003.html
        //
        // "There is also a key 'length' or a key 'files', but not both or neither.
        // If 'length' is present then the download represents a single file,
        // otherwise it represents a set of files which go in a directory structure.
        // In the single file case, 'length' maps to the length of the file in bytes."
        if (files_.file_count() == 0 && length_ != 0 && !std::empty(tm_.name_)) {
            files_.add(tr_torrent_files::sanitize_subpath(tm_.name_), length_);
        }

        if (auto const has_metainfo = tm_.info_dict_size() != 0U; has_metainfo) {
            // do some sanity checks to make sure the torrent looks sane
            if (files_.file_count() == 0) {
                if (!context.error) {
                    context.error.set(EINVAL, "no files found");
                }
                return false;
            }

            if (piece_size_ == 0U) {
                if (!context.error) {
                    context.error.set(EINVAL, fmt::format("invalid 'piece length': {}", piece_size_));
                }
                return false;
            }

            if (tm_.is_v2_ && (piece_size_ < TrBlockSize || !std::has_single_bit(piece_size_))) {
                if (!context.error) {
                    context.error.set(EINVAL, fmt::format("BTv2 piece sizes must be powers of 2 and at least 16 KiB"));
                }
                return false;
            }

            tm_.block_info_ = tr_block_info{ files_.total_size(), piece_size_ };
            if (tm_.block_info_.piece_count() != n_pieces_) {
                if (!context.error) {
                    context.error.set(
                        EINVAL,
                        fmt::format("'pieces' and torrent size mismatch: {}, {}", tm_.block_info_.piece_count(), n_pieces_));
                }
                return false;
            }

            tm_.files_ = std::make_shared<tr_torrent_files const>(std::move(files_));
            return true;
        }

        // no metainfo; might be a Transmission 3.00-style magnet file
        auto const ok = tm_.has_magnet_info_hash_;
        return ok;
    }

    static constexpr std::string_view AcodecKey = "acodec"sv;
    static constexpr std::string_view AnnounceKey = "announce"sv;
    static constexpr std::string_view AnnounceListKey = "announce-list"sv;
    static constexpr std::string_view AttrKey = "attr"sv;
    static constexpr std::string_view AzureusPrivatePropertiesKey = "azureus_private_properties"sv;
    static constexpr std::string_view AzureusPropertiesKey = "azureus_properties"sv;
    static constexpr std::string_view ChecksumKey = "checksum"sv;
    static constexpr std::string_view CodepageKey = "codepage"sv;
    static constexpr std::string_view CollectionsKey = "collections"sv;
    static constexpr std::string_view CommentKey = "comment"sv;
    static constexpr std::string_view CommentUtf8Key = "comment.utf-8"sv;
    static constexpr std::string_view Crc32Key = "crc32"sv;
    static constexpr std::string_view CreatedByKey = "created by"sv;
    static constexpr std::string_view CreatedByUtf8Key = "created by.utf-8"sv;
    static constexpr std::string_view CreationDateKey = "creation date"sv;
    static constexpr std::string_view CrossSeedEntryKey = "cross_seed_entry"sv;
    static constexpr std::string_view DisplayNameKey = "display-name"sv;
    static constexpr std::string_view DurationKey = "duration"sv;
    static constexpr std::string_view Ed2kKey = "ed2k"sv;
    static constexpr std::string_view EncodedRateKey = "encoded rate"sv;
    static constexpr std::string_view EncodingKey = "encoding"sv;
    static constexpr std::string_view EntropyKey = "entropy"sv;
    static constexpr std::string_view ErrCallbackKey = "err_callback"sv;
    static constexpr std::string_view FileDurationKey = "file-duration"sv;
    static constexpr std::string_view FileMediaKey = "file-media"sv;
    static constexpr std::string_view FileTreeKey = "file tree"sv;
    static constexpr std::string_view FilehashKey = "filehash"sv;
    static constexpr std::string_view FilesKey = "files"sv;
    static constexpr std::string_view HeightKey = "height"sv;
    static constexpr std::string_view HttpSeedsKey = "httpseeds"sv;
    static constexpr std::string_view InfoKey = "info"sv;
    static constexpr std::string_view InfoHashKey = "info_hash"sv;
    static constexpr std::string_view LengthKey = "length"sv;
    static constexpr std::string_view LibtorrentResumeKey = "libtorrent_resume"sv;
    static constexpr std::string_view LocaleKey = "locale"sv;
    static constexpr std::string_view LogCallbackKey = "log_callback"sv;
    static constexpr std::string_view MagnetInfoKey = "magnet-info"sv;
    static constexpr std::string_view Md5Key = "md5"sv;
    static constexpr std::string_view Md5sumKey = "md5sum"sv;
    static constexpr std::string_view MetaVersionKey = "meta version"sv;
    static constexpr std::string_view MtimeKey = "mtime"sv;
    static constexpr std::string_view NameKey = "name"sv;
    static constexpr std::string_view NameUtf8Key = "name.utf-8"sv;
    static constexpr std::string_view NodesKey = "nodes"sv;
    static constexpr std::string_view PathKey = "path"sv;
    static constexpr std::string_view PathUtf8Key = "path.utf-8"sv;
    static constexpr std::string_view PieceLayersKey = "piece layers"sv;
    static constexpr std::string_view PieceLengthKey = "piece length"sv;
    static constexpr std::string_view PiecesKey = "pieces"sv;
    static constexpr std::string_view PiecesRootKey = "pieces root"sv;
    static constexpr std::string_view PrivateKey = "private"sv;
    static constexpr std::string_view ProfilesKey = "profiles"sv;
    static constexpr std::string_view PublisherKey = "publisher"sv;
    static constexpr std::string_view PublisherUtf8Key = "publisher.utf-8"sv;
    static constexpr std::string_view PublisherUrlKey = "publisher-url"sv;
    static constexpr std::string_view PublisherUrlUtf8Key = "publisher-url.utf-8"sv;
    static constexpr std::string_view Sha1Key = "sha1"sv;
    static constexpr std::string_view SourceKey = "source"sv;
    static constexpr std::string_view TitleKey = "title"sv;
    static constexpr std::string_view UidKey = "uid"sv;
    static constexpr std::string_view UniqueKey = "unique"sv;
    static constexpr std::string_view UrlListKey = "url-list"sv;
    static constexpr std::string_view VcodecKey = "vcodec"sv;
    static constexpr std::string_view WidthKey = "width"sv;
    static constexpr std::string_view XCrossSeedKey = "x_cross_seed"sv;
};

namespace
{
// Finds the top-level info dict and its 'pieces' value.
struct InfoDictSpanHandler final : public tr::benc::BasicHandler<MaxBencDepth> {
    using BasicHandler = tr::benc::BasicHandler<MaxBencDepth>;

    std::optional<uint64_t> begin;
    std::optional<uint64_t> end;
    std::optional<std::string_view> pieces;

    bool StartDict(Context const& context) override
    {
        if (pathIs("info"sv)) {
            if (begin) {
                context.error.set(EINVAL, "duplicate 'info' dict");
                return false;
            }

            begin = context.tokenSpan().first;
        }

        return BasicHandler::StartDict(context);
    }

    bool EndDict(Context const& context) override
    {
        auto const ok = BasicHandler::EndDict(context);
        if (pathIs("info"sv)) {
            end = context.tokenSpan().second;
        }

        return ok;
    }

    bool String(std::string_view const value, Context const& context) override
    {
        if (pathIs("info"sv, "pieces"sv)) {
            if (pieces) {
                context.error.set(EINVAL, "invalid duplicate 'pieces'");
                return false;
            }

            pieces = value;
        }

        return BasicHandler::String(value, context);
    }
};

struct InfoDictSpan {
    uint64_t begin = 0;
    uint64_t end = 0;
    std::optional<std::string_view> pieces;
};

[[nodiscard]] std::optional<InfoDictSpan> parse_info_dict_span(std::string_view const benc, tr_error* const error)
{
    auto stack = tr::benc::ParserStack<MaxBencDepth>{};
    auto handler = InfoDictSpanHandler{};
    auto parse_error = tr_error{};
    if (!tr::benc::parse(benc, stack, handler, nullptr, &parse_error)) {
        if (!parse_error) {
            parse_error.set(EINVAL, "invalid metainfo");
        }
        if (error != nullptr) {
            *error = std::move(parse_error);
        }
        return {};
    }

    if (!handler.begin || !handler.end) {
        if (error != nullptr) {
            error->set(EINVAL, "missing 'info' dict");
        }

        return {};
    }

    return InfoDictSpan{ .begin = *handler.begin, .end = *handler.end, .pieces = handler.pieces };
}

[[nodiscard]] std::optional<std::string_view> read_pieces_bytes(
    std::string_view const benc_filename,
    tr_sha1_digest_t const& info_hash,
    tr_piece_index_t const piece_count,
    std::vector<char>& contents,
    tr_error* const error)
{
    {
        auto const lock = std::shared_lock{ torrent_file_mutex(benc_filename) };
        if (!tr_file_read(benc_filename, contents, error)) {
            return {};
        }
    }

    auto const benc = std::string_view{ std::data(contents), std::size(contents) };
    auto const span = parse_info_dict_span(benc, error);
    if (!span) {
        return {};
    }

    static auto constexpr HashLen = std::tuple_size_v<tr_sha1_digest_t>;
    auto const expected_len = uint64_t{ piece_count } * HashLen;
    auto const pieces = span->pieces.value_or(std::string_view{});
    if (tr_sha1::digest(benc.substr(span->begin, span->end - span->begin)) != info_hash || std::size(pieces) != expected_len) {
        if (error != nullptr) {
            error->set(EINVAL, "torrent file has changed");
        }
        return {};
    }

    return pieces;
}
} // namespace

bool tr_torrent_metainfo::parse_benc(std::string_view const benc, tr_error* error, bool const include_piece_hashes)
{
    // Reset the object to avoid accidentally failing checks
    // because of the old data
    *this = tr_torrent_metainfo{};

    auto stack = tr::benc::ParserStack<MaxBencDepth>{};
    auto handler = MetainfoHandler{ *this, include_piece_hashes };

    auto local_error = tr_error{};
    if (error == nullptr) {
        error = &local_error;
    }

    auto const ok = tr::benc::parse(benc, stack, handler, nullptr, error);

    // a handler that rejects the input doesn't always say why
    if (!ok && !*error) {
        error->set(EINVAL, "invalid metainfo");
    }

    if (*error) {
        tr_logAddError(fmt::format("{} ({})", error->message(), error->code()));
    }

    if (!ok) {
        *this = tr_torrent_metainfo{};
        return false;
    }

    if (std::empty(name_)) {
        // TODO from first file
    }

    return true;
}

bool tr_torrent_metainfo::parse_torrent_file(
    std::string_view filename,
    std::vector<char>* contents,
    tr_error* error,
    bool const include_piece_hashes)
{
    auto local_contents = std::vector<char>{};

    if (contents == nullptr) {
        contents = &local_contents;
    }

    return tr_file_read(filename, *contents, error) &&
        parse_benc({ std::data(*contents), std::size(*contents) }, error, include_piece_hashes);
}

void tr_torrent_metainfo::set_file_subpaths(std::span<std::pair<tr_file_index_t, std::string_view> const> const subpaths)
{
    if (std::ranges::all_of(subpaths, [this](auto const& item) { return file_subpath(item.first) == item.second; })) {
        return;
    }

    auto copy = std::make_shared<tr_torrent_files>(*files_);
    for (auto const& [i, subpath] : subpaths) {
        copy->set_path(i, subpath);
    }
    files_ = std::move(copy);
}

bool tr_torrent_metainfo::save_announce_list(std::string_view const benc_filename, tr_error* const error)
{
    auto contents = std::vector<char>{};
    if (!tr_file_read(benc_filename, contents, error)) {
        return false;
    }
    auto const old_benc = std::string_view{ std::data(contents), std::size(contents) };

    // Find the info dict before rewriting, so a file without one stays untouched
    // and the variant pass skips parsing and re-encoding it.
    auto const info = parse_info_dict_span(old_benc, error);
    if (!info) {
        return false;
    }

    auto const info_dict = old_benc.substr(info->begin, info->end - info->begin);
    if (std::size(info_dict) != info_dict_size_ || tr_sha1::digest(info_dict) != info_hash_) {
        if (error != nullptr) {
            error->set(EINVAL, "torrent file has changed");
        }
        return false;
    }

    static auto constexpr EmptyDict = "de"sv;
    auto stub = std::string{};
    stub.reserve(std::size(old_benc) - std::size(info_dict) + std::size(EmptyDict));
    stub.append(old_benc.substr(0U, info->begin));
    stub.append(EmptyDict);
    stub.append(old_benc.substr(info->end));

    auto serde = tr_variant_serde::benc();
    auto top = serde.inplace().parse(stub);
    auto* const map = top ? top->get_if<tr_variant::Map>() : nullptr;
    if (map == nullptr) {
        if (error != nullptr) {
            *error = top ? tr_error{ EINVAL, "invalid metainfo" } : std::move(serde.error_);
        }

        return false;
    }

    map->erase(TR_KEY_info);
    announce_list().add_to_map(*map);

    // The info dict keeps its own bytes, which the info hash covers.
    auto const [benc, offset] = make_benc(std::move(*map), info_dict);
    if (!save_file(benc_filename, benc, error)) {
        return false;
    }

    info_dict_offset_ = offset;
    return true;
}

std::pair<std::string, uint64_t> tr_torrent_metainfo::make_benc(tr_variant::Map top, std::string_view const info_dict)
{
    static auto constexpr InfoKey = "info"sv;
    static auto constexpr BencodedInfoKey = "4:info"sv;

    // The encoder writes keys in order, so the info dict goes between these two.
    auto before = tr_variant::Map{};
    auto after = tr_variant::Map{};
    for (auto& [key, val] : top) {
        auto const key_sv = tr_quark_get_string_view(key);
        TR_ASSERT(key_sv != InfoKey);
        (key_sv < InfoKey ? before : after).try_emplace(key, std::move(val));
    }

    auto const serde = tr_variant_serde::benc();
    auto const head = serde.to_string(tr_variant{ std::move(before) });
    auto const tail = serde.to_string(tr_variant{ std::move(after) });

    auto benc = std::string{};
    benc.reserve(std::size(head) + std::size(BencodedInfoKey) + std::size(info_dict) + std::size(tail));
    benc.append(head, 0U, std::size(head) - 1U); // all but the closing 'e'
    benc.append(BencodedInfoKey);
    auto const offset = uint64_t{ std::size(benc) };
    benc.append(info_dict);
    benc.append(tail, 1U); // all but the opening 'd'
    return { std::move(benc), offset };
}

std::optional<tr_sha1_digest_t> tr_torrent_metainfo::read_piece_hash(
    std::string_view const benc_filename,
    tr_sha1_digest_t const& info_hash,
    tr_piece_index_t const piece_count,
    uint64_t const piece_hashes_offset,
    tr_piece_index_t const piece,
    tr_error* const error)
{
    TR_ASSERT(piece < piece_count);

    static auto constexpr HashLen = std::tuple_size_v<tr_sha1_digest_t>;
    auto hash = tr_sha1_digest_t{};

    {
        auto const lock = std::shared_lock{ torrent_file_mutex(benc_filename) };
        auto const fd = tr_sys_file_open(benc_filename, TR_SYS_FILE_READ, 0, error);
        if (fd == TR_BAD_SYS_FILE) {
            return {};
        }

        // The 'pieces' key and the length of its hashes come just before them,
        // which shows that the file still has its hashes at this offset.
        auto expected_buf = std::array<char, 32>{};
        auto const expected_end = fmt::format_to_n(
            std::data(expected_buf),
            std::size(expected_buf),
            "6:pieces{:d}:",
            uint64_t{ piece_count } * HashLen);
        TR_ASSERT(expected_end.size <= std::size(expected_buf));
        auto const expected_prefix = std::string_view{ std::data(expected_buf), expected_end.size };
        auto const prefix_len = std::size(expected_prefix);

        auto prefix_buf = std::array<char, 32>{};
        auto n_read = uint64_t{};
        auto const ok = piece_hashes_offset >= prefix_len &&
            tr_sys_file_read_at(fd, std::data(prefix_buf), prefix_len, piece_hashes_offset - prefix_len, &n_read) &&
            n_read == prefix_len && std::string_view{ std::data(prefix_buf), prefix_len } == expected_prefix &&
            tr_sys_file_read_at(fd, std::data(hash), HashLen, piece_hashes_offset + (uint64_t{ piece } * HashLen), &n_read) &&
            n_read == HashLen;
        tr_sys_file_close(fd);

        if (ok) {
            return hash;
        }
    }

    // A readable file that lacks the hashes at the cached offset may still
    // have them elsewhere: a tracker edit moves them or shortens the file
    // past the old offset, and a read set up before the edit looks where they were.
    auto contents = std::vector<char>{};
    if (auto const pieces = read_pieces_bytes(benc_filename, info_hash, piece_count, contents, error); pieces) {
        std::copy_n(std::data(*pieces) + (uint64_t{ piece } * HashLen), HashLen, reinterpret_cast<char*>(std::data(hash)));
        return hash;
    }

    return {};
}

std::shared_ptr<std::vector<tr_sha1_digest_t> const> tr_torrent_metainfo::read_piece_hashes(
    std::string_view const benc_filename,
    tr_sha1_digest_t const& info_hash,
    tr_piece_index_t const piece_count,
    tr_error* const error)
{
    auto contents = std::vector<char>{};
    auto const pieces = read_pieces_bytes(benc_filename, info_hash, piece_count, contents, error);
    if (!pieces) {
        return {};
    }

    return copy_piece_hashes(std::data(*pieces), piece_count);
}

bool tr_torrent_metainfo::read_file_bytes(
    std::string_view const benc_filename,
    uint64_t const offset,
    std::span<std::byte> const setme,
    tr_error* const error)
{
    auto const lock = std::shared_lock{ torrent_file_mutex(benc_filename) };
    auto const fd = tr_sys_file_open(benc_filename, TR_SYS_FILE_READ, 0, error);
    if (fd == TR_BAD_SYS_FILE) {
        return false;
    }

    auto n_read = uint64_t{};
    auto const ok = tr_sys_file_read_at(fd, std::data(setme), std::size(setme), offset, &n_read, error);
    tr_sys_file_close(fd);
    if (ok && n_read != std::size(setme)) {
        if (error != nullptr) {
            error->set(EINVAL, "file is too short");
        }

        return false;
    }

    return ok;
}

std::shared_ptr<std::vector<tr_sha1_digest_t> const> tr_torrent_metainfo::piece_hashes_in(std::string_view const benc) const
{
    auto const n_pieces = size_t{ piece_count() };
    TR_ASSERT(piece_hashes_offset() + (n_pieces * sizeof(tr_sha1_digest_t)) <= std::size(benc));
    return copy_piece_hashes(std::data(benc) + piece_hashes_offset(), n_pieces);
}

namespace
{
[[nodiscard]] tr_pathbuf make_hash_filename(
    std::string_view const dirname,
    std::string_view const info_hash_string,
    std::string_view const suffix)
{
    // `[${dirname}/]${info_hash}${suffix}`
    return std::empty(dirname) ? tr_pathbuf{ info_hash_string, suffix } : tr_pathbuf{ dirname, '/', info_hash_string, suffix };
}

void append_legacy_basename(
    tr_pathbuf& filename,
    std::string_view const name,
    std::string_view const info_hash_string,
    std::string_view const suffix)
{
    // 3.00 named these with the name's path separators replaced by '_'
    auto const name_offset = std::size(filename);
    filename.append(name);
    std::replace(std::begin(filename) + name_offset, std::end(filename), '/', '_');
#ifdef _WIN32
    std::replace(std::begin(filename) + name_offset, std::end(filename), '\\', '_');
#endif
    filename.append('.', info_hash_string.substr(0, 16), suffix);
}

[[nodiscard]] tr_pathbuf make_legacy_filename(
    std::string_view const dirname,
    std::string_view const name,
    std::string_view const info_hash_string,
    std::string_view const suffix)
{
    // `[${dirname}/]${name}.${info_hash}${suffix}`
    auto filename = std::empty(dirname) ? tr_pathbuf{} : tr_pathbuf{ dirname, '/' };
    append_legacy_basename(filename, name, info_hash_string, suffix);
    return filename;
}

// Kept out-of-line so migrate_file()'s common no-op path uses one tr_pathbuf stack slot.
#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
[[gnu::noinline]]
#endif
bool migrate_existing_legacy_file(
    std::string_view const old_filename,
    std::string_view const dirname,
    std::string_view const name,
    std::string_view const info_hash_string,
    std::string_view const suffix)
{
    auto const new_filename = make_hash_filename(dirname, info_hash_string, suffix);
    auto const lock = std::unique_lock{ torrent_file_mutex(new_filename) };
    if (tr_sys_path_exists(new_filename)) {
        tr_sys_path_remove(old_filename);
        return false;
    }

    if (auto error = tr_error{}; !tr_sys_path_rename(old_filename, new_filename, &error)) {
        tr_logAddError(
            fmt::format(
                "Couldn't migrate '{old_path}' to '{path}': {error} ({error_code})",
                fmt::arg("old_path", old_filename),
                fmt::arg("path", new_filename),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())),
            name);
        return false;
    }

    tr_logAddDebug(
        fmt::format("Migrated '{old_path}' to '{path}'", fmt::arg("old_path", old_filename), fmt::arg("path", new_filename)),
        name);
    return true;
}
} // namespace

std::string tr_torrent_metainfo::make_filename(std::string_view const dirname, std::string_view const suffix) const
{
    return std::string{ make_hash_filename(dirname, info_hash_string(), suffix).sv() };
}

std::string tr_torrent_metainfo::make_legacy_filename(std::string_view const dirname, std::string_view const suffix) const
{
    return std::string{ ::make_legacy_filename(dirname, name(), info_hash_string(), suffix).sv() };
}

bool tr_torrent_metainfo::save_file(std::string_view const benc_filename, std::string_view const benc, tr_error* const error)
{
    auto const lock = std::unique_lock{ torrent_file_mutex(benc_filename) };
    return tr_file_save(benc_filename, benc, error);
}

bool tr_torrent_metainfo::copy_file(
    std::string_view const src_filename,
    std::string_view const benc_filename,
    tr_error* const error)
{
    auto const lock = std::unique_lock{ torrent_file_mutex(benc_filename) };
    return tr_file_copy_atomic(src_filename, benc_filename, error);
}

bool tr_torrent_metainfo::migrate_file(
    std::string_view const dirname,
    std::string_view const name,
    std::string_view const info_hash_string,
    std::string_view const suffix)
{
    auto const old_filename = make_legacy_filename(dirname, name, info_hash_string, suffix);
    if (!tr_sys_path_exists(old_filename)) {
        return false;
    }

    return migrate_existing_legacy_file(old_filename, dirname, name, info_hash_string, suffix);
}

void tr_torrent_metainfo::remove_file(
    std::string_view const dirname,
    std::string_view const name,
    std::string_view const info_hash_string,
    std::string_view const suffix)
{
    auto filename = std::empty(dirname) ? tr_pathbuf{} : tr_pathbuf{ dirname, '/' };
    auto const dir_len = std::size(filename);

    filename.append(info_hash_string, suffix);
    auto const lock = std::unique_lock{ torrent_file_mutex(filename) };
    tr_sys_path_remove(filename, nullptr);

    filename.resize(dir_len);
    append_legacy_basename(filename, name, info_hash_string, suffix);
    tr_sys_path_remove(filename, nullptr);
}
