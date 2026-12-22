// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm> // std::min(), std::ranges::any_of()
#include <array>
#include <bit> // std::popcount()
#include <cstddef> // size_t
#include <cstdint>
#include <ctime> // time_t
#include <iterator> // std::size()
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "libtransmission/digest.h" // tr_sha1_digest_t, tr_sha1_string
#include "libtransmission/quark.h"
#include "libtransmission/serializer.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/types.h"
#include "libtransmission/values.h"
#include "libtransmission/variant.h"

#include "libtransmission-app/converters.h"

namespace tr::app
{

using tr::serializer::Field;

class Prefs;

// One entry of a torrent's `files` and `file_stats` lists.
struct TorrentFile {
    std::string name;
    uint64_t size = 0; // TR_KEY_length
    uint64_t have = 0; // TR_KEY_bytes_completed
    tr_file_index_t index = 0; // position in the torrent's file list; set by Torrent, not by the session
    tr_priority_t priority = TR_PRI_NORMAL;
    bool wanted = true;

    static constexpr auto Fields = std::make_tuple(
        Field<&TorrentFile::have>{ TR_KEY_bytes_completed },
        Field<&TorrentFile::name>{ TR_KEY_name },
        Field<&TorrentFile::priority>{ TR_KEY_priority },
        Field<&TorrentFile::size>{ TR_KEY_length },
        Field<&TorrentFile::wanted>{ TR_KEY_wanted });
};

// One entry of a torrent's `peers` or `known_peers` list.
// An entry for a peer that is not connected has only the keys about the peer itself.
struct Peer {
    std::string address;
    tr::shared_string client_name; // pooled: many peers run the same client
    tr::shared_string from_first; // who first told the session about the peer, e.g. "dht"
    std::string flags; // TR_KEY_flag_str
    tr::Values::Speed rate_to_client;
    tr::Values::Speed rate_to_peer;
    std::optional<uint64_t> have_total; // nullopt from older daemons
    double progress = 0.0; // see `Torrent::peer_progress()`
    size_t active_reqs_to_client = 0;
    size_t active_reqs_to_peer = 0;
    time_t connection_changed_time = 0;
    time_t next_attempt_time = 0;
    uint16_t port = 0;
    std::optional<bool> is_connectable; // nullopt until the session knows
    std::optional<bool> is_seed; // nullopt until the session knows
    std::optional<bool> is_upload_only; // nullopt until the session knows
    uint16_t fruitless_count = 0; // connections in a row that exchanged no piece data
    bool is_banned = false;
    bool is_blocklisted = false;
    bool is_connected = true; // sessions that omit this key list only connected peers
    bool is_connecting = false;
    bool is_encrypted = false;
    bool is_inactive = false;

    // exact: any change of `progress` is a change; defaulted, so a new member can't be left out
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
#endif
    [[nodiscard]] bool operator==(Peer const&) const = default;
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

    static constexpr auto Fields = std::make_tuple(
        Field<&Peer::active_reqs_to_client>{ TR_KEY_active_reqs_to_client },
        Field<&Peer::active_reqs_to_peer>{ TR_KEY_active_reqs_to_peer },
        Field<&Peer::address>{ TR_KEY_address },
        Field<&Peer::client_name>{ TR_KEY_client_name },
        Field<&Peer::connection_changed_time>{ TR_KEY_connection_changed_time },
        Field<&Peer::flags>{ TR_KEY_flag_str },
        Field<&Peer::from_first>{ TR_KEY_from_first },
        Field<&Peer::fruitless_count>{ TR_KEY_fruitless_count },
        Field<&Peer::have_total>{ TR_KEY_have_total },
        Field<&Peer::is_banned>{ TR_KEY_is_banned },
        Field<&Peer::is_blocklisted>{ TR_KEY_is_blocklisted },
        Field<&Peer::is_connectable>{ TR_KEY_is_connectable },
        Field<&Peer::is_connected>{ TR_KEY_is_connected },
        Field<&Peer::is_connecting>{ TR_KEY_is_connecting },
        Field<&Peer::is_encrypted>{ TR_KEY_is_encrypted },
        Field<&Peer::is_inactive>{ TR_KEY_is_inactive },
        Field<&Peer::is_seed>{ TR_KEY_is_seed },
        Field<&Peer::is_upload_only>{ TR_KEY_is_upload_only },
        Field<&Peer::next_attempt_time>{ TR_KEY_next_attempt_time },
        Field<&Peer::port>{ TR_KEY_port },
        Field<&Peer::progress>{ TR_KEY_progress },
        Field<&Peer::rate_to_client>{ TR_KEY_rate_to_client },
        Field<&Peer::rate_to_peer>{ TR_KEY_rate_to_peer });
};

// One entry of a torrent's `trackers` list: its own announce list.
struct Tracker {
    // pooled: many torrents share a tracker
    tr::shared_string announce;
    tr::shared_string sitename; // empty from sessions older than 4.0; `Torrent::sitenames()` derives it

    static constexpr auto Fields = std::make_tuple(
        Field<&Tracker::announce>{ TR_KEY_announce },
        Field<&Tracker::sitename>{ TR_KEY_sitename });
};

// One entry of a torrent's `tracker_stats` list: the trackers it announces to,
// which for a public torrent include the session's `default_trackers`.
struct TrackerStat {
    // pooled: many torrents share a tracker
    tr::shared_string announce;
    tr::shared_string host; // "host:port"
    tr::shared_string last_announce_result;
    tr::shared_string last_scrape_result;
    tr::shared_string sitename;
    time_t last_announce_start_time = 0;
    time_t last_announce_time = 0;
    time_t last_scrape_start_time = 0;
    time_t last_scrape_time = 0;
    time_t next_announce_time = 0;
    time_t next_scrape_time = 0;
    int64_t last_announce_peer_count = 0;
    int64_t leecher_count = -1; // -1 if unknown
    int64_t seeder_count = -1; // -1 if unknown
    uint32_t id = 0;
    uint32_t tier = 0;
    tr_tracker_state announce_state = TR_TRACKER_INACTIVE;
    tr_tracker_state scrape_state = TR_TRACKER_INACTIVE;
    bool has_announced = false;
    bool has_scraped = false;
    bool is_backup = false;
    bool last_announce_succeeded = false;
    bool last_announce_timed_out = false;
    bool last_scrape_succeeded = false;
    bool sitename_is_derived = false; // from `announce`; set by Torrent, not by the session

    static constexpr auto Fields = std::make_tuple(
        Field<&TrackerStat::announce>{ TR_KEY_announce },
        Field<&TrackerStat::announce_state>{ TR_KEY_announce_state },
        Field<&TrackerStat::has_announced>{ TR_KEY_has_announced },
        Field<&TrackerStat::has_scraped>{ TR_KEY_has_scraped },
        Field<&TrackerStat::host>{ TR_KEY_host },
        Field<&TrackerStat::id>{ TR_KEY_id },
        Field<&TrackerStat::is_backup>{ TR_KEY_is_backup },
        Field<&TrackerStat::last_announce_peer_count>{ TR_KEY_last_announce_peer_count },
        Field<&TrackerStat::last_announce_result>{ TR_KEY_last_announce_result },
        Field<&TrackerStat::last_announce_start_time>{ TR_KEY_last_announce_start_time },
        Field<&TrackerStat::last_announce_succeeded>{ TR_KEY_last_announce_succeeded },
        Field<&TrackerStat::last_announce_time>{ TR_KEY_last_announce_time },
        Field<&TrackerStat::last_announce_timed_out>{ TR_KEY_last_announce_timed_out },
        Field<&TrackerStat::last_scrape_result>{ TR_KEY_last_scrape_result },
        Field<&TrackerStat::last_scrape_start_time>{ TR_KEY_last_scrape_start_time },
        Field<&TrackerStat::last_scrape_succeeded>{ TR_KEY_last_scrape_succeeded },
        Field<&TrackerStat::last_scrape_time>{ TR_KEY_last_scrape_time },
        Field<&TrackerStat::leecher_count>{ TR_KEY_leecher_count },
        Field<&TrackerStat::next_announce_time>{ TR_KEY_next_announce_time },
        Field<&TrackerStat::next_scrape_time>{ TR_KEY_next_scrape_time },
        Field<&TrackerStat::scrape_state>{ TR_KEY_scrape_state },
        Field<&TrackerStat::seeder_count>{ TR_KEY_seeder_count },
        Field<&TrackerStat::sitename>{ TR_KEY_sitename },
        Field<&TrackerStat::tier>{ TR_KEY_tier });
};

// One entry of a torrent's `webseeds_ex` list.
struct Webseed {
    std::string url;
    tr::Values::Speed download_speed; // TR_KEY_download_bytes_per_second
    bool is_downloading = false;

    static constexpr auto Fields = std::make_tuple(
        Field<&Webseed::download_speed>{ TR_KEY_download_bytes_per_second },
        Field<&Webseed::is_downloading>{ TR_KEY_is_downloading },
        Field<&Webseed::url>{ TR_KEY_url });
};

class Torrent;

// A set of a `Torrent`'s fields, one bit per member: the fields an update
// changed, or a mask of the fields that a derived value or a view reads.
// `Torrent::fields()` builds one from `torrent_get` keys. Usable in constant
// expressions, so a view can keep its field-to-widget table `constexpr`.
class TorrentFieldSet
{
public:
    constexpr TorrentFieldSet() noexcept = default;

    [[nodiscard]] constexpr bool any() const noexcept
    {
        return bits_ != 0U;
    }

    [[nodiscard]] constexpr bool none() const noexcept
    {
        return !any();
    }

    [[nodiscard]] constexpr size_t count() const noexcept
    {
        return static_cast<size_t>(std::popcount(bits_));
    }

    constexpr TorrentFieldSet& operator|=(TorrentFieldSet const& that) noexcept
    {
        bits_ |= that.bits_;
        return *this;
    }

    constexpr TorrentFieldSet& operator&=(TorrentFieldSet const& that) noexcept
    {
        bits_ &= that.bits_;
        return *this;
    }

    [[nodiscard]] friend constexpr TorrentFieldSet operator|(TorrentFieldSet lhs, TorrentFieldSet const& rhs) noexcept
    {
        return lhs |= rhs;
    }

    [[nodiscard]] friend constexpr TorrentFieldSet operator&(TorrentFieldSet lhs, TorrentFieldSet const& rhs) noexcept
    {
        return lhs &= rhs;
    }

    [[nodiscard]] constexpr bool operator==(TorrentFieldSet const& that) const noexcept = default;

private:
    friend class Torrent;

    // past 64 members, `Torrent::all_fields()` is no constant expression
    constexpr void set(size_t const bit) noexcept
    {
        bits_ |= uint64_t{ 1U } << bit;
    }

    uint64_t bits_ = 0U;
};

// A client-side copy of one torrent's `torrent_get` fields.
// A field keeps its value until a row carries its key.
class Torrent
{
    // one bit per member, in `Fields` order; defined first for its deduced return type
    [[nodiscard]] static consteval auto member_bits() noexcept
    {
        using Entries = std::remove_cvref_t<decltype(Fields)>;
        constexpr auto N = std::tuple_size_v<Entries>;

        // a `Field`'s type names its member, so the entries of one member share a type; they are adjacent
        auto bits = std::array<size_t, N>{};
        [&bits]<size_t... I>(std::index_sequence<I...> /*indices*/) {
            ((bits[I + 1U] = bits[I] +
                  (std::is_same_v<std::tuple_element_t<I, Entries>, std::tuple_element_t<I + 1U, Entries>> ? 0U : 1U)),
             ...);
        }(std::make_index_sequence<N - 1U>{});
        return bits;
    }

public:
    using Percent = tr::Values::Percent;
    using Ratio = tr::Values::Ratio;
    using Speed = tr::Values::Speed;
    using Storage = tr::Values::Storage;

    // `prefs` supplies the session-wide seed ratio limit for `effective_seed_ratio()`
    Torrent(Prefs const& prefs, tr_torrent_id_t id) noexcept;

    // object format; ignores untracked keys and values of the wrong type
    TorrentFieldSet update(tr_variant::Map const& row);

    // table format: `keys` is the response's first row
    TorrentFieldSet update(std::span<tr_quark const> keys, std::span<tr_variant const> values);

    // keys that feed one member share its bit, e.g. `files` and `file_stats`
    template<tr_quark... Keys>
    [[nodiscard]] static consteval TorrentFieldSet fields() noexcept
    {
        static_assert((tr::serializer::has_key<Torrent>(Keys) && ...), "a key has no entry in Torrent::Fields");

        constexpr auto Bits = member_bits();
        constexpr auto EntryKeys = std::apply([](auto const&... entry) { return std::array{ entry.key... }; }, Fields);

        auto mask = TorrentFieldSet{};
        for (size_t i = 0; i < std::size(EntryKeys); ++i) {
            if (((EntryKeys[i] == Keys) || ...)) {
                mask.set(Bits[i]);
            }
        }
        return mask;
    }

    [[nodiscard]] static consteval TorrentFieldSet all_fields() noexcept
    {
        auto mask = TorrentFieldSet{};
        for (auto const bit : member_bits()) {
            mask.set(bit);
        }
        return mask;
    }

    [[nodiscard]] constexpr auto id() const noexcept
    {
        return id_;
    }

    [[nodiscard]] constexpr auto const& hash() const noexcept
    {
        return hash_;
    }

    [[nodiscard]] constexpr auto hash_string() const noexcept
    {
        return tr_sha1_string{ hash_ };
    }

    [[nodiscard]] constexpr auto const& name() const noexcept
    {
        return name_;
    }

    // false until a row carries `name`; the session names a magnet by its `dn` or info hash
    [[nodiscard]] constexpr bool has_name() const noexcept
    {
        return !std::empty(name_);
    }

    [[nodiscard]] constexpr auto const& comment() const noexcept
    {
        return comment_;
    }

    [[nodiscard]] constexpr auto const& creator() const noexcept
    {
        return creator_;
    }

    [[nodiscard]] constexpr auto date_created() const noexcept
    {
        return date_created_;
    }

    [[nodiscard]] constexpr auto const& download_dir() const noexcept
    {
        return download_dir_;
    }

    // where the files are now, e.g. the incomplete dir while downloading; `download_dir()` until a
    // row carries `current_dir`, which sessions before 4.2 never send
    [[nodiscard]] auto const& current_dir() const noexcept
    {
        return std::empty(current_dir_) ? download_dir_ : current_dir_;
    }

    [[nodiscard]] constexpr auto const& labels() const noexcept
    {
        return labels_;
    }

    [[nodiscard]] constexpr auto const& primary_mime_type() const noexcept
    {
        return primary_mime_type_;
    }

    // sessions older than 4.2 don't send `is_folder`, and several files make one
    [[nodiscard]] constexpr bool is_folder() const noexcept
    {
        return is_folder_ || file_count_ > 1U;
    }

    [[nodiscard]] constexpr bool is_private() const noexcept
    {
        return is_private_;
    }

    [[nodiscard]] constexpr auto const& files() const noexcept
    {
        return files_;
    }

    // empty until a `files` row names them: a `file_stats` row can size the list first
    [[nodiscard]] constexpr std::span<TorrentFile const> named_files() const noexcept
    {
        return files_named_ ? std::span{ files_ } : std::span<TorrentFile const>{};
    }

    [[nodiscard]] constexpr auto file_count() const noexcept
    {
        return file_count_;
    }

    [[nodiscard]] constexpr auto piece_count() const noexcept
    {
        return piece_count_;
    }

    [[nodiscard]] constexpr auto piece_size() const noexcept
    {
        return piece_size_;
    }

    [[nodiscard]] constexpr auto total_size() const noexcept
    {
        return total_size_;
    }

    [[nodiscard]] constexpr auto size_when_done() const noexcept
    {
        return size_when_done_;
    }

    [[nodiscard]] constexpr auto left_until_done() const noexcept
    {
        return left_until_done_;
    }

    [[nodiscard]] constexpr auto have_unchecked() const noexcept
    {
        return have_unchecked_;
    }

    [[nodiscard]] constexpr auto have_total() const noexcept
    {
        return have_valid_ + have_unchecked_;
    }

    // true iff every piece is present, not just the wanted ones
    [[nodiscard]] constexpr bool is_seed() const noexcept
    {
        return have_valid_ >= total_size_;
    }

    [[nodiscard]] constexpr auto desired_available() const noexcept
    {
        return desired_available_;
    }

    [[nodiscard]] constexpr auto downloaded_ever() const noexcept
    {
        return downloaded_ever_;
    }

    [[nodiscard]] constexpr auto uploaded_ever() const noexcept
    {
        return uploaded_ever_;
    }

    [[nodiscard]] constexpr auto corrupt_ever() const noexcept
    {
        return corrupt_ever_;
    }

    [[nodiscard]] static consteval TorrentFieldSet metadata_percent_complete_fields() noexcept
    {
        return fields<TR_KEY_metadata_have, TR_KEY_metadata_percent_complete, TR_KEY_metadata_size>();
    }

    // `Percent{}` until a peer reports the metadata's size
    [[nodiscard]] Percent metadata_percent_complete() const noexcept;

    [[nodiscard]] bool has_metadata() const noexcept
    {
        return metadata_percent_complete().is_complete();
    }

    [[nodiscard]] static consteval TorrentFieldSet is_done_fields() noexcept
    {
        return metadata_percent_complete_fields() | fields<TR_KEY_left_until_done>();
    }

    // has everything it wants; false until the metadata says what that is
    [[nodiscard]] bool is_done() const noexcept
    {
        return has_metadata() && left_until_done_.is_zero();
    }

    // a torrent without metadata has no data to verify
    [[nodiscard]] bool can_verify() const noexcept
    {
        return has_metadata();
    }

    // The percents built from byte counts are `Percent{}` until the torrent has metadata.

    [[nodiscard]] static consteval TorrentFieldSet percent_complete_fields() noexcept
    {
        return metadata_percent_complete_fields() | fields<TR_KEY_have_unchecked, TR_KEY_have_valid, TR_KEY_total_size>();
    }

    [[nodiscard]] Percent percent_complete() const noexcept;

    [[nodiscard]] static consteval TorrentFieldSet percent_done_fields() noexcept
    {
        return metadata_percent_complete_fields() | fields<TR_KEY_left_until_done, TR_KEY_size_when_done>();
    }

    [[nodiscard]] Percent percent_done() const noexcept;

    [[nodiscard]] static consteval TorrentFieldSet recheck_progress_fields() noexcept
    {
        return metadata_percent_complete_fields() | fields<TR_KEY_checked_bytes, TR_KEY_recheck_progress, TR_KEY_total_size>();
    }

    [[nodiscard]] Percent recheck_progress() const noexcept;

    [[nodiscard]] Percent peer_progress(Peer const& peer) const noexcept;

    // the daemon's own: 2.x and 3.x divide by bytes downloaded, later ones by `size_when_done`
    [[nodiscard]] Ratio upload_ratio() const noexcept
    {
        return Ratio::from_double(upload_ratio_);
    }

    [[nodiscard]] constexpr auto activity() const noexcept
    {
        return activity_;
    }

    [[nodiscard]] constexpr bool is_paused() const noexcept
    {
        return activity_ == TR_STATUS_STOPPED;
    }

    [[nodiscard]] constexpr bool is_waiting_to_verify() const noexcept
    {
        return activity_ == TR_STATUS_CHECK_WAIT;
    }

    [[nodiscard]] constexpr bool is_verifying() const noexcept
    {
        return activity_ == TR_STATUS_CHECK;
    }

    [[nodiscard]] constexpr bool is_waiting_to_download() const noexcept
    {
        return activity_ == TR_STATUS_DOWNLOAD_WAIT;
    }

    [[nodiscard]] constexpr bool is_downloading() const noexcept
    {
        return activity_ == TR_STATUS_DOWNLOAD;
    }

    [[nodiscard]] constexpr bool is_waiting_to_seed() const noexcept
    {
        return activity_ == TR_STATUS_SEED_WAIT;
    }

    [[nodiscard]] constexpr bool is_seeding() const noexcept
    {
        return activity_ == TR_STATUS_SEED;
    }

    [[nodiscard]] constexpr bool is_queued() const noexcept
    {
        return is_waiting_to_download() || is_waiting_to_seed();
    }

    [[nodiscard]] constexpr bool is_ready_to_transfer() const noexcept
    {
        return is_downloading() || is_seeding();
    }

    // true once the torrent has met its seed ratio or idle limit
    [[nodiscard]] constexpr bool is_finished() const noexcept
    {
        return is_finished_;
    }

    [[nodiscard]] constexpr bool is_stalled() const noexcept
    {
        return is_stalled_;
    }

    // can be a kind that `tr_stat::Error` doesn't name, from a newer session
    [[nodiscard]] constexpr auto error_code() const noexcept
    {
        return error_code_;
    }

    [[nodiscard]] constexpr bool has_error() const noexcept
    {
        return error_code_ != tr_stat::Error::Ok;
    }

    [[nodiscard]] constexpr auto const& error_string() const noexcept
    {
        return error_string_;
    }

    // seconds remaining; nullopt for every ETA without a duration, e.g. `TR_ETA_NOT_AVAIL` or `TR_ETA_UNKNOWN`
    [[nodiscard]] constexpr std::optional<time_t> eta() const noexcept
    {
        return eta_ >= 0 ? std::optional{ eta_ } : std::nullopt;
    }

    [[nodiscard]] constexpr auto queue_position() const noexcept
    {
        return queue_position_;
    }

    [[nodiscard]] constexpr auto bandwidth_priority() const noexcept
    {
        return bandwidth_priority_;
    }

    [[nodiscard]] constexpr auto activity_date() const noexcept
    {
        return activity_date_;
    }

    [[nodiscard]] constexpr auto added_date() const noexcept
    {
        return added_date_;
    }

    [[nodiscard]] constexpr auto start_date() const noexcept
    {
        return start_date_;
    }

    // every peer the session knows of, connected or not, as of the last poll that asked for them
    [[nodiscard]] constexpr auto const& known_peers() const noexcept
    {
        return known_peers_;
    }

    // frees their memory, which `clear()` would keep
    void release_known_peers() noexcept
    {
        known_peers_ = std::vector<Peer>{};
    }

    [[nodiscard]] constexpr auto const& peers() const noexcept
    {
        return peers_;
    }

    [[nodiscard]] constexpr auto peers_connected() const noexcept
    {
        return peers_connected_;
    }

    [[nodiscard]] constexpr auto peers_getting_from_us() const noexcept
    {
        return peers_getting_from_us_;
    }

    [[nodiscard]] constexpr auto peers_sending_to_us() const noexcept
    {
        return peers_sending_to_us_;
    }

    [[nodiscard]] constexpr auto webseeds_sending_to_us() const noexcept
    {
        return webseeds_sending_to_us_;
    }

    [[nodiscard]] static consteval TorrentFieldSet active_peers_down_fields() noexcept
    {
        return fields<TR_KEY_peers_sending_to_us, TR_KEY_webseeds_sending_to_us>();
    }

    // peers and webseeds we're downloading from
    [[nodiscard]] constexpr unsigned active_peers_down() const noexcept
    {
        return peers_sending_to_us_ + webseeds_sending_to_us_;
    }

    [[nodiscard]] static consteval TorrentFieldSet active_peer_count_fields() noexcept
    {
        return active_peers_down_fields() | fields<TR_KEY_peers_getting_from_us>();
    }

    [[nodiscard]] constexpr unsigned active_peer_count() const noexcept
    {
        return active_peers_down() + peers_getting_from_us_;
    }

    [[nodiscard]] static consteval TorrentFieldSet shows_speed_fields() noexcept
    {
        return metadata_percent_complete_fields() | active_peer_count_fields();
    }

    [[nodiscard]] bool shows_speed_down() const noexcept
    {
        return active_peers_down() != 0U && has_metadata();
    }

    [[nodiscard]] bool shows_speed_up() const noexcept
    {
        return active_peer_count() != 0U && has_metadata();
    }

    [[nodiscard]] constexpr auto peer_limit() const noexcept
    {
        return peer_limit_;
    }

    [[nodiscard]] constexpr auto const& webseeds() const noexcept
    {
        return webseeds_;
    }

    [[nodiscard]] constexpr auto const& trackers() const noexcept
    {
        return trackers_;
    }

    [[nodiscard]] constexpr auto const& tracker_stats() const noexcept
    {
        return tracker_stats_;
    }

    // the announce list in `tracker_list` format: one URL per line, tiers separated by blank lines
    [[nodiscard]] tr::shared_string tracker_list() const noexcept
    {
        return tracker_list_.value_or(tr::shared_string{});
    }

    // false until a row carries `tracker_list`, which sessions older than 4.0 never send
    [[nodiscard]] constexpr bool has_tracker_list() const noexcept
    {
        return tracker_list_.has_value();
    }

    // the distinct sitenames of `trackers()`, sorted
    [[nodiscard]] constexpr auto const& sitenames() const noexcept
    {
        return sitenames_;
    }

    [[nodiscard]] bool includes_tracker(std::string_view sitename) const noexcept;

    [[nodiscard]] constexpr auto download_speed() const noexcept
    {
        return download_speed_;
    }

    [[nodiscard]] constexpr auto upload_speed() const noexcept
    {
        return upload_speed_;
    }

    [[nodiscard]] constexpr auto download_limit() const noexcept
    {
        return Speed{ download_limit_kbyps_, Speed::Units::KByps };
    }

    [[nodiscard]] constexpr auto upload_limit() const noexcept
    {
        return Speed{ upload_limit_kbyps_, Speed::Units::KByps };
    }

    [[nodiscard]] constexpr bool download_limited() const noexcept
    {
        return download_limited_;
    }

    [[nodiscard]] constexpr bool upload_limited() const noexcept
    {
        return upload_limited_;
    }

    [[nodiscard]] constexpr bool honors_session_limits() const noexcept
    {
        return honors_session_limits_;
    }

    [[nodiscard]] constexpr auto seed_idle_mode() const noexcept
    {
        return seed_idle_mode_;
    }

    // minutes; applies when `seed_idle_mode()` is TR_IDLELIMIT_SINGLE
    [[nodiscard]] constexpr auto seed_idle_limit() const noexcept
    {
        return seed_idle_limit_;
    }

    [[nodiscard]] constexpr auto seed_ratio_mode() const noexcept
    {
        return seed_ratio_mode_;
    }

    // the torrent's own limit; applies when `seed_ratio_mode()` is TR_RATIOLIMIT_SINGLE
    [[nodiscard]] constexpr auto seed_ratio_limit() const noexcept
    {
        return seed_ratio_limit_;
    }

    // `TorrentList` reports a change to one as a change to `effective_seed_ratio_fields()`
    static constexpr auto SeedRatioPrefKeys = std::array{ TR_KEY_seed_ratio_limited, TR_KEY_seed_ratio_limit };

    [[nodiscard]] static consteval TorrentFieldSet effective_seed_ratio_fields() noexcept
    {
        return fields<TR_KEY_seed_ratio_mode, TR_KEY_seed_ratio_limit>();
    }

    // The seed ratio that applies to this torrent: its own, the session's, or none.
    [[nodiscard]] std::optional<double> effective_seed_ratio() const noexcept;

    [[nodiscard]] static consteval TorrentFieldSet is_seeding_toward_ratio_fields() noexcept
    {
        return effective_seed_ratio_fields() | fields<TR_KEY_status>();
    }

    [[nodiscard]] bool is_seeding_toward_ratio() const noexcept
    {
        return is_seeding() && effective_seed_ratio().has_value();
    }

    [[nodiscard]] static consteval TorrentFieldSet seed_ratio_percent_done_fields() noexcept
    {
        return effective_seed_ratio_fields() | is_done_fields() | fields<TR_KEY_is_finished, TR_KEY_upload_ratio>();
    }

    // `upload_ratio` over the limit; complete unless done, unfinished, with a nonzero ratio to meet.
    // `torrent_get` doesn't report this, so it's computed here.
    [[nodiscard]] Percent seed_ratio_percent_done() const;

    [[nodiscard]] static consteval TorrentFieldSet activity_percent_done_fields() noexcept
    {
        return is_seeding_toward_ratio_fields() | seed_ratio_percent_done_fields() | percent_done_fields();
    }

    // seed ratio progress while seeding toward one, metadata until a magnet has it, else `percent_done()`
    [[nodiscard]] Percent activity_percent_done() const;

private:
    [[nodiscard]] Percent progress_of(uint64_t have, uint64_t total) const noexcept;

    void set_field(tr_quark key, tr_variant const& value, TorrentFieldSet& changed);
    void finish_update(TorrentFieldSet& changed);

    Prefs const& prefs_;
    tr_torrent_id_t const id_;

    std::vector<Peer> known_peers_;
    std::vector<Peer> peers_;
    std::vector<TorrentFile> files_;
    std::vector<Tracker> trackers_;
    std::vector<TrackerStat> tracker_stats_;
    std::vector<Webseed> webseeds_;

    std::string name_;

    // pooled: many torrents share the same value
    std::vector<tr::shared_string> labels_;
    std::vector<tr::shared_string> sitenames_;
    tr::shared_string comment_;
    tr::shared_string creator_;
    tr::shared_string current_dir_;
    tr::shared_string download_dir_;
    tr::shared_string error_string_;
    tr::shared_string primary_mime_type_;
    std::optional<tr::shared_string> tracker_list_;

    tr_sha1_digest_t hash_ = {};

    Storage corrupt_ever_;
    Storage desired_available_;
    Storage downloaded_ever_;
    Storage have_unchecked_;
    Storage have_valid_;
    Storage left_until_done_;
    Storage size_when_done_;
    Storage total_size_;
    Storage uploaded_ever_;

    Speed download_speed_;
    Speed upload_speed_;

    // `torrent_get` reports the limits in KB/s; the getters build the Speeds
    uint64_t download_limit_kbyps_ = 0;
    uint64_t upload_limit_kbyps_ = 0;

    // 0 also if the session lacks these keys: 3.00 answers an unknown key with 0
    uint64_t checked_bytes_ = 0;
    uint64_t metadata_have_ = 0;
    uint64_t metadata_size_ = 0;

    double metadata_percent_complete_ = 0.0;
    double recheck_progress_ = 0.0;
    double seed_ratio_limit_ = 0.0;
    double upload_ratio_ = 0.0;

    time_t activity_date_ = 0;
    time_t added_date_ = 0;
    time_t date_created_ = 0;
    time_t edit_date_ = 0;
    time_t eta_ = TR_ETA_NOT_AVAIL;
    time_t start_date_ = 0;

    size_t queue_position_ = 0;
    tr_file_index_t file_count_ = 0;
    tr_piece_index_t piece_count_ = 0;
    uint32_t piece_size_ = 0;

    uint16_t peer_limit_ = 0;
    uint16_t peers_connected_ = 0;
    uint16_t peers_getting_from_us_ = 0;
    uint16_t peers_sending_to_us_ = 0;
    uint16_t seed_idle_limit_ = 0;
    uint16_t webseeds_sending_to_us_ = 0;

    tr_torrent_activity activity_ = TR_STATUS_STOPPED;
    tr_stat::Error error_code_ = tr_stat::Error::Ok;
    tr_idlelimit seed_idle_mode_ = TR_IDLELIMIT_GLOBAL;
    tr_priority_t bandwidth_priority_ = TR_PRI_NORMAL;
    tr_ratiolimit seed_ratio_mode_ = TR_RATIOLIMIT_GLOBAL;

    bool download_limited_ = false;
    bool files_named_ = false;
    bool honors_session_limits_ = true;
    bool is_finished_ = false;
    bool is_folder_ = false;
    bool is_private_ = false;
    bool is_stalled_ = false;
    bool upload_limited_ = false;

public:
    // two keys may feed one member; see `fields()`
    static constexpr auto Fields = std::make_tuple(
        Field<&Torrent::activity_date_>{ TR_KEY_activity_date },
        Field<&Torrent::added_date_>{ TR_KEY_added_date },
        Field<&Torrent::bandwidth_priority_>{ TR_KEY_bandwidth_priority },
        Field<&Torrent::checked_bytes_>{ TR_KEY_checked_bytes },
        Field<&Torrent::comment_>{ TR_KEY_comment },
        Field<&Torrent::corrupt_ever_>{ TR_KEY_corrupt_ever },
        Field<&Torrent::creator_>{ TR_KEY_creator },
        Field<&Torrent::current_dir_>{ TR_KEY_current_dir },
        Field<&Torrent::date_created_>{ TR_KEY_date_created },
        Field<&Torrent::desired_available_>{ TR_KEY_desired_available },
        Field<&Torrent::download_dir_>{ TR_KEY_download_dir },
        Field<&Torrent::download_limit_kbyps_>{ TR_KEY_download_limit },
        Field<&Torrent::download_limited_>{ TR_KEY_download_limited },
        Field<&Torrent::downloaded_ever_>{ TR_KEY_downloaded_ever },
        Field<&Torrent::edit_date_>{ TR_KEY_edit_date },
        Field<&Torrent::error_code_>{ TR_KEY_error },
        Field<&Torrent::error_string_>{ TR_KEY_error_string },
        Field<&Torrent::eta_>{ TR_KEY_eta },
        Field<&Torrent::file_count_>{ TR_KEY_file_count },
        Field<&Torrent::files_>{ TR_KEY_file_stats },
        Field<&Torrent::files_>{ TR_KEY_files },
        Field<&Torrent::hash_>{ TR_KEY_hash_string },
        Field<&Torrent::have_unchecked_>{ TR_KEY_have_unchecked },
        Field<&Torrent::have_valid_>{ TR_KEY_have_valid },
        Field<&Torrent::honors_session_limits_>{ TR_KEY_honors_session_limits },
        Field<&Torrent::is_finished_>{ TR_KEY_is_finished },
        Field<&Torrent::is_folder_>{ TR_KEY_is_folder },
        Field<&Torrent::is_private_>{ TR_KEY_is_private },
        Field<&Torrent::is_stalled_>{ TR_KEY_is_stalled },
        Field<&Torrent::known_peers_>{ TR_KEY_known_peers },
        Field<&Torrent::labels_>{ TR_KEY_labels },
        Field<&Torrent::left_until_done_>{ TR_KEY_left_until_done },
        Field<&Torrent::metadata_have_>{ TR_KEY_metadata_have },
        Field<&Torrent::metadata_percent_complete_>{ TR_KEY_metadata_percent_complete },
        Field<&Torrent::metadata_size_>{ TR_KEY_metadata_size },
        Field<&Torrent::name_>{ TR_KEY_name },
        Field<&Torrent::peer_limit_>{ TR_KEY_peer_limit },
        Field<&Torrent::peers_>{ TR_KEY_peers },
        Field<&Torrent::peers_connected_>{ TR_KEY_peers_connected },
        Field<&Torrent::peers_getting_from_us_>{ TR_KEY_peers_getting_from_us },
        Field<&Torrent::peers_sending_to_us_>{ TR_KEY_peers_sending_to_us },
        Field<&Torrent::piece_count_>{ TR_KEY_piece_count },
        Field<&Torrent::piece_size_>{ TR_KEY_piece_size },
        Field<&Torrent::primary_mime_type_>{ TR_KEY_primary_mime_type },
        Field<&Torrent::queue_position_>{ TR_KEY_queue_position },
        Field<&Torrent::download_speed_>{ TR_KEY_rate_download },
        Field<&Torrent::upload_speed_>{ TR_KEY_rate_upload },
        Field<&Torrent::recheck_progress_>{ TR_KEY_recheck_progress },
        Field<&Torrent::seed_idle_limit_>{ TR_KEY_seed_idle_limit },
        Field<&Torrent::seed_idle_mode_>{ TR_KEY_seed_idle_mode },
        Field<&Torrent::seed_ratio_limit_>{ TR_KEY_seed_ratio_limit },
        Field<&Torrent::seed_ratio_mode_>{ TR_KEY_seed_ratio_mode },
        Field<&Torrent::size_when_done_>{ TR_KEY_size_when_done },
        Field<&Torrent::start_date_>{ TR_KEY_start_date },
        Field<&Torrent::activity_>{ TR_KEY_status },
        Field<&Torrent::total_size_>{ TR_KEY_total_size },
        Field<&Torrent::tracker_list_>{ TR_KEY_tracker_list },
        Field<&Torrent::tracker_stats_>{ TR_KEY_tracker_stats },
        Field<&Torrent::trackers_>{ TR_KEY_trackers },
        Field<&Torrent::upload_limit_kbyps_>{ TR_KEY_upload_limit },
        Field<&Torrent::upload_limited_>{ TR_KEY_upload_limited },
        Field<&Torrent::upload_ratio_>{ TR_KEY_upload_ratio },
        Field<&Torrent::uploaded_ever_>{ TR_KEY_uploaded_ever },
        Field<&Torrent::webseeds_>{ TR_KEY_webseeds_ex },
        Field<&Torrent::webseeds_sending_to_us_>{ TR_KEY_webseeds_sending_to_us });
};

} // namespace tr::app
