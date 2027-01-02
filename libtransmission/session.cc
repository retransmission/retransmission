// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm> // std::partial_sort(), std::min(), std::max()
#include <condition_variable>
#include <chrono>
#include <csignal>
#include <cstddef> // size_t
#include <cstdint>
#include <ctime>
#include <future>
#include <iterator> // for std::back_inserter
#include <limits> // std::numeric_limits
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h> /* umask() */
#endif

#include <event2/event.h>

#include <fmt/format.h> // fmt::ptr

#include "libtransmission/transmission.h"

#include "libtransmission/announcer.h"
#include "libtransmission/bandwidth.h"
#include "libtransmission/blocklist-download.h"
#include "libtransmission/blocklist.h"
#include "libtransmission/constants.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/digest.h"
#include "libtransmission/error.h"
#include "libtransmission/file-utils.h"
#include "libtransmission/file.h"
#include "libtransmission/ip-cache.h"
#include "libtransmission/log.h"
#include "libtransmission/macros.h"
#include "libtransmission/net.h"
#include "libtransmission/open-files.h"
#include "libtransmission/peer-mgr.h"
#include "libtransmission/peer-socket-tcp.h"
#include "libtransmission/peer-socket.h"
#include "libtransmission/platform.h"
#include "libtransmission/port-forwarding.h"
#include "libtransmission/quark.h"
#include "libtransmission/profile.h"
#include "libtransmission/rpc-server.h"
#include "libtransmission/session-alt-speeds.h"
#include "libtransmission/session.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/timer-ev.h"
#include "libtransmission/torrent.h"
#include "libtransmission/torrent-builder.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-dht.h"
#include "libtransmission/tr-lpd.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/tr-utp.h"
#include "libtransmission/types.h"
#include "libtransmission/utils.h" // _()
#include "libtransmission/variant.h"
#include "libtransmission/verify.h"
#include "libtransmission/version.h"
#include "libtransmission/web.h"

struct tr_torrent_builder;

using namespace std::literals;
using namespace tr::Values;

static_assert(tr::serializer::has_unique_keys<tr::SessionSettings, tr::SessionAltSpeedSettings, tr::RpcServerSettings>());

namespace
{
// how often a slow close says what it's waiting for
auto constexpr SlowCloseLogInterval = 10s;

namespace bandwidth_group_helpers
{
[[nodiscard]] auto get_bandwidth_filename(std::string_view const config_dir)
{
    return fmt::format("{:s}/bandwidth-groups.json"sv, config_dir);
}

// Reads a speed limit, which is saved in whole KB/s.
// Files from some builds hold doubles such as `20.0`.
// A double loads with its fraction dropped.
[[nodiscard]] std::optional<Speed> speed_limit_if(tr_variant::Map const& group_map, tr_quark const key)
{
    if (auto const val = group_map.value_if<uint64_t>(key); val) {
        return Speed{ *val, Speed::Units::KByps };
    }

    // The range check keeps the cast defined.
    if (auto const val = group_map.value_if<double>(key);
        val && *val >= 0.0 && *val < static_cast<double>(std::numeric_limits<uint64_t>::max())) {
        return Speed{ static_cast<uint64_t>(*val), Speed::Units::KByps };
    }

    return {};
}

void bandwidthGroupRead(tr_session* session, std::string_view const config_dir)
{
    for (auto const& [key, group_var] : tr::settings::load(get_bandwidth_filename(config_dir))) {
        if (auto const* const group_map = group_var.get_if<tr_variant::Map>()) {
            auto& group = session->getBandwidthGroup(key.sv());
            auto limits = tr_bandwidth_limits{};

            if (auto const val = group_map->value_if<bool>(TR_KEY_upload_limited); val) {
                limits.up_limited = *val;
            }

            if (auto const val = group_map->value_if<bool>(TR_KEY_download_limited); val) {
                limits.down_limited = *val;
            }

            if (auto const val = speed_limit_if(*group_map, TR_KEY_upload_limit); val) {
                limits.up_limit = *val;
            }

            if (auto const val = speed_limit_if(*group_map, TR_KEY_download_limit); val) {
                limits.down_limit = *val;
            }

            group.set_limits(limits);

            if (auto const val = group_map->value_if<bool>(TR_KEY_honors_session_limits); val) {
                group.honor_parent_limits(tr_direction::Up, *val);
                group.honor_parent_limits(tr_direction::Down, *val);
            }
        }
    }
}

// Releases the session lock before it writes the file.
void bandwidthGroupWrite(
    tr_session const* session,
    std::string_view const config_dir,
    std::unique_lock<std::recursive_mutex> lock)
{
    auto const& groups = session->bandwidthGroups();
    auto groups_map = tr::Settings{ std::size(groups) };
    for (auto const& [name, group] : groups) {
        auto const limits = group->get_limits();
        auto group_map = tr_variant::Map{ 6U };
        group_map.try_emplace(TR_KEY_download_limit, static_cast<int64_t>(limits.down_limit.count(Speed::Units::KByps)));
        group_map.try_emplace(TR_KEY_download_limited, limits.down_limited);
        group_map.try_emplace(TR_KEY_honors_session_limits, group->are_parent_limits_honored(tr_direction::Up));
        group_map.try_emplace(TR_KEY_name, name.sv());
        group_map.try_emplace(TR_KEY_upload_limit, static_cast<int64_t>(limits.up_limit.count(Speed::Units::KByps)));
        group_map.try_emplace(TR_KEY_upload_limited, limits.up_limited);
        groups_map.try_emplace(name, std::move(group_map));
    }

    lock.unlock();
    tr::settings::save(get_bandwidth_filename(config_dir), groups_map);
}
} // namespace bandwidth_group_helpers
} // namespace

void tr_session::update_bandwidth(tr_direction const dir)
{
    if (auto const limit = active_speed_limit(dir); limit) {
        top_bandwidth_.set_limited(dir, limit->base_quantity() > 0U);
        top_bandwidth_.set_desired_speed(dir, *limit);
    } else {
        top_bandwidth_.set_limited(dir, false);
    }
}

tr_port tr_session::randomPort() const
{
    auto const lower = std::min(settings_.peer_port_random_low.host(), settings_.peer_port_random_high.host());
    auto const upper = std::max(settings_.peer_port_random_low.host(), settings_.peer_port_random_high.host());
    auto const range = upper - lower;
    return tr_port::from_host(lower + tr_rand_int(range + 1U));
}

// TR_PEER_ID_PREFIX + random alphanumerics, the last one a checksum
tr_peer_id_t tr_peerIdInit()
{
    auto peer_id = tr_peer_id_t{};
    auto* it = std::data(peer_id);

    auto constexpr Prefix = std::string_view{ TR_PEER_ID_PREFIX };
    static_assert(std::size(Prefix) < std::size(tr_peer_id_t{}));
    auto const* const end = it + std::size(peer_id);
    it = std::copy_n(std::data(Prefix), std::size(Prefix), it);

    // remainder is randomly-generated characters
    auto constexpr Pool = std::string_view{ "0123456789abcdefghijklmnopqrstuvwxyz" };
    auto total = size_t{};
    tr_rand_buffer(it, end - it);
    while (it + 1 < end) {
        auto const val = *it % std::size(Pool);
        total += val;
        *it++ = Pool[val];
    }
    auto const val = total % std::size(Pool) != 0 ? std::size(Pool) - (total % std::size(Pool)) : 0;
    *it = Pool[val];

    return peer_id;
}

// ---

class tr_session::BlocklistMediator final : public tr::blocklist::Updater::Mediator
{
public:
    explicit BlocklistMediator(tr_session& session) noexcept
        : session_{ session }
    {
    }

    void fetch(tr_web::FetchOptions&& options) override
    {
        session_.fetch(std::move(options));
    }

    void run_in_session_thread(std::function<void()> func) override
    {
        session_.run_in_session_thread(std::move(func));
    }

    [[nodiscard]] time_t mtime() const override
    {
        return session_.blocklist_mtime();
    }

    [[nodiscard]] std::string blocklist_url() const override
    {
        return session_.blocklistUrl();
    }

    [[nodiscard]] std::optional<size_t> set_blocklist_content(std::string_view const content, std::string& error) override
    {
        // tr_blocklistSetContent() needs a source file, so persist the decompressed
        // content into a tmpfile first, then clean it up.
        auto const filename = tr_pathbuf{ session_.configDir(), "/blocklist.tmp"sv };
        if (auto err = tr_error{}; !tr_file_save(filename, content, &err)) {
            error = fmt::format(
                fmt::runtime(_("Couldn't save '{path}': {error} ({error_code})")),
                fmt::arg("path", filename),
                fmt::arg("error", err.message()),
                fmt::arg("error_code", err.code()));
            return {};
        }

        auto const n_rules = tr_blocklistSetContent(&session_, filename);
        tr_sys_path_remove(filename);
        return n_rules;
    }

    [[nodiscard]] bool enabled() const noexcept override
    {
        return session_.blocklist_enabled();
    }

    [[nodiscard]] bool updates_enabled() const noexcept override
    {
        return session_.blocklist_updates_enabled();
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() noexcept override
    {
        return session_.timerMaker();
    }

private:
    tr_session& session_;
};

// ---

class tr_session::IPCacheMediator final : public tr_ip_cache::Mediator
{
public:
    explicit IPCacheMediator(tr_session& session) noexcept
        : session_{ session }
    {
    }

    void fetch(tr_web::FetchOptions&& options) override
    {
        session_.fetch(std::move(options));
    }

    void source_addr_changed(tr_address_type const /*type*/) override
    {
        if (auto const& web = session_.web_; web) {
            web->network_changed();
        }
    }

    [[nodiscard]] std::string_view settings_bind_addr(tr_address_type const type) override
    {
        switch (type) {
        case TR_AF_INET:
            return session_.settings_.bind_address_ipv4;
        case TR_AF_INET6:
            return session_.settings_.bind_address_ipv6;
        default:
            TR_ASSERT_MSG(false, "Invalid type");
            return {};
        }
    }

    [[nodiscard]] std::string_view settings_bind_interface() override
    {
        return session_.settings_.bind_interface;
    }

    [[nodiscard]] std::span<std::string const> settings_ip_endpoint(tr_address_type const type) noexcept override
    {
        switch (type) {
        case TR_AF_INET:
            return session_.settings_.ip_endpoint_ipv4;
        case TR_AF_INET6:
            return session_.settings_.ip_endpoint_ipv6;
        default:
            TR_ASSERT_MSG(false, "Invalid type");
            return {};
        }
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() override
    {
        return session_.timerMaker();
    }

private:
    tr_session& session_;
};

// ---

class tr_session::AnnouncerUdpMediator final : public tr_announcer_udp::Mediator
{
public:
    explicit AnnouncerUdpMediator(tr_session& session) noexcept
        : session_{ session }
    {
    }

    ~AnnouncerUdpMediator() noexcept override = default;

    void sendto(void const* const buf, size_t const buflen, sockaddr const* const addr, socklen_t const addrlen) override
    {
        session_.udp_core_->sendto(buf, buflen, addr, addrlen);
    }

    [[nodiscard]] std::optional<tr_address> announce_ip() const override
    {
        if (!session_.useAnnounceIP()) {
            return {};
        }

        return tr_address::from_string(session_.announceIP());
    }

    [[nodiscard]] std::string_view bind_interface() const override
    {
        return session_.settings_.bind_interface;
    }

private:
    tr_session& session_;
};

// ---

class tr_session::DhtMediator final : public tr_dht::Mediator
{
public:
    explicit DhtMediator(tr_session& session) noexcept
        : session_{ session }
    {
    }

    ~DhtMediator() noexcept override = default;

    [[nodiscard]] std::vector<tr_torrent_id_t> torrents_allowing_dht() const override;

    [[nodiscard]] tr_sha1_digest_t torrent_info_hash(tr_torrent_id_t id) const override;

    [[nodiscard]] std::string_view config_dir() const override
    {
        return session_.config_dir_;
    }

    [[nodiscard]] bool may_write_config_dir() const override
    {
        return session_.mayWriteConfigDir();
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() override
    {
        return session_.timerMaker();
    }

    void add_pex(tr_sha1_digest_t const& info_hash, std::span<tr_pex const> pex) override;

private:
    tr_session& session_;
};

std::vector<tr_torrent_id_t> tr_session::DhtMediator::torrents_allowing_dht() const
{
    auto ids = std::vector<tr_torrent_id_t>{};
    auto const& torrents = session_.torrents();

    ids.reserve(std::size(torrents));
    for (auto const* const tor : torrents) {
        if (tor->is_running() && tor->allows_dht()) {
            ids.push_back(tor->id());
        }
    }

    return ids;
}

tr_sha1_digest_t tr_session::DhtMediator::torrent_info_hash(tr_torrent_id_t const id) const
{
    if (auto const* const tor = session_.torrents().get(id); tor != nullptr) {
        return tor->info_hash();
    }

    return {};
}

void tr_session::DhtMediator::add_pex(tr_sha1_digest_t const& info_hash, std::span<tr_pex const> const pex)
{
    if (auto* const tor = session_.torrents().get(info_hash); tor != nullptr) {
        tr_peerMgrAddPex(tor, TR_PEER_FROM_DHT, pex);
    }
}

// ---

class tr_session::PortForwardingMediator final : public tr_port_forwarding::Mediator
{
public:
    explicit PortForwardingMediator(tr_session& session) noexcept
        : session_{ session }
    {
    }

    [[nodiscard]] tr_address incoming_peer_address() const override
    {
        return session_.bind_address(TR_AF_INET);
    }

    [[nodiscard]] std::string_view bind_interface() const override
    {
        return session_.settings_.bind_interface;
    }

    [[nodiscard]] tr_port advertised_peer_port() const override
    {
        return session_.advertisedPeerPort();
    }

    [[nodiscard]] tr_port local_peer_port() const override
    {
        return session_.localPeerPort();
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() override
    {
        return session_.timerMaker();
    }

    void on_port_forwarded(tr_port const public_port) override
    {
        if (session_.advertised_peer_port_ != public_port) {
            session_.advertised_peer_port_ = public_port;
            session_.onAdvertisedPeerPortChanged();
        }
    }

private:
    tr_session& session_;
};

// ---

std::string tr_session::QueueMediator::store_filename(tr_torrent_id_t id) const
{
    auto const* const tor = session_.torrents().get(id);
    return tor != nullptr ? tor->store_filename() : std::string{};
}

// ---

class tr_session::LpdMediator final : public tr_lpd::Mediator
{
public:
    explicit LpdMediator(tr_session& session) noexcept
        : session_{ session }
    {
    }

    [[nodiscard]] tr_address bind_address(tr_address_type const type) const override
    {
        return session_.bind_address(type);
    }

    [[nodiscard]] std::string_view bind_interface() const override
    {
        return session_.settings_.bind_interface;
    }

    [[nodiscard]] std::optional<tr_address> source_address(tr_address_type const type) const override
    {
        return session_.source_address(type);
    }

    [[nodiscard]] tr_port port() const override
    {
        return session_.advertisedPeerPort();
    }

    [[nodiscard]] bool allowsLPD() const override
    {
        return session_.allowsLPD();
    }

    [[nodiscard]] tr::TimerMaker& timerMaker() override
    {
        return session_.timerMaker();
    }

    [[nodiscard]] std::vector<TorrentInfo> torrents() const override;

    bool onPeerFound(std::string_view info_hash_str, tr_address address, tr_port port) override;

    void setNextAnnounceTime(std::string_view info_hash_str, time_t announce_after) override;

private:
    tr_session& session_;
};

bool tr_session::LpdMediator::onPeerFound(std::string_view info_hash_str, tr_address address, tr_port port)
{
    auto const digest = tr_sha1_from_string(info_hash_str);
    if (!digest) {
        return false;
    }

    tr_torrent* const tor = session_.torrents_.get(*digest);
    if (!tr_isTorrent(tor) || !tor->allows_lpd()) {
        return false;
    }

    // we found a suitable peer, add it to the torrent
    auto const socket_address = tr_socket_address{ address, port };
    auto const pex = tr_pex{ socket_address };
    tr_peerMgrAddPex(tor, TR_PEER_FROM_LPD, { &pex, 1U });
    tr_logAddDebugTor(tor, fmt::format("Found a local peer from LPD ({:s})", socket_address.display_name()));
    return true;
}

std::vector<tr_lpd::Mediator::TorrentInfo> tr_session::LpdMediator::torrents() const
{
    auto ret = std::vector<tr_lpd::Mediator::TorrentInfo>{};
    ret.reserve(std::size(session_.torrents()));
    for (auto const* const tor : session_.torrents()) {
        auto info = tr_lpd::Mediator::TorrentInfo{};
        info.info_hash_str = tor->info_hash_string();
        info.activity = tor->activity();
        info.allows_lpd = tor->allows_lpd();
        info.announce_after = tor->lpdAnnounceAt;
        ret.emplace_back(info);
    }
    return ret;
}

void tr_session::LpdMediator::setNextAnnounceTime(std::string_view info_hash_str, time_t announce_after)
{
    if (auto digest = tr_sha1_from_string(info_hash_str); digest) {
        if (tr_torrent* const tor = session_.torrents_.get(*digest); tr_isTorrent(tor)) {
            tor->lpdAnnounceAt = announce_after;
        }
    }
}

// ---

std::optional<std::string> tr_session::WebMediator::cookieFile() const
{
    auto const path = tr_pathbuf{ session_->configDir(), "/cookies.txt"sv };

    if (!tr_sys_path_exists(path)) {
        return {};
    }

    return std::string{ path };
}

std::optional<std::string_view> tr_session::WebMediator::userAgent() const
{
    return TR_USER_AGENT;
}

tr_web::BindAddresses tr_session::WebMediator::bind_addresses() const
{
    auto const lock = session_->unique_lock();
    auto addresses = tr_web::BindAddresses{};
    for (auto const type : { TR_AF_INET, TR_AF_INET6 }) {
        if (auto const addr = session_->bind_address(type); !addr.is_any()) {
            addresses[type] = addr.display_name();
        }
    }
    return addresses;
}

std::optional<std::string> tr_session::WebMediator::bind_interface() const
{
    auto const lock = session_->unique_lock();
    if (auto const& bind_interface = session_->bind_interface(); !tr_net_interface_is_default(bind_interface)) {
        return bind_interface;
    }

    return std::nullopt;
}

// fetch() runs on any thread: one lock keeps both parts from the same settings
tr_web::Binding tr_session::WebMediator::binding() const
{
    auto const lock = session_->unique_lock();
    return {
        .bind_addresses = bind_addresses(),
        .bind_interface = bind_interface(),
        .generation = session_->binding_generation_,
    };
}

size_t tr_session::WebMediator::clamp(int torrent_id, size_t byte_count) const
{
    auto const lock = session_->unique_lock();

    auto const* const tor = session_->torrents().get(torrent_id);
    return tor == nullptr ? 0U : tor->bandwidth().clamp(tr_direction::Down, byte_count);
}

std::optional<std::string> tr_session::WebMediator::proxyUrl() const
{
    auto const lock = session_->unique_lock();
    return session_->settings().proxy_url;
}

void tr_session::WebMediator::run(tr_web::FetchDoneFunc&& func, tr_web::FetchResponse&& response) const
{
    session_->run_in_session_thread(std::move(func), std::move(response));
}

std::chrono::steady_clock::time_point tr_session::WebMediator::now() const
{
    return std::chrono::steady_clock::now();
}

void tr_sessionFetch(tr_session* const session, tr_web::FetchOptions&& options)
{
    // Held by pointer so that moving the lambda can't throw: MSVC's `std::map` move constructor allocates.
    auto shared_options = std::make_shared<tr_web::FetchOptions>(std::move(options));

    // `tr_session::fetch()` takes the session lock to read the proxy and bind addresses
    session->run_in_session_thread(
        [session, shared_options = std::move(shared_options)] { session->fetch(std::move(*shared_options)); });
}

// ---

tr_encryption_mode tr_sessionGetEncryption(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->encryptionMode();
}

void tr_sessionSetEncryption(tr_session* session, tr_encryption_mode mode)
{
    TR_ASSERT(session != nullptr);
    TR_ASSERT(mode == TR_ENCRYPTION_PREFERRED || mode == TR_ENCRYPTION_REQUIRED || mode == TR_CLEAR_PREFERRED);

    session->settings_.encryption_mode = mode;
}

// ---

void tr_session::onIncomingPeerConnection(tr_socket_t fd, void* vsession)
{
    auto* session = static_cast<tr_session*>(vsession);

    if (auto const incoming_info = tr_netAccept(fd); incoming_info) {
        auto const& [socket_address, sock] = *incoming_info;
        tr_logAddTrace(fmt::format("new incoming connection {} ({})", sock, socket_address.display_name()));
        session->addIncoming(tr_peer_socket_tcp::create(*session, socket_address, sock));
    }
}

tr_session::BoundSocket::BoundSocket(
    struct event_base* evbase,
    tr_address const& addr,
    tr_port port,
    std::string_view bind_interface,
    IncomingCallback cb,
    void* cb_data)
    : cb_{ cb }
    , cb_data_{ cb_data }
    , socket_{ tr_netBindTCP(addr, port, false, bind_interface) }
    , ev_{ tr::evhelpers::event_new_pri2(
          evbase,
          static_cast<evutil_socket_t>(socket_),
          EV_READ | EV_PERSIST,
          &BoundSocket::onCanRead,
          this) }
{
    if (!is_valid_socket(socket_)) {
        return;
    }

    tr_logAddInfo(
        fmt::format(
            "Listening to incoming peer connections on {hostport}",
            fmt::arg("hostport", tr_socket_address::display_name(addr, port))));
    event_add(ev_.get(), nullptr);
}

tr_session::BoundSocket::~BoundSocket()
{
    ev_.reset();

    if (is_valid_socket(socket_)) {
        tr_net_close_socket(socket_);
        socket_ = TR_BAD_SOCKET;
    }
}

bool tr_session::has_ip_protocol(tr_address_type const type) const noexcept
{
    return ip_cache_->has_ip_protocol(type);
}

std::optional<tr_address> tr_session::global_address(tr_address_type const type) const noexcept
{
    return ip_cache_->global_addr(type);
}

bool tr_session::set_global_address(tr_address const& addr) noexcept
{
    return ip_cache_->set_global_addr(addr);
}

std::optional<tr_address> tr_session::source_address(tr_address_type const type) const noexcept
{
    return ip_cache_->source_addr(type);
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void tr_session::maybe_add_dht_node(tr_address const& addr, tr_port const port)
{
    if (dht_) {
        dht_->maybe_add_node(addr, port);
    }
}

tr_address tr_session::bind_address(tr_address_type type) const noexcept
{
    // with no user address and no interface binding, IPv6 uses the address
    // global_source_address(ipv6) magic found, if any, else any_ipv6 (::)
    if (type == TR_AF_INET6 && !tr_address::from_string(settings_.bind_address_ipv6) &&
        tr_net_interface_is_default(bind_interface())) {
        auto const source_addr = source_address(type);
        return source_addr && source_addr->is_global_unicast() ? *source_addr : tr_address::any(TR_AF_INET6);
    }

    // otherwise, if user provided an address, use it; else use any (0.0.0.0, ::),
    // and an interface binding chooses the source address
    return ip_cache_->bind_addr(type);
}

// ---

tr::Settings tr_sessionGetDefaultSettings()
{
    auto ret = tr::serializer::save(tr::SessionSettings{}, tr::SessionAltSpeedSettings{}, tr::RpcServerSettings{});

    // TODO(5.0.0): remove this if block
    // N.B. Because `tr::SessionSettings::load()` calls
    // `tr::SessionSettings::fixup_to_preferred_transports()`,
    // the defaults of `preferred_transports` essentially
    // just repeats `utp_enabled` + `tcp_enabled`.
    //
    // Erase `preferred_transports` from the defaults to avoid
    // overwriting `utp_enabled` and `tcp_enabled` that is set
    // by the user.
    ret.erase(TR_KEY_preferred_transports);

    return ret;
}

tr::Settings tr_sessionGetSettings(tr_session* const session)
{
    auto settings_promise = std::promise<tr::Settings>{};
    auto settings_future = settings_promise.get_future();
    session->run_in_session_thread([session, &settings_promise] {
        auto settings = tr::serializer::save(
            session->settings_,
            session->alt_speeds_.settings(),
            session->rpc_server_->settings());
        settings.insert_or_assign(TR_KEY_message_level, tr::serializer::to_variant(tr_logGetLevel()));
        settings_promise.set_value(std::move(settings));
    });
    return settings_future.get();
}

std::string tr_sessionGetSettingsFilename(std::string_view const config_dir)
{
    return fmt::format("{:s}/settings.json"sv, config_dir);
}

namespace
{
// What the settings file holds.
// Logs why and sets `error` if the file can't be read, or can't be parsed to the end.
// If `error` is null, a missing file isn't a failure: it holds no settings.
// A later save replaces a file that can't be parsed, e.g. after a typo in a hand edit,
// so this keeps a copy of it.
[[nodiscard]] tr::Settings load_settings_file(std::string_view const config_dir, tr_error* const error = nullptr)
{
    auto const filename = tr_sessionGetSettingsFilename(config_dir);
    if (error == nullptr) {
        // tr_file_read_optional() would also skip a file whose folder can't be searched
        if (auto info_error = tr_error{}; !tr_sys_path_get_info(filename, 0, &info_error) && info_error.is_enoent()) {
            return {};
        }
    }

    auto contents = std::vector<char>{};
    if (!tr_file_read(filename, contents, error)) { // logs why
        return {};
    }

    auto parse_error = tr_error{};
    auto settings = tr::settings::parse({ std::data(contents), std::size(contents) }, parse_error);
    if (!parse_error) {
        return settings;
    }

    tr_logAddError(
        fmt::format(
            "Couldn't parse '{path}': {error} ({error_code})",
            fmt::arg("path", filename),
            fmt::arg("error", parse_error.message()),
            fmt::arg("error_code", parse_error.code())));

    auto const copy = fmt::format("{:s}.bad", filename);
    if (auto save_error = tr_error{}; tr_file_save(copy, contents, &save_error, 0600U)) { // may hold a plaintext RPC password
        tr_logAddWarn(fmt::format("Copied '{path}' to '{copy}'", fmt::arg("path", filename), fmt::arg("copy", copy)));
    } else {
        tr_logAddError(
            fmt::format(
                "Couldn't save '{path}': {error} ({error_code})",
                fmt::arg("path", copy),
                fmt::arg("error", save_error.message()),
                fmt::arg("error_code", save_error.code())));
    }

    if (error != nullptr) {
        *error = std::move(parse_error);
    }

    return settings;
}

[[nodiscard]] tr::Settings load_settings(
    std::string_view const config_dir,
    tr::Settings const& app_defaults,
    tr_error* const error = nullptr)
{
    auto settings = load_settings_file(config_dir, error); // file vals
    settings.merge(app_defaults); // fallbacks from app defaults
    settings.merge(tr_sessionGetDefaultSettings()); // fallbacks from defaults
    return settings;
}
} // namespace

tr::Settings tr_sessionLoadSettings(std::string_view const config_dir, tr::Settings const& app_defaults)
{
    return load_settings(config_dir, app_defaults);
}

void tr_sessionReloadSettings(tr_session* const session, tr::Settings const& app_defaults)
{
    auto error = tr_error{};
    auto const settings = load_settings(session->configDir(), app_defaults, &error);
    if (error) { // already logged
        tr_logAddError("Couldn't reload settings. Keeping the current ones.");
        return;
    }

    tr_sessionSet(session, settings);
}

void tr_sessionSaveSettings(tr_session* session, std::string_view const config_dir, tr::Settings const& app_settings)
{
    if (!session->mayWriteConfigDir()) {
        return;
    }

    auto const filename = tr_sessionGetSettingsFilename(config_dir);
    auto settings = tr_sessionGetSettings(session); // live vals
    settings.merge(app_settings); // user-provided vals
    settings.merge(load_settings_file(config_dir)); // fallbacks from pre-existing file
    settings.merge(tr_sessionGetDefaultSettings()); // fallbacks from defaults
    tr::settings::save(filename, settings);
}

// ---

struct tr_session::init_data {
    init_data(bool message_queuing_enabled_in, std::string_view config_dir_in, tr::Settings const& settings_in)
        : message_queuing_enabled{ message_queuing_enabled_in }
        , config_dir{ config_dir_in }
        , settings{ settings_in }
    {
    }

    bool message_queuing_enabled;
    std::string_view config_dir;
    tr::Settings const& settings;

    std::condition_variable_any done_cv;
};

tr_session* tr_sessionInit(
    std::string_view const config_dir,
    bool const message_queueing_enabled,
    tr::Settings const& app_settings,
    tr_torrent_remove_func remove_func)
{
    TR_PROFILE_SCOPE("session.init");
    using namespace bandwidth_group_helpers;

    tr_timeUpdate(time(nullptr));

    auto settings = app_settings.clone();
    settings.merge(tr_sessionLoadSettings(config_dir));

    // if logging is desired, start it now before doing more work
    if (auto const val = settings.value_if<bool>(TR_KEY_message_level)) {
        tr_logSetLevel(static_cast<tr_log_level>(*val));
    }

    // initialize the bare skeleton of the session object
    auto* const session = new tr_session{ config_dir, tr::Settings{}, std::move(remove_func) };
    bandwidthGroupRead(session, config_dir);

    // run initImpl() in the libtransmission thread
    auto data = tr_session::init_data{ message_queueing_enabled, config_dir, settings };
    auto lock = session->unique_lock();
    session->run_in_session_thread([&session, &data] { session->initImpl(data); });
    data.done_cv.wait(lock); // wait for the session to be ready

    return session;
}

void tr_session::on_now_timer()
{
    TR_ASSERT(now_timer_);
    auto const now = std::chrono::system_clock::now();

    // tr_session upkeep tasks to perform once per second
    tr_timeUpdate(std::chrono::system_clock::to_time_t(now));
    alt_speeds_.check_scheduler();
    busy_window_.store(compute_busy_window(), std::memory_order_relaxed);
    collect_files_created();
    local_data.release_memory_sometimes();

    // A named interface can be absent when its sockets are bound (a VPN
    // not yet connected) or be recreated under a new index later. Either
    // leaves every bound socket useless, so rebind when the index moves.
    if (auto const& name = settings_.bind_interface; !tr_net_interface_is_default(name) && !tr_net_interface_is_blocked(name) &&
        tr_net_interface_index(name) != bound_interface_index_) {
        auto const lock = unique_lock();
        tr_logAddInfo(
            fmt::format("Network interface '{interface}' changed; rebinding its sockets", fmt::arg("interface", name)));
        auto const restarting = stop_torrents_for_rebind();
        apply_network_bindings(false, true, false, false, settings_);
        // the name is unchanged, so tr_web's per-binding connection caches
        // can't tell the interface's old instance from its new one
        web_->network_changed();
        start_torrents_after_rebind(restarting);
    } else if (lpd_ && !tr_net_interface_is_default(name)) {
        // A tunnel can get its IPv4 address after it appears. Only LPD's
        // sockets name that address, so only LPD must start again.
        if (auto const addr = source_address(TR_AF_INET); addr && addr != lpd_source_addr_) {
            auto const lock = unique_lock();
            restart_lpd();
        }
    }

    // set the timer to kick again right after (10ms after) the next second
    auto const target_time = std::chrono::time_point_cast<std::chrono::seconds>(now) + 1s + 10ms;
    auto target_interval = target_time - now;
    if (target_interval < 100ms) {
        target_interval += 1s;
    }
    now_timer_->set_interval(std::chrono::duration_cast<std::chrono::milliseconds>(target_interval));
}

void tr_session::collect_files_created() noexcept
{
    if (auto const n = open_files_->take_files_created(); n > 0U) {
        stats().add_files_created(n);
    }
}

namespace
{
namespace queue_helpers
{
[[nodiscard]] std::vector<tr_torrent*> get_next_queued_torrents(
    tr_torrents const& torrents,
    tr_direction dir,
    size_t num_wanted)
{
    auto candidates = torrents.get_matching([dir](auto const* const tor) { return tor->is_queued(dir); });

    // find the best n candidates
    num_wanted = std::min(num_wanted, std::size(candidates));
    if (num_wanted < candidates.size()) {
        std::ranges::partial_sort(
            candidates,
            std::begin(candidates) + static_cast<decltype(candidates)::difference_type>(num_wanted),
            tr_torrent::CompareQueuePosition);
        candidates.resize(num_wanted);
    }

    return candidates;
}
} // namespace queue_helpers
} // namespace

size_t tr_session::count_queue_free_slots(tr_direction dir) const noexcept
{
    if (!queueEnabled(dir)) {
        return std::numeric_limits<size_t>::max();
    }

    auto const max = queueSize(dir);
    auto const activity = dir == tr_direction::Up ? TR_STATUS_SEED : TR_STATUS_DOWNLOAD;

    // count how many torrents are active
    auto active_count = size_t{};
    auto const stalled_enabled = queueStalledEnabled();
    auto const stalled_if_idle_for_n_seconds = static_cast<time_t>(queueStalledMinutes() * 60);
    auto const now = tr_time();
    for (auto const* const tor : torrents()) {
        // is it the right activity?
        if (activity != tor->activity()) {
            continue;
        }

        // is it stalled?
        if (stalled_enabled) {
            auto const idle_seconds = tor->idle_seconds(now);
            if (idle_seconds && *idle_seconds >= stalled_if_idle_for_n_seconds) {
                continue;
            }
        }

        ++active_count;

        /* if we've reached the limit, no need to keep counting */
        if (active_count >= max) {
            return 0;
        }
    }

    return max - active_count;
}

bool tr_sessionIsBusy(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->is_busy(time(nullptr));
}

void tr_session::on_queue_timer()
{
    using namespace queue_helpers;

    // nothing to start, so skip the walks over every torrent
    if (n_queued_torrents_ == 0) {
        return;
    }

    // clients start torrents and change their wanted files on other threads
    auto const lock = unique_lock();

    for (auto const dir : { tr_direction::Up, tr_direction::Down }) {
        if (!queueEnabled(dir)) {
            continue;
        }

        auto const n_wanted = count_queue_free_slots(dir);

        for (auto* tor : get_next_queued_torrents(torrents(), dir, n_wanted)) {
            tr_torrentStartNow(tor);

            if (queue_start_callback_) {
                queue_start_callback_(tor->id());
            }
        }
    }
}

// Periodically save the .resume files of any torrents whose
// status has recently changed. This prevents loss of metadata
// in the case of a crash, unclean shutdown, clumsy user, etc.
void tr_session::on_save_timer()
{
    if (!mayWriteConfigDir()) {
        return;
    }

    // Clients add and change torrents on other threads. Each step locks only
    // to copy what it saves, so that no client waits for a file to be written.
    // Torrents are freed on this thread, so the pointers outlast the lock.
    auto const torrents = [this] {
        auto const lock = unique_lock();
        return torrents_.get_all();
    }();
    for (auto* const tor : torrents) {
        tor->save_resume_file();
    }

    stats().save_if_dirty(unique_lock());
    torrent_queue().to_file(unique_lock());
    save_bandwidth_groups_if_dirty();
}

void tr_session::save_bandwidth_groups_if_dirty()
{
    auto lock = unique_lock();
    if (std::exchange(bandwidth_groups_dirty_, false)) {
        bandwidth_group_helpers::bandwidthGroupWrite(this, configDir(), std::move(lock));
    }
}

void tr_session::initImpl(init_data& data)
{
    auto lock = unique_lock();
    TR_ASSERT(am_in_session_thread());

    auto const& settings = data.settings;

    tr_logAddTrace(fmt::format("tr_sessionInit: the session's top-level bandwidth object is {}", fmt::ptr(&top_bandwidth_)));

#ifndef _WIN32
    /* Don't exit when writing on a broken socket */
    (void)signal(SIGPIPE, SIG_IGN);
#endif

    tr_logSetQueueEnabled(data.message_queuing_enabled);

    blocklists_.load(blocklist_dir_, blocklist_enabled());
    blocklist_updater_->update_timer();

    tr_logAddInfo(
        fmt::format(
            "{appname} version {version} starting",
            fmt::arg("appname", TR_PROJ_APPNAME_TITLECASE),
            fmt::arg("version", LONG_VERSION_STRING)));

    setSettings(settings, true);

    // Runtime changes to disk_io_threads take effect on restart.
    // Stopping a running worker pool safely isn't worth the
    // complexity of a live switch.
    try {
        local_data.start_workers(settings_.disk_io_threads, local_data_marshal());
    } catch (std::exception const& e) {
        tr_logAddError(
            fmt::format("Couldn't start disk IO workers, continuing without them: {error}", fmt::arg("error", e.what())));
    }

    tr_utp_init(this);

    /* cleanup */
    data.done_cv.notify_one();
}

void tr_session::setSettings(tr::Settings const& settings, bool force)
{
    TR_ASSERT(am_in_session_thread());

    setSettings(tr_session::Settings{ settings }, force);

    // delegate loading out the other settings
    alt_speeds_.load(tr_session_alt_speeds::Settings{ settings });
    rpc_server_->load(tr_rpc_server::Settings{ settings });
}

// NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved): `std::swap()` also move from the parameter
void tr_session::setSettings(tr_session::Settings&& settings_in, bool force)
{
    auto const lock = unique_lock();

    bool const interface_changed = tr_net_effective_bind_interface(settings_in.bind_interface) !=
        tr_net_effective_bind_interface(settings_.bind_interface);
    auto const restarting = interface_changed ? stop_torrents_for_rebind() : std::vector<tr_torrent*>{};

    std::swap(settings_, settings_in);
    auto const& new_settings = settings_;
    auto const& old_settings = settings_in;

    // the rest of the func is session_ responding to settings changes

    if (force || new_settings.disk_write_budget_mib != old_settings.disk_write_budget_mib) {
        local_data.set_retained_bytes(effective_write_budget_bytes() / 2U);
    }

    if (force || new_settings.disk_write_budget_mib != old_settings.disk_write_budget_mib ||
        new_settings.disk_write_batch_mib != old_settings.disk_write_batch_mib ||
        new_settings.disk_write_batch_ms != old_settings.disk_write_batch_ms) {
        static auto constexpr BytesPerMib = size_t{ 1024U * 1024U };
        static auto constexpr MaxWriteBatchMib = size_t{ 32U };
        static auto constexpr MaxWriteBatchMsec = size_t{ 5000U };
        // Held writes count against the write budget: leave half of it, and one block, for the rest.
        auto const max_batch = std::min(effective_write_budget_bytes() / 2U, uint64_t{ MaxWriteBatchMib * BytesPerMib }) -
            TrBlockSize;
        // Clamp the MiB count first, so a large setting cannot overflow the product.
        auto const batch = uint64_t{ std::min(new_settings.disk_write_batch_mib, MaxWriteBatchMib) } * BytesPerMib;
        auto const time = std::chrono::milliseconds{ std::min(new_settings.disk_write_batch_ms, MaxWriteBatchMsec) };
        local_data.set_write_hold({ .bytes = std::min(batch, max_batch), .time = time });
    }

    if (auto const& val = new_settings.log_level; force || val != old_settings.log_level) {
        tr_logSetLevel(val);
    }

#ifndef _WIN32
    if (auto const& val = new_settings.umask; force || val != old_settings.umask) {
        ::umask(val);
    }
#endif

    // the binding policy is logged once here; the sockets it refuses stay quiet
    if (force || interface_changed) {
        if (tr_net_interface_is_blocked(new_settings.bind_interface)) {
            tr_logAddInfo("Network interface binding is 'blocked': refusing all peer, tracker, and discovery traffic");
        }
#ifndef __APPLE__
        else if (!tr_net_interface_is_default(new_settings.bind_interface)) {
            tr_logAddWarn(
                fmt::format(
                    "Binding to network interface '{interface}' is not supported on this platform; all its sockets will fail",
                    fmt::arg("interface", new_settings.bind_interface)));
        }
#endif
    }

    if (auto const& val = new_settings.default_trackers_str; force || val != old_settings.default_trackers_str) {
        setDefaultTrackers(val);
    }

    bool const utp_changed = new_settings.utp_enabled != old_settings.utp_enabled;

    set_blocklist_enabled(new_settings.blocklist_enabled);

    auto local_peer_port = force && settings_.peer_port_random_on_start ? randomPort() : new_settings.peer_port;
    bool port_changed = false;
    if (force || local_peer_port_ != local_peer_port) {
        local_peer_port_ = local_peer_port;
        advertised_peer_port_ = local_peer_port;
        port_changed = true;
    }

    apply_network_bindings(force, interface_changed, port_changed, utp_changed, old_settings);
    start_torrents_after_rebind(restarting);

    if (auto const& val = new_settings.sleep_per_seconds_during_verify;
        force || val != old_settings.sleep_per_seconds_during_verify) {
        verifier_->set_sleep_per_seconds_during_verify(val);
    }

    if (new_settings.preallocation_mode != old_settings.preallocation_mode ||
        new_settings.is_incomplete_file_naming_enabled != old_settings.is_incomplete_file_naming_enabled) {
        invalidate_storage_descriptors();
    }

    // We need to update bandwidth if speed settings changed.
    // It's a harmless call, so just call it instead of checking for settings changes
    update_bandwidth(tr_direction::Up);
    update_bandwidth(tr_direction::Down);
}

std::vector<tr_torrent*> tr_session::stop_torrents_for_rebind()
{
    tr_peerMgrCloseIncomingHandshakes(peer_mgr_.get());

    auto restarting = std::vector<tr_torrent*>{};
    for (auto* const tor : torrents()) {
        if (tor->stop_for_restart()) {
            restarting.push_back(tor);
        }
    }

    // trackers must hear "stopped" from the address that announced "started"
    if (announcer_) {
        announcer_->flushStops();
    }

    // the gateway must hear the unmap over the binding that made the mapping
    port_forwarding_->bind_interface_changing();

    return restarting;
}

void tr_session::start_torrents_after_rebind(std::vector<tr_torrent*> const& restarting)
{
    for (auto* const tor : restarting) {
        tor->start_after_restart();
    }
}

void tr_session::apply_network_bindings(
    bool const force,
    bool const interface_changed,
    bool const port_changed,
    bool const utp_changed,
    Settings const& old_settings)
{
    auto const& new_settings = settings_;

    // Read before any socket is bound: if the interface appears or moves
    // while they are, on_now_timer() sees the difference and rebinds.
    // Other settings changes rebuild only some sockets or none, so they
    // must not hide a difference it has yet to see.
    if (force || interface_changed) {
        bound_interface_index_ = tr_net_interface_index(new_settings.bind_interface);
    }

    // before the IP cache's new queries, which must not be cancelled too
    if (interface_changed) {
        web_->binding_changed(++binding_generation_);
    }

    // a query still in flight on the old binding must not refill the cache.
    // update_addr() asserts its protocol is supported, and the IP cache
    // marks one unsupported for good after EAFNOSUPPORT.
    if (auto const& val = new_settings.bind_address_ipv4;
        has_ip_protocol(TR_AF_INET) && (force || interface_changed || val != old_settings.bind_address_ipv4)) {
        ip_cache_->invalidate(TR_AF_INET);
        ip_cache_->update_addr(TR_AF_INET);
    }
    if (auto const& val = new_settings.bind_address_ipv6;
        has_ip_protocol(TR_AF_INET6) && (force || interface_changed || val != old_settings.bind_address_ipv6)) {
        ip_cache_->invalidate(TR_AF_INET6);
        ip_cache_->update_addr(TR_AF_INET6);
    }

    bool addr_changed = false;
    if (new_settings.tcp_enabled) {
        if (auto const& val = new_settings.bind_address_ipv4;
            force || interface_changed || port_changed || val != old_settings.bind_address_ipv4) {
            auto const addr = bind_address(TR_AF_INET);
            bound_ipv4_.emplace(
                event_base(),
                addr,
                local_peer_port_,
                settings_.bind_interface,
                &tr_session::onIncomingPeerConnection,
                this);
            addr_changed = true;
        }

        if (auto const& val = new_settings.bind_address_ipv6;
            force || interface_changed || port_changed || val != old_settings.bind_address_ipv6) {
            auto const addr = bind_address(TR_AF_INET6);
            bound_ipv6_.emplace(
                event_base(),
                addr,
                local_peer_port_,
                settings_.bind_interface,
                &tr_session::onIncomingPeerConnection,
                this);
            addr_changed = true;
        }
    } else {
        bound_ipv4_.reset();
        bound_ipv6_.reset();
        addr_changed = true;
    }

    if (interface_changed) {
        // a public port that NAT-PMP mapped on the old binding is gone
        advertised_peer_port_ = local_peer_port_;
    }

    if (auto const& val = new_settings.port_forwarding_enabled; force || val != old_settings.port_forwarding_enabled) {
        tr_sessionSetPortForwardingEnabled(this, val);
    }

    if (interface_changed) {
        port_forwarding_->bind_interface_changed();
        // the starts must not use these IDs, nor may a request
        // still waiting for one leave from the new address
        announcer_udp_->reset_connections();
    } else if (port_changed) {
        port_forwarding_->local_port_changed();
    }

    bool const udp_core_rebuilt = !udp_core_ || force || addr_changed || interface_changed || port_changed || utp_changed;
    if (udp_core_rebuilt) {
        // DHT uses the core's sockets, and libdht is process-global: the old
        // DHT must uninit before the new one inits, so it goes first.
        dht_.reset();
        // the old core must release the port before the new one binds it
        udp_core_.reset();
        udp_core_ = std::make_unique<tr_session::tr_udp_core>(*this, udpPort());
    }

    // Sends out announce messages with advertisedPeerPort(), so this
    // section needs to happen here after the peer port settings changes
    if (auto const& val = new_settings.lpd_enabled; force || interface_changed || val != old_settings.lpd_enabled) {
        restart_lpd();
    }

    // a "blocked" binding refuses the DHT's sockets, but not the system
    // resolver its bootstrap lookups use, so don't create one
    if (!new_settings.dht_enabled || tr_net_interface_is_blocked(new_settings.bind_interface)) {
        dht_.reset();
    } else if (!dht_) {
        dht_ = tr_dht::create(*dht_mediator_, advertisedPeerPort(), udp_core_->socket4(), udp_core_->socket6());
    }
}

void tr_session::restart_lpd()
{
    lpd_.reset();
    lpd_source_addr_ = source_address(TR_AF_INET);

    // a "blocked" binding would refuse LPD's sockets, so don't try
    if (settings_.lpd_enabled && !tr_net_interface_is_blocked(settings_.bind_interface)) {
        lpd_ = tr_lpd::create(*lpd_mediator_, event_base());
    }
}

void tr_sessionSet(tr_session* session, tr::Settings const& settings)
{
    // do the work in the session thread
    auto done_promise = std::promise<void>{};
    auto done_future = done_promise.get_future();
    session->run_in_session_thread([&session, &settings, &done_promise] {
        session->setSettings(settings, false);
        done_promise.set_value();
    });
    done_future.wait();
}

// ---

std::string tr::SessionSettings::get_default_download_dir()
{
    return tr::platform::get_download_dir();
}

void tr::SessionSettings::fixup_from_preferred_transports() noexcept
{
    utp_enabled = false;
    tcp_enabled = false;
    for (auto const& transport : preferred_transports) {
        switch (transport) {
        case tr_transport_protocol::UTP:
            utp_enabled = true;
            break;
        case tr_transport_protocol::TCP:
            tcp_enabled = true;
            break;
        default:
            break;
        }
    }
}

void tr::SessionSettings::fixup_to_preferred_transports()
{
    if (!utp_enabled) {
        auto const [first, last] = std::ranges::remove(preferred_transports, tr_transport_protocol::UTP);
        preferred_transports.erase(first, last);
    } else if (std::ranges::find(preferred_transports, tr_transport_protocol::UTP) == std::ranges::end(preferred_transports)) {
        TR_ASSERT(std::size(preferred_transports) < preferred_transports.max_size());
        preferred_transports.emplace(std::begin(preferred_transports), tr_transport_protocol::UTP);
    }

    if (!tcp_enabled) {
        auto const [first, last] = std::ranges::remove(preferred_transports, tr_transport_protocol::TCP);
        preferred_transports.erase(first, last);
    } else if (std::ranges::find(preferred_transports, tr_transport_protocol::TCP) == std::ranges::end(preferred_transports)) {
        TR_ASSERT(std::size(preferred_transports) < preferred_transports.max_size());
        preferred_transports.emplace_back(tr_transport_protocol::TCP);
    }
}

// ---

void tr_sessionSetDownloadDir(tr_session* session, std::string_view const dir)
{
    TR_ASSERT(session != nullptr);

    session->setDownloadDir(dir);
}

std::string tr_sessionGetDownloadDir(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->downloadDir();
}

std::string tr_sessionGetConfigDir(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->configDir();
}

bool tr_sessionConfigDirIsContended(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->configDirIsContended();
}

// ---

void tr_sessionSetIncompleteFileNamingEnabled(tr_session* const session, bool const enabled)
{
    TR_ASSERT(session != nullptr);

    {
        auto const lock = session->unique_lock();
        session->settings_.is_incomplete_file_naming_enabled = enabled;
    }
    session->run_in_session_thread([session] { session->invalidate_storage_descriptors(); });
}

bool tr_sessionIsIncompleteFileNamingEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->isIncompleteFileNamingEnabled();
}

// ---

void tr_sessionSetIncompleteDir(tr_session* session, std::string_view const dir)
{
    TR_ASSERT(session != nullptr);

    session->setIncompleteDir(dir);
}

std::string tr_sessionGetIncompleteDir(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->incompleteDir();
}

void tr_sessionSetIncompleteDirEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    session->useIncompleteDir(enabled);
}

bool tr_sessionIsIncompleteDirEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->useIncompleteDir();
}

// --- Peer Port

void tr_sessionSetPeerPort(tr_session* session, uint16_t hport)
{
    TR_ASSERT(session != nullptr);

    if (auto const port = tr_port::from_host(hport); port != session->localPeerPort()) {
        session->run_in_session_thread([session, port] {
            auto settings = session->settings_;
            settings.peer_port = port;
            session->setSettings(std::move(settings), false);
        });
    }
}

uint16_t tr_sessionGetPeerPort(tr_session const* session)
{
    return session != nullptr ? session->localPeerPort().host() : 0U;
}

uint16_t tr_sessionSetPeerPortRandom(tr_session* session)
{
    auto const p = session->randomPort();
    tr_sessionSetPeerPort(session, p.host());
    return p.host();
}

void tr_sessionSetPeerPortRandomOnStart(tr_session* session, bool random)
{
    TR_ASSERT(session != nullptr);

    session->settings_.peer_port_random_on_start = random;
}

bool tr_sessionGetPeerPortRandomOnStart(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->isPortRandom();
}

tr_port_forwarding_state tr_sessionGetPortForwarding(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->port_forwarding_->state();
}

void tr_session::onAdvertisedPeerPortChanged()
{
    for (auto* const tor : torrents()) {
        tr_torrentChangeMyPort(tor);
    }
}

// ---

void tr_sessionSetRatioLimited(tr_session* session, bool is_limited)
{
    TR_ASSERT(session != nullptr);

    session->settings_.ratio_limit_enabled = is_limited;
}

void tr_sessionSetRatioLimit(tr_session* session, double desired_ratio)
{
    TR_ASSERT(session != nullptr);

    session->settings_.ratio_limit = desired_ratio;
}

bool tr_sessionIsRatioLimited(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->isRatioLimited();
}

double tr_sessionGetRatioLimit(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->desiredRatio();
}

// ---

void tr_sessionSetIdleLimited(tr_session* session, bool is_limited)
{
    TR_ASSERT(session != nullptr);

    session->settings_.idle_seeding_limit_enabled = is_limited;
}

void tr_sessionSetIdleLimit(tr_session* session, uint16_t idle_minutes)
{
    TR_ASSERT(session != nullptr);

    session->settings_.idle_seeding_limit_minutes = idle_minutes;
}

bool tr_sessionIsIdleLimited(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->isIdleLimited();
}

uint16_t tr_sessionGetIdleLimit(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->idleLimitMinutes();
}

// --- Speed limits

std::optional<Speed> tr_session::active_speed_limit(tr_direction dir) const noexcept
{
    if (tr_sessionUsesAltSpeed(this)) {
        return alt_speeds_.speed_limit(dir);
    }

    if (is_speed_limited(dir)) {
        return speed_limit(dir);
    }

    return {};
}

time_t tr_session::AltSpeedMediator::time()
{
    return tr_time();
}

void tr_session::AltSpeedMediator::is_active_changed(bool is_active, tr_session_alt_speeds::ChangeReason reason)
{
    auto const in_session_thread = [session = &session_, is_active, reason] {
        session->update_bandwidth(tr_direction::Up);
        session->update_bandwidth(tr_direction::Down);

        if (session->alt_speed_active_changed_func_) {
            session->alt_speed_active_changed_func_(is_active, reason == tr_session_alt_speeds::ChangeReason::User);
        }
    };

    session_.run_in_session_thread(in_session_thread);
}

// --- Session primary speed limits

void tr_sessionSetSpeedLimit_KBps(tr_session* const session, tr_direction const dir, size_t const limit_kbyps)
{
    TR_ASSERT(session != nullptr);
    session->set_speed_limit(dir, Speed{ limit_kbyps, Speed::Units::KByps });
}

size_t tr_sessionGetSpeedLimit_KBps(tr_session const* session, tr_direction dir)
{
    TR_ASSERT(session != nullptr);
    return static_cast<size_t>(session->speed_limit(dir).count(Speed::Units::KByps));
}

void tr_sessionLimitSpeed(tr_session* session, tr_direction const dir, bool limited)
{
    TR_ASSERT(session != nullptr);

    if (dir == tr_direction::Down) {
        session->settings_.speed_limit_down_enabled = limited;
    } else {
        session->settings_.speed_limit_up_enabled = limited;
    }

    session->update_bandwidth(dir);
}

bool tr_sessionIsSpeedLimited(tr_session const* session, tr_direction const dir)
{
    TR_ASSERT(session != nullptr);
    return session->is_speed_limited(dir);
}

// --- Session alt speed limits

void tr_sessionSetAltSpeed_KBps(tr_session* const session, tr_direction const dir, size_t const limit_kbyps)
{
    TR_ASSERT(session != nullptr);
    session->alt_speeds_.set_speed_limit(dir, Speed{ limit_kbyps, Speed::Units::KByps });
    session->update_bandwidth(dir);
}

size_t tr_sessionGetAltSpeed_KBps(tr_session const* session, tr_direction dir)
{
    TR_ASSERT(session != nullptr);
    return static_cast<size_t>(session->alt_speeds_.speed_limit(dir).count(Speed::Units::KByps));
}

void tr_sessionUseAltSpeedTime(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    session->alt_speeds_.set_scheduler_enabled(enabled);
}

bool tr_sessionUsesAltSpeedTime(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->alt_speeds_.is_scheduler_enabled();
}

void tr_sessionSetAltSpeedBegin(tr_session* session, size_t minutes_since_midnight)
{
    TR_ASSERT(session != nullptr);

    session->alt_speeds_.set_start_minute(minutes_since_midnight);
}

size_t tr_sessionGetAltSpeedBegin(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->alt_speeds_.start_minute();
}
void tr_sessionSetAltSpeedEnd(tr_session* session, size_t minutes_since_midnight)
{
    TR_ASSERT(session != nullptr);

    session->alt_speeds_.set_end_minute(minutes_since_midnight);
}

size_t tr_sessionGetAltSpeedEnd(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->alt_speeds_.end_minute();
}

void tr_sessionSetAltSpeedDay(tr_session* session, tr_sched_day days)
{
    TR_ASSERT(session != nullptr);

    session->alt_speeds_.set_weekdays(days);
}

tr_sched_day tr_sessionGetAltSpeedDay(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->alt_speeds_.weekdays();
}

void tr_sessionUseAltSpeed(tr_session* session, bool enabled)
{
    session->alt_speeds_.set_active(enabled, tr_session_alt_speeds::ChangeReason::User);
}

bool tr_sessionUsesAltSpeed(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->alt_speeds_.is_active();
}

void tr_sessionSetAltSpeedFunc(tr_session* session, tr_altSpeedFunc func)
{
    TR_ASSERT(session != nullptr);

    session->alt_speed_active_changed_func_ = std::move(func);
}

// ---

void tr_sessionSetPeerLimit(tr_session* session, uint16_t max_global_peers)
{
    TR_ASSERT(session != nullptr);

    session->settings_.peer_limit_global = max_global_peers;
}

uint16_t tr_sessionGetPeerLimit(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->peerLimit();
}

void tr_sessionSetPeerLimitPerTorrent(tr_session* session, uint16_t max_peers)
{
    TR_ASSERT(session != nullptr);

    session->settings_.peer_limit_per_torrent = max_peers;
}

uint16_t tr_sessionGetPeerLimitPerTorrent(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->peerLimitPerTorrent();
}

// ---

void tr_sessionSetPaused(tr_session* session, bool is_paused)
{
    TR_ASSERT(session != nullptr);

    session->settings_.should_start_added_torrents = !is_paused;
}

bool tr_sessionGetPaused(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->shouldPauseAddedTorrents();
}

bool tr_sessionGetDeleteSource(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->shouldDeleteSource();
}

void tr_sessionSetDeleteSource(tr_session* session, bool delete_source)
{
    TR_ASSERT(session != nullptr);

    session->settings_.should_delete_source_torrents = delete_source;
}

// ---

double tr_sessionGetRawSpeed_KBps(tr_session const* session, tr_direction dir)
{
    if (session != nullptr) {
        return session->top_bandwidth_.get_raw_speed(0, dir).count(Speed::Units::KByps);
    }

    return {};
}

tr::LocalData::Marshal tr_session::local_data_marshal()
{
    // Completions change torrent state, which clients read from
    // their own threads while holding the session lock.
    return [this](std::function<void()> fn) {
        queue_session_thread([this, fn = std::move(fn)] {
            auto const lock = unique_lock();
            fn();
            resume_deferred_requests();
        });
    };
}

tr::LocalData::DescriptorProvider tr_session::storage_descriptor_provider()
{
    return [this](tr_torrent_id_t const id) -> std::shared_ptr<tr::StorageDescriptor const> {
        auto const* const tor = torrents_.get(id);
        return tor != nullptr ? tor->storage_descriptor() : nullptr;
    };
}

void tr_session::closeImplPart1(std::promise<void>* const closed_promise, std::chrono::milliseconds const tracker_wait)
{
    close_phase_ = tr_close_phase::Quiescing;

    // close the low-hanging fruit that can be closed immediately w/o consequences
    utp_timer.reset();
    save_timer_.reset();
    queue_timer_.reset();
    now_timer_.reset();
    // before rpc_server_: ~Updater answers pending blocklist_update requests,
    // and answering one from an HTTP client writes to an evhttp request that rpc_server_ owns.
    blocklist_updater_.reset();
    rpc_server_.reset();
    dht_.reset();
    lpd_.reset();

    port_forwarding_.reset();
    bound_ipv6_.reset();
    bound_ipv4_.reset();

    if (mayWriteConfigDir()) {
        torrent_queue().to_file(unique_lock());
        save_bandwidth_groups_if_dirty();
    }

    // Stop every torrent now, so that no more blocks arrive to be written.
    // Each saves its resume file once its own writes in flight have landed,
    // so another torrent's long move can't hold that save back.
    {
        auto const lock = unique_lock();
        for (auto* const tor : torrents_.get_all()) {
            tor->stop_now();
        }

        // Queued reads have nobody left to answer. Everything else finishes.
        local_data.begin_shutdown();
    }
    close_phase_ = tr_close_phase::DrainingDisk;

    // Save the stats now and again at the end, so that nothing
    // is lost if the process ends during the wait for the trackers.
    collect_files_created();
    stats().save();

    // The trackers hear "stopped" while the disk IO drains.
    // This also stops scraping.
    this->announcer_->startShutdown();
    // ...since global_ip_cache_ relies on web_ to update global addresses,
    // we tell it to stop updating before web_ starts to refuse new requests.
    // But we keep it intact for now, so that udp_core_ can continue.
    this->ip_cache_->try_shutdown();
    // ...and now that those are done, tell web_ that we're shutting
    // down soon. This leaves the `event=stopped` going but refuses any
    // new tasks.
    this->web_->startShutdown(tracker_wait);

    // recycle the now-unused save_timer_ if shutdown needs to poll for disk or trackers
    TR_ASSERT(!save_timer_);
    auto const now = std::chrono::steady_clock::now();
    close_tracker_deadline_ = now + tracker_wait;
    next_slow_close_log_ = now + SlowCloseLogInterval;
    queue_session_thread([this, closed_promise] { closeImplPart2(closed_promise); });
}

void tr_session::closeImplPart2(std::promise<void>* const closed_promise)
{
    auto const retry_later = [this, closed_promise] {
        if (!save_timer_) {
            save_timer_ = timerMaker().create([this, closed_promise] { closeImplPart2(closed_promise); });
        }
        save_timer_->start_single_shot(50ms);
    };

    auto const [n_sent, n_answered] = announcer_->stopsSentAndAnswered();
    close_stops_sent_ = n_sent;
    close_stops_answered_ = n_answered;

    // The disk IO gets as long as it takes. A torrent's files would
    // otherwise be left with blocks that its resume file doesn't list.
    if (close_phase_ == tr_close_phase::DrainingDisk) {
        // A download whose last piece has just landed is done. See to it
        // here: the peer manager's pulse comes round too seldom to be
        // counted on before the disk is idle, and the next session finds
        // a seed from the start, with nothing left to notice.
        do_idle_work();

        if (!local_data.try_finish_shutdown()) {
            log_slow_close();
            announcer_->upkeep();
            retry_later();
            return;
        }

        close_phase_ = tr_close_phase::Finalizing;
        for (auto* const tor : torrents_.get_all()) {
            tr_torrentFreeInSessionThread(tor);
        }
    }

    // try to keep web_ and the UDP announcer alive long enough to send out
    // all the &event=stopped tracker announces.
    // also wait for all ip cache updates to finish so that web_ can
    // safely destruct.
    if ((!web_->is_idle() || !announcer_udp_->is_idle() || !ip_cache_->try_shutdown()) &&
        std::chrono::steady_clock::now() < close_tracker_deadline_.load()) {
        close_phase_ = tr_close_phase::WaitingTrackers;
        announcer_->upkeep();
        retry_later();
        return;
    }

    close_phase_ = tr_close_phase::TearingDown;
    save_timer_.reset();

    this->announcer_.reset();
    this->announcer_udp_.reset();

    collect_files_created();
    stats().save();
    peer_mgr_.reset();
    open_files_->close_all();
    tr_utp_close(this);
    this->udp_core_.reset();

    // tada we are done!
    closed_promise->set_value();
}

void tr_session::log_slow_close()
{
    auto const now = std::chrono::steady_clock::now();
    if (now < next_slow_close_log_) {
        return;
    }
    next_slow_close_log_ = now + SlowCloseLogInterval;

    using Kind = tr_disk_activity::Op::Kind;
    auto const activity = local_data.activity();
    for (auto const& op : activity.in_flight) {
        switch (op.kind) {
        case Kind::Write:
            tr_logAddWarn(
                fmt::format(fmt::runtime(_("Still writing '{name}' before shutting down")), fmt::arg("name", op.torrent_name)));
            break;
        case Kind::Move:
            // no counts before the first file, or while the old location is cleared
            if (op.total == 0U) {
                tr_logAddWarn(
                    fmt::format(
                        fmt::runtime(_("Still moving '{name}' to '{path}' before shutting down")),
                        fmt::arg("name", op.torrent_name),
                        fmt::arg("path", op.destination)));
                break;
            }
            tr_logAddWarn(
                fmt::format(
                    fmt::runtime(
                        _("Still moving '{name}' to '{path}' before shutting down: "
                          "file {file} of {files}, {done} of {total} bytes")),
                    fmt::arg("name", op.torrent_name),
                    fmt::arg("path", op.destination),
                    fmt::arg("file", op.file_index + 1U),
                    fmt::arg("files", op.file_count),
                    fmt::arg("done", op.done),
                    fmt::arg("total", op.total)));
            break;
        case Kind::Remove:
            tr_logAddWarn(
                fmt::format(
                    fmt::runtime(_("Still removing '{name}' before shutting down: {done} of {total} files")),
                    fmt::arg("name", op.torrent_name),
                    fmt::arg("done", op.done),
                    fmt::arg("total", op.total)));
            break;
        case Kind::Rename:
            tr_logAddWarn(
                fmt::format(
                    fmt::runtime(_("Still renaming '{path}' to '{new_name}' in '{name}' before shutting down")),
                    fmt::arg("path", op.file_name),
                    fmt::arg("new_name", op.destination),
                    fmt::arg("name", op.torrent_name)));
            break;
        case Kind::Close:
            tr_logAddWarn(_("Still closing files before shutting down"));
            break;
        }
    }

    if (activity.queued_write_bytes != 0U || activity.queued_admin_count != 0U) {
        tr_logAddWarn(
            fmt::format(
                fmt::runtime(
                    _("Still waiting before shutting down: {bytes} bytes to write, and {count} "
                      "moves, removals, and renames")),
                fmt::arg("bytes", activity.queued_write_bytes),
                fmt::arg("count", activity.queued_admin_count)));
    }
}

tr_disk_activity tr_session::disk_activity() const
{
    auto activity = local_data.activity();
    activity.phase = close_phase_;
    if (activity.phase == tr_close_phase::None) {
        return activity;
    }

    auto const n_sent = close_stops_sent_.load();
    activity.trackers_total = n_sent;
    activity.trackers_pending = n_sent - std::min(n_sent, close_stops_answered_.load());
    auto const time_left = close_tracker_deadline_.load() - std::chrono::steady_clock::now();
    activity.trackers_time_left = std::max(std::chrono::seconds{}, std::chrono::ceil<std::chrono::seconds>(time_left));
    return activity;
}

tr_disk_activity tr_sessionGetDiskActivity(tr_session const* const session)
{
    TR_ASSERT(session != nullptr);

    return session->disk_activity();
}

void tr_sessionClose(
    tr_session* session,
    double const timeout_secs,
    std::function<void(tr_disk_activity const&)> const& on_progress)
{
    TR_PROFILE_SCOPE("session.close");
    TR_ASSERT(session != nullptr);
    TR_ASSERT(!session->am_in_session_thread());

    tr_logAddInfo(
        fmt::format(
            "{appname} version {version} shutting down",
            fmt::arg("appname", TR_PROJ_APPNAME_TITLECASE),
            fmt::arg("version", LONG_VERSION_STRING)));

    auto closed_promise = std::promise<void>{};
    auto closed_future = closed_promise.get_future();
    auto const tracker_wait = std::chrono::milliseconds{ static_cast<int64_t>(timeout_secs * 1000.0) };
    session->run_in_session_thread(
        [&closed_promise, tracker_wait, session] { session->closeImplPart1(&closed_promise, tracker_wait); });

    static auto constexpr ProgressInterval = 500ms;
    while (on_progress && closed_future.wait_for(ProgressInterval) != std::future_status::ready) {
        on_progress(session->disk_activity());
    }
    closed_future.wait();

    delete session;
}

namespace
{
namespace load_torrents_helpers
{
[[nodiscard]] auto get_remaining_files(std::string_view folder, std::vector<std::string>& queue_order)
{
    auto files = tr_sys_dir_get_files(folder);
    auto ret = std::vector<std::string>{};
    ret.reserve(std::size(files));
    std::ranges::sort(queue_order);
    std::ranges::sort(files);

    std::ranges::set_difference(files, queue_order, std::back_inserter(ret));

    // Read .torrent first if somehow a .magnet of the same hash exists
    // Example of possible cause: https://github.com/transmission/transmission/issues/5007
    std::ranges::stable_partition(ret, [](std::string_view name) { return name.ends_with(".torrent"sv); });

    return ret;
}

void session_load_torrents(tr_session* session, tr_torrent_builder* builder, std::promise<size_t>* loaded_promise)
{
    auto n_torrents = size_t{};
    auto const& folder = session->torrentDir();

    auto load_func = [&folder, &n_torrents, builder, buf = std::vector<char>{}](std::string_view name) mutable {
        auto error = tr_error{};
        if (name.ends_with(".torrent"sv)) {
            auto const path = tr_pathbuf{ folder, '/', name };
            if (builder->set_metainfo_from_file(path.sv(), &error) && tr_torrentNew(builder, nullptr) != nullptr) {
                ++n_torrents;
            }
        } else if (name.ends_with(".magnet"sv)) {
            auto const path = tr_pathbuf{ folder, '/', name };
            if (tr_file_read(path, buf, &error) &&
                builder->set_metainfo_from_magnet_link(std::string_view{ std::data(buf), std::size(buf) }, &error) &&
                tr_torrentNew(builder, nullptr) != nullptr) {
                ++n_torrents;
            }
        }

        if (error) {
            tr_logAddWarn(
                fmt::format(
                    "Couldn't load torrent file '{name}': {errmsg} ({errno})",
                    fmt::arg("name", name),
                    fmt::arg("errmsg", error.message()),
                    fmt::arg("errno", error.code())));
        }
    };

    auto queue_order = session->torrent_queue().from_file();
    for (auto const& filename : queue_order) {
        load_func(filename);
    }
    for (auto const& filename : get_remaining_files(folder, queue_order)) {
        load_func(filename);
    }

    if (n_torrents != 0U) {
        tr_logAddInfo(fmt::format("Torrents loaded: {count}", fmt::arg("count", n_torrents)));
    }

    session->setTorrentsLoadedTime();
    loaded_promise->set_value(n_torrents);
}
} // namespace load_torrents_helpers
} // namespace

size_t tr_sessionLoadTorrents(tr_session* session, tr_torrent_builder* builder)
{
    using namespace load_torrents_helpers;

    auto loaded_promise = std::promise<size_t>{};
    auto loaded_future = loaded_promise.get_future();

    session->run_in_session_thread(session_load_torrents, session, builder, &loaded_promise);
    loaded_future.wait();
    auto const n_torrents = loaded_future.get();
    return n_torrents;
}

std::vector<tr_torrent*> tr_sessionGetAllTorrents(tr_session* session)
{
    auto const& torrents = session->torrents();
    return { std::begin(torrents), std::end(torrents) };
}

// ---

void tr_sessionSetPexEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    session->settings_.pex_enabled = enabled;
}

bool tr_sessionIsPexEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->allows_pex();
}

bool tr_sessionIsDHTEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->allowsDHT();
}

void tr_sessionSetDHTEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    if (enabled != session->allowsDHT()) {
        session->run_in_session_thread([session, enabled] {
            auto settings = session->settings_;
            settings.dht_enabled = enabled;
            session->setSettings(std::move(settings), false);
        });
    }
}

// ---

bool tr_session::allowsUTP() const noexcept
{
#ifdef WITH_UTP
    return settings_.utp_enabled;
#else
    return false;
#endif
}

bool tr_sessionIsUTPEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->allowsUTP();
}

void tr_sessionSetUTPEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    if (enabled == session->allowsUTP()) {
        return;
    }

    session->run_in_session_thread([session, enabled] {
        auto settings = session->settings_;
        settings.utp_enabled = enabled;
        settings.fixup_to_preferred_transports();
        session->setSettings(std::move(settings), false);
    });
}

void tr_sessionSetLPDEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    if (enabled != session->allowsLPD()) {
        session->run_in_session_thread([session, enabled] {
            auto settings = session->settings_;
            settings.lpd_enabled = enabled;
            session->setSettings(std::move(settings), false);
        });
    }
}

bool tr_sessionIsLPDEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->allowsLPD();
}

std::string tr_sessionGetBindInterface(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    if (session == nullptr) {
        return {};
    }

    // callable from any thread, e.g. a GUI's main thread
    auto const lock = session->unique_lock();
    return session->bind_interface();
}

void tr_sessionSetBindInterface(tr_session* session, std::string_view bind_interface)
{
    TR_ASSERT(session != nullptr);

    session->run_in_session_thread([session, bind_interface = std::string{ tr_strv_strip(bind_interface) }] {
        auto settings = session->settings_;
        settings.bind_interface = bind_interface;
        session->setSettings(std::move(settings), false);
    });
}

// ---

void tr_sessionSetCompleteVerifyEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    session->settings_.torrent_complete_verify_enabled = enabled;
}

// ---

void tr_session::setDefaultTrackers(std::string_view trackers)
{
    auto const oldval = default_trackers_;

    settings_.default_trackers_str = trackers;
    default_trackers_.parse(trackers);

    // if the list changed, update all the public torrents
    if (default_trackers_ != oldval) {
        for (auto* const tor : torrents()) {
            if (tor->is_public()) {
                announcer_->resetTorrent(tor);
            }
        }
    }
}

// ---

tr_bandwidth& tr_session::getBandwidthGroup(std::string_view name)
{
    // The caller may change the group.
    bandwidth_groups_dirty_ = true;

    auto& groups = this->bandwidth_groups_;

    for (auto const& [group_name, group] : groups) {
        if (group_name == name) {
            return *group;
        }
    }

    auto& [group_name, group] = groups.emplace_back(name, std::make_unique<tr_bandwidth>(&top_bandwidth_, true));
    return *group;
}

// ---

void tr_sessionSetPortForwardingEnabled(tr_session* session, bool enabled)
{
    session->run_in_session_thread([session, enabled] {
        session->settings_.port_forwarding_enabled = enabled;
        session->port_forwarding_->set_enabled(enabled);
    });
}

bool tr_sessionIsPortForwardingEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->port_forwarding_->is_enabled();
}

// ---

void tr_sessionReloadBlocklists(tr_session* session)
{
    session->blocklists_.load(session->blocklist_dir_, session->blocklist_enabled());
}

size_t tr_blocklistGetRuleCount(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->blocklists_.num_rules();
}

bool tr_blocklistIsEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->blocklist_enabled();
}

void tr_blocklistSetEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    session->set_blocklist_enabled(enabled);
}

bool tr_blocklistExists(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->blocklists_.num_lists() > 0U;
}

std::optional<size_t> tr_blocklistSetContent(tr_session* session, std::string_view const content_filename)
{
    auto const lock = session->unique_lock();
    return session->blocklists_.update_primary_blocklist(content_filename, session->blocklist_enabled());
}

void tr_blocklistSetURL(tr_session* session, std::string_view const url)
{
    session->setBlocklistUrl(url);
}

std::string tr_blocklistGetURL(tr_session const* session)
{
    return session->blocklistUrl();
}

// ---

void tr_session::setRpcWhitelist(std::string_view whitelist) const
{
    this->rpc_server_->set_whitelist(whitelist);
}

void tr_session::useRpcWhitelist(bool enabled) const
{
    this->rpc_server_->set_whitelist_enabled(enabled);
}

bool tr_session::useRpcWhitelist() const
{
    return this->rpc_server_->is_whitelist_enabled();
}

size_t tr_session::get_anti_brute_force_limit() const
{
    return rpc_server_->get_anti_brute_force_limit();
}

void tr_session::set_anti_brute_force_limit(size_t const limit)
{
    rpc_server_->set_anti_brute_force_limit(limit);
}

bool tr_session::is_anti_brute_force_enabled() const
{
    return rpc_server_->is_anti_brute_force_enabled();
}

void tr_session::set_anti_brute_force_enabled(bool const enabled)
{
    rpc_server_->set_anti_brute_force_enabled(enabled);
}

size_t tr_session::get_max_request_body_size() const noexcept
{
    return rpc_server_->get_max_request_body_size();
}

void tr_session::set_max_request_body_size(size_t const max_request_body_size)
{
    rpc_server_->set_max_request_body_size(max_request_body_size);
}

void tr_sessionSetRPCEnabled(tr_session* session, bool is_enabled)
{
    TR_ASSERT(session != nullptr);

    session->rpc_server_->set_enabled(is_enabled);
}

bool tr_sessionIsRPCEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->rpc_server_->is_enabled();
}

void tr_sessionSetRPCPort(tr_session* session, uint16_t hport)
{
    TR_ASSERT(session != nullptr);

    if (session->rpc_server_) {
        session->rpc_server_->set_port(tr_port::from_host(hport));
    }
}

uint16_t tr_sessionGetRPCPort(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->rpc_server_ ? session->rpc_server_->port().host() : uint16_t{};
}

void tr_sessionSetRPCCallback(tr_session* session, tr_rpc_func func)
{
    TR_ASSERT(session != nullptr);

    auto const lock = session->unique_lock();
    session->rpc_func_ = std::move(func);
}

void tr_sessionSetRPCWhitelist(tr_session* session, std::string_view const whitelist)
{
    TR_ASSERT(session != nullptr);

    session->setRpcWhitelist(whitelist);
}

std::string tr_sessionGetRPCWhitelist(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->rpc_server_->whitelist();
}

void tr_sessionSetRPCWhitelistEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    session->useRpcWhitelist(enabled);
}

bool tr_sessionGetRPCWhitelistEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->useRpcWhitelist();
}

void tr_sessionSetRPCPassword(tr_session* session, std::string_view const password)
{
    TR_ASSERT(session != nullptr);

    session->rpc_server_->set_password(password);
}

std::string tr_sessionGetRPCPassword(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->rpc_server_->get_salted_password();
}

void tr_sessionSetRPCUsername(tr_session* session, std::string_view const username)
{
    TR_ASSERT(session != nullptr);

    session->rpc_server_->set_username(std::string{ username });
}

std::string tr_sessionGetRPCUsername(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->rpc_server_->username();
}

void tr_sessionSetRPCPasswordEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);

    session->rpc_server_->set_password_enabled(enabled);
}

bool tr_sessionIsRPCPasswordEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->rpc_server_->is_password_enabled();
}

// ---

void tr_sessionSetScriptEnabled(tr_session* session, TrScript type, bool enabled)
{
    TR_ASSERT(session != nullptr);
    TR_ASSERT(type < TR_SCRIPT_N_TYPES);

    session->useScript(type, enabled);
}

bool tr_sessionIsScriptEnabled(tr_session const* session, TrScript type)
{
    TR_ASSERT(session != nullptr);
    TR_ASSERT(type < TR_SCRIPT_N_TYPES);

    return session->useScript(type);
}

void tr_sessionSetScript(tr_session* session, TrScript type, std::string_view const script)
{
    TR_ASSERT(session != nullptr);
    TR_ASSERT(type < TR_SCRIPT_N_TYPES);

    session->setScript(type, script);
}

std::string tr_sessionGetScript(tr_session const* const session, TrScript const type)
{
    TR_ASSERT(session != nullptr);
    TR_ASSERT(type < TR_SCRIPT_N_TYPES);

    return session->script(type);
}

// ---

void tr_sessionSetQueueSize(tr_session* session, tr_direction dir, size_t max_simultaneous_torrents)
{
    TR_ASSERT(session != nullptr);

    if (dir == tr_direction::Down) {
        session->settings_.download_queue_size = max_simultaneous_torrents;
    } else {
        session->settings_.seed_queue_size = max_simultaneous_torrents;
    }
}

size_t tr_sessionGetQueueSize(tr_session const* session, tr_direction dir)
{
    TR_ASSERT(session != nullptr);

    return session->queueSize(dir);
}

void tr_sessionSetQueueEnabled(tr_session* session, tr_direction dir, bool do_limit_simultaneous_torrents)
{
    TR_ASSERT(session != nullptr);

    if (dir == tr_direction::Down) {
        session->settings_.download_queue_enabled = do_limit_simultaneous_torrents;
    } else {
        session->settings_.seed_queue_enabled = do_limit_simultaneous_torrents;
    }
}

bool tr_sessionGetQueueEnabled(tr_session const* session, tr_direction dir)
{
    TR_ASSERT(session != nullptr);
    return session->queueEnabled(dir);
}

void tr_sessionSetQueueStalledMinutes(tr_session* session, size_t minutes)
{
    TR_ASSERT(session != nullptr);
    TR_ASSERT(minutes > 0);

    session->settings_.queue_stalled_minutes = minutes;
}

void tr_sessionSetQueueStalledEnabled(tr_session* session, bool is_enabled)
{
    TR_ASSERT(session != nullptr);

    session->settings_.queue_stalled_enabled = is_enabled;
}

bool tr_sessionGetQueueStalledEnabled(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->queueStalledEnabled();
}

size_t tr_sessionGetQueueStalledMinutes(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    return session->queueStalledMinutes();
}

// ---

void tr_session::update_active_request_count(size_t const previous, size_t const current) noexcept
{
    TR_ASSERT(active_request_count_ >= previous);
    active_request_count_ = active_request_count_ - previous + current;

    // From the last request draining to the next one sent. It starts only
    // on a drop to zero, so the wait before the first request isn't a stall.
    static auto no_requests = tr::profile::Interval{ "stall.no_requests_outstanding" };
    if (active_request_count_ == 0U && previous > current) {
        no_requests.start();
    } else if (active_request_count_ > 0U) {
        no_requests.stop();
    }
}

void tr_session::defer_requests(tr_torrent_id_t const id)
{
    auto& ids = deferred_request_torrents_;
    if (auto const iter = std::ranges::lower_bound(ids, id); iter == std::end(ids) || *iter != id) {
        ids.insert(iter, id);
    }
}

void tr_session::resume_deferred_requests()
{
    if (std::empty(deferred_request_torrents_) || isClosing()) {
        return;
    }

    // While writes are queued, wait for the refill threshold. A disk that
    // keeps the budget full would otherwise get a pass over the waiting
    // torrents' peers per finished write, and the queued writes keep it
    // busy meanwhile. Once the queue is empty, no later write will free
    // more. With nothing spare, a pass could send no requests.
    auto const spare = spare_request_blocks();
    if (!spare || *spare == 0U || (*spare < request_refill_threshold_blocks() && local_data.has_unheld_writes())) {
        return;
    }

    // Requesters that this refill turns away defer their torrents again.
    auto const torrents = std::exchange(deferred_request_torrents_, {});
    tr_peerMgrRefillRequests(peer_mgr_.get(), torrents);
}

std::optional<size_t> tr_session::spare_request_blocks() const noexcept
{
    if (!local_data.has_workers()) {
        return {};
    }

    auto const budget = effective_write_budget_bytes();
    auto const in_flight = local_data.enqueued_write_bytes() + (uint64_t{ active_request_count_ } * TrBlockSize);
    auto const spare = budget - std::min(budget, in_flight);
    return static_cast<size_t>(spare / TrBlockSize);
}

size_t tr_session::request_refill_threshold_blocks() const noexcept
{
    return static_cast<size_t>(effective_write_budget_bytes() / TrBlockSize / 8U);
}

namespace
{
auto constexpr MiB = uint64_t{ 1024U } * 1024U;
} // namespace

uint64_t tr_session::effective_write_budget_bytes() const noexcept
{
    if (settings_.disk_write_budget_mib == 0U) {
        return automatic_write_budget_;
    }

    static auto constexpr MaxMiB = uint64_t{ std::numeric_limits<size_t>::max() } / MiB;
    return std::min<uint64_t>(settings_.disk_write_budget_mib, MaxMiB) * MiB;
}

uint64_t tr::detail::write_budget_for_memory(std::optional<uint64_t> const memory) noexcept
{
    // A machine that doesn't report its memory is taken for a small one.
    static auto constexpr AssumedMemory = 512U * MiB;

    // A sixteenth of memory keeps the budget and the retained-block
    // cache, at most half the budget, under a tenth of memory together.
    // 64 MiB keeps up with a gigabit link at a half-second request round
    // trip. One MiB is the least the setting itself can ask for.
    return std::clamp(memory.value_or(AssumedMemory) / 16U, MiB, 64U * MiB);
}

void tr_session::invalidate_storage_descriptors()
{
    TR_ASSERT(am_in_session_thread());

    auto const lock = unique_lock();
    for (auto* const tor : torrents_) {
        tor->invalidate_storage_descriptor();
    }
}

// ---

void tr_sessionSetQueueStartCallback(tr_session* session, tr_session_queue_start_func callback)
{
    session->setQueueStartCallback(std::move(callback));
}

void tr_sessionSetRatioLimitHitCallback(tr_session* session, tr_session_ratio_limit_hit_func callback)
{
    session->setRatioLimitHitCallback(std::move(callback));
}

void tr_sessionSetIdleLimitHitCallback(tr_session* session, tr_session_idle_limit_hit_func callback)
{
    session->setIdleLimitHitCallback(std::move(callback));
}

void tr_sessionSetMetadataCallback(tr_session* session, tr_session_metadata_func callback)
{
    session->setMetadataCallback(std::move(callback));
}

void tr_sessionSetCompletenessCallback(tr_session* session, tr_torrent_completeness_func callback)
{
    session->setTorrentCompletenessCallback(std::move(callback));
}

tr_session_stats tr_sessionGetStats(tr_session const* session)
{
    return session->stats().current();
}

tr_session_stats tr_sessionGetCumulativeStats(tr_session const* session)
{
    return session->stats().cumulative();
}

void tr_sessionClearStats(tr_session* session)
{
    auto const lock = session->unique_lock();
    session->stats().clear();
}

// ---

namespace
{
auto constexpr QueueInterval = 1s;
auto constexpr SaveInterval = 360s;

[[nodiscard]] auto makeSubdir(std::string_view const parent, std::string_view const child)
{
    auto dir = fmt::format("{:s}/{:s}"sv, parent, child);
    tr_sys_dir_create(dir, TR_SYS_DIR_CREATE_PARENTS, 0777);
    return dir;
}

[[nodiscard]] auto makeResumeDir(std::string_view config_dir)
{
#if defined(__APPLE__) || defined(_WIN32)
    return makeSubdir(config_dir, "Resume"sv);
#else
    return makeSubdir(config_dir, "resume"sv);
#endif
}

[[nodiscard]] auto makeTorrentDir(std::string_view config_dir)
{
#if defined(__APPLE__) || defined(_WIN32)
    return makeSubdir(config_dir, "Torrents"sv);
#else
    return makeSubdir(config_dir, "torrents"sv);
#endif
}

[[nodiscard]] auto makeBlocklistDir(std::string_view config_dir)
{
    return makeSubdir(config_dir, "blocklists"sv);
}

[[nodiscard]] auto makeConfigDirLock(std::string_view const config_dir)
{
    // A dir has to exist before it can be locked,
    // so create it here rather than wait for the first write.
    tr_sys_dir_create(config_dir, TR_SYS_DIR_CREATE_PARENTS, 0777);
    return tr_config_dir_lock{ config_dir };
}
} // namespace

tr_session::tr_session(std::string_view const config_dir, tr::Settings const& settings, tr_torrent_remove_func func)
    : config_dir_{ config_dir }
    , config_dir_lock_{ makeConfigDirLock(config_dir) }
    , resume_dir_{ makeResumeDir(config_dir) }
    , torrent_dir_{ makeTorrentDir(config_dir) }
    , blocklist_dir_{ makeBlocklistDir(config_dir) }
    , session_thread_{ tr_session_thread::create() }
    , timer_maker_{ std::make_unique<tr::EvTimerMaker>(event_base()) }
    , settings_{ settings }
    , close_phase_{ tr_close_phase::None }
    , session_id_{ tr_time }
    , open_files_{ std::make_unique<tr_open_files>() }
    , port_forwarding_mediator_{ std::make_unique<PortForwardingMediator>(*this) }
    , port_forwarding_{ tr_port_forwarding::create(*port_forwarding_mediator_) }
    , remove_func{ std::move(func) }
    , ip_cache_mediator_{ std::make_unique<IPCacheMediator>(*this) }
    , ip_cache_{ tr_ip_cache::create(*ip_cache_mediator_) }
    , blocklist_mediator_{ std::make_unique<BlocklistMediator>(*this) }
    , blocklist_updater_{ std::make_unique<tr::blocklist::Updater>(*blocklist_mediator_) }
    , peer_mgr_{ tr_peerMgrNew(this), &tr_peerMgrFree }
    , lpd_mediator_{ std::make_unique<LpdMediator>(*this) }
    , announcer_udp_mediator_{ std::make_unique<AnnouncerUdpMediator>(*this) }
    , dht_mediator_{ std::make_unique<DhtMediator>(*this) }
    , announcer_udp_{ tr_announcer_udp::create(*announcer_udp_mediator_) }
    , announcer_{ tr_announcer::create(this, *announcer_udp_) }
    , rpc_server_{ std::make_unique<tr_rpc_server>(this, tr_rpc_server::Settings{ settings }) }
    , now_timer_{ timer_maker_->create([this] { on_now_timer(); }) }
    , automatic_write_budget_{ tr::detail::write_budget_for_memory(tr::platform::get_memory_size()) }
    , queue_timer_{ timer_maker_->create([this] { on_queue_timer(); }) }
    , save_timer_{ timer_maker_->create([this] { on_save_timer(); }) }
    , verifier_{ std::make_unique<tr_verifier>(local_data, *timer_maker_, session_mutex_) }
{
    busy_window_.store(compute_busy_window(), std::memory_order_relaxed);

    now_timer_->start_repeating(1s);
    queue_timer_->start_repeating(QueueInterval);
    save_timer_->start_repeating(SaveInterval);

    // Warn here rather than in each client, and only when locking failed outright.
    // Nobody can then tell whether another session is using the dir.
    // A dir another session holds is a different matter. The caller decides what to do
    // about that (see tr_sessionConfigDirIsContended()).
    if (configDirLockStatus() == tr_config_dir_lock::Status::Unavailable) {
        tr_logAddWarn(
            fmt::format(
                "Couldn't claim '{path}'. If another session is using it, the two will "
                "overwrite each other's settings, resume files and stats.",
                fmt::arg("path", config_dir_)));
    }
}

bool tr_session::isClosing() const noexcept
{
    return close_phase_ != tr_close_phase::None;
}

void tr_session::setTorrentsLoadedTime() noexcept
{
    torrents_loaded_time_ = tr_time();
}

tr_session::~tr_session()
{
    // Stop background callback producers and drain the session thread before
    // member destructors run, so queued callbacks and timers never touch
    // partially destroyed session state.
    web_->stop();
    session_thread_->stop();
}

void tr_session::addIncoming(std::shared_ptr<tr_peer_socket> socket)
{
    tr_peerMgrAddIncoming(peer_mgr_.get(), std::move(socket));
}

void tr_session::addTorrent(tr_torrent* tor)
{
    tor->init_id(torrents().add(tor));
    torrent_queue_.add(tor->id());
    tor->queue_idle_work();

    tr_peerMgrAddTorrent(peer_mgr_.get(), tor);
}

void tr_session::do_idle_work()
{
    auto const lock = unique_lock();
    for (auto const id : std::exchange(idle_work_torrents_, {})) {
        if (auto* const tor = torrents_.get(id); tor != nullptr) {
            tor->do_idle_work();
        }
    }
}

namespace
{
void add_recent_dir(std::vector<std::string>& dirs, std::string_view dir)
{
    if (std::empty(dir)) {
        return;
    }

    std::erase(dirs, dir);

    dirs.emplace(std::begin(dirs), dir);

    if (std::size(dirs) > TrMaxRecentDirs) {
        dirs.resize(TrMaxRecentDirs);
    }
}
} // namespace

void tr_session::add_recent_download_dir(std::string_view dir)
{
    add_recent_dir(settings_.recent_download_paths, dir);
}

void tr_session::add_recent_relocate_dir(std::string_view dir)
{
    add_recent_dir(settings_.recent_relocate_paths, dir);
}
