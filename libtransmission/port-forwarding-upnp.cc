// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include <miniupnpc/miniupnpc.h>
#include <miniupnpc/upnpcommands.h>

#define LIBTRANSMISSION_PORT_FORWARDING_MODULE

#include "libtransmission/constants.h"
#include "libtransmission/log.h"
#include "libtransmission/macros.h"
#include "libtransmission/net.h"
#include "libtransmission/port-forwarding-upnp.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"

#ifndef MINIUPNPC_API_VERSION
#error miniupnpc >= 1.7 is required
#endif

namespace
{
// miniupnpc added named IGD statuses in 2.3.0. Keep supported 2.2.x system builds compatible.
// NOLINTBEGIN(readability-identifier-naming)
#if !defined(UPNP_NO_IGD)
inline constexpr auto UPNP_NO_IGD = 0;
inline constexpr auto UPNP_CONNECTED_IGD = 1;
#if (MINIUPNPC_API_VERSION >= 18)
inline constexpr auto UPNP_PRIVATEIP_IGD = 2;
inline constexpr auto UPNP_DISCONNECTED_IGD = 3;
inline constexpr auto UPNP_UNKNOWN_DEVICE = 4;
#else
inline constexpr auto UPNP_DISCONNECTED_IGD = 2;
inline constexpr auto UPNP_UNKNOWN_DEVICE = 3;
#endif
#endif
// NOLINTEND(readability-identifier-naming)

enum class UpnpState : uint8_t {
    Idle,
    WillDiscover, // next action is upnpDiscover()
    Discovering, // currently discovering and validating an IGD in a worker thread
    WillMap, // next action is UPNP_AddPortMapping()
    WillUnmap, // next action is UPNP_DeletePortMapping()
};

struct UpnpDiscoveryResult {
    UpnpDiscoveryResult() = default;
    UpnpDiscoveryResult(UpnpDiscoveryResult&&) = delete;
    UpnpDiscoveryResult(UpnpDiscoveryResult const&) = delete;
    UpnpDiscoveryResult& operator=(UpnpDiscoveryResult&&) = delete;
    UpnpDiscoveryResult& operator=(UpnpDiscoveryResult const&) = delete;

    ~UpnpDiscoveryResult()
    {
        FreeUPNPUrls(&urls);
    }

    UPNPUrls urls = {};
    IGDdatas data = {};
    std::array<char, TrAddrStrlen> lanaddr = {};
    int error = 0;
    int igd_status = UPNP_NO_IGD;
    bool did_discover_device = false;
};

#ifdef MINIUPNPC_HAS_SOCKET_CALLBACK
// Applies to every network socket that miniupnpc uses on this thread, for as
// long as this object lives: binds it to `bind_interface`, or refuses it if
// that fails or once `is_canceled` is set.
class ScopedSocketPolicy
{
public:
    explicit ScopedSocketPolicy(std::string_view bind_interface, std::atomic<bool> const* is_canceled = nullptr)
        : bind_interface_{ bind_interface }
        , is_canceled_{ is_canceled }
    {
        // a host name would be looked up by the system resolver, which isn't bound
        auto const numeric_hosts_only = !std::empty(bind_interface_);
        upnpSetSocketCallback(&ScopedSocketPolicy::on_socket, this, numeric_hosts_only ? 1 : 0);
    }

    ~ScopedSocketPolicy()
    {
        upnpSetSocketCallback(nullptr, nullptr, 0);
    }

    ScopedSocketPolicy(ScopedSocketPolicy&&) = delete;
    ScopedSocketPolicy(ScopedSocketPolicy const&) = delete;
    ScopedSocketPolicy& operator=(ScopedSocketPolicy&&) = delete;
    ScopedSocketPolicy& operator=(ScopedSocketPolicy const&) = delete;

private:
    // returns 0 to let miniupnpc use the socket
    static int on_socket(intptr_t const sock, int const family, void* const vself)
    {
        auto const* const self = static_cast<ScopedSocketPolicy const*>(vself);
        if (self->is_canceled_ != nullptr && *self->is_canceled_) {
            return -1;
        }

        auto const type = tr_af_to_ip_protocol(family);
        return tr_netSetSocketInterface(static_cast<tr_socket_t>(sock), type, self->bind_interface_) ? 0 : -1;
    }

    std::string bind_interface_;
    std::atomic<bool> const* is_canceled_;
};
#else
// This miniupnpc has no socket callback, so its sockets can't be bound or refused.
class ScopedSocketPolicy
{
public:
    explicit ScopedSocketPolicy(
        [[maybe_unused]] std::string_view bind_interface,
        [[maybe_unused]] std::atomic<bool> const* is_canceled = nullptr)
    {
        TR_ASSERT(std::empty(bind_interface));
    }
};
#endif
} // namespace

struct tr_upnp {
    tr_upnp() = default;
    tr_upnp(tr_upnp&&) = delete;
    tr_upnp(tr_upnp const&) = delete;
    tr_upnp& operator=(tr_upnp&&) = delete;
    tr_upnp& operator=(tr_upnp const&) = delete;

    ~tr_upnp()
    {
        *is_canceled = true;
        FreeUPNPUrls(&urls);
    }

    UPNPUrls urls = {};
    IGDdatas data = {};
    tr_port advertised_port;
    tr_port local_port;
    std::string lanaddr;
    bool isMapped = false;
    UpnpState state = UpnpState::WillDiscover;

    // Used to return discovery and IGD validation from a worker thread
    // to be processed without blocking in tr_upnpPulse().
    // This will be pending while the state is UpnpState::Discovering.
    std::optional<std::future<std::unique_ptr<UpnpDiscoveryResult>>> discover_future;

    // Tells the worker thread, which can outlive this handle, to stop.
    std::shared_ptr<std::atomic<bool>> is_canceled = std::make_shared<std::atomic<bool>>(false);
};

namespace
{
[[nodiscard]] constexpr auto port_fwd_state(UpnpState upnp_state, bool is_mapped)
{
    switch (upnp_state) {
    case UpnpState::WillDiscover:
    case UpnpState::Discovering:
        return TR_PORT_UNMAPPED;

    case UpnpState::WillMap:
        return TR_PORT_MAPPING;

    case UpnpState::WillUnmap:
        return TR_PORT_UNMAPPING;

    case UpnpState::Idle:
        return is_mapped ? TR_PORT_MAPPED : TR_PORT_UNMAPPED;

    default: // UpnpState::FAILED:
        return TR_PORT_ERROR;
    }
}

[[nodiscard]] UPNPDev* upnp_discover(int msec, char const* bindaddr, char const* minissdpdsock)
{
    UPNPDev* ret = nullptr;
    auto have_err = bool{};

    // MINIUPNPC_API_VERSION >= 8 (adds ipv6 and error args)
    int err = UPNPDISCOVER_SUCCESS;

#if (MINIUPNPC_API_VERSION >= 14) // adds ttl
    ret = upnpDiscover(msec, bindaddr, minissdpdsock, 0, 0, 2, &err);
#else
    ret = upnpDiscover(msec, bindaddr, minissdpdsock, 0, 0, &err);
#endif

    have_err = err != UPNPDISCOVER_SUCCESS;

    if (have_err) {
        tr_logAddDebug(fmt::format("upnpDiscover failed: {} ({})", tr_strerror(errno), errno));
    }

    return ret;
}

[[nodiscard]] int get_specific_port_mapping_entry(tr_upnp const* handle, char const* proto)
{
    auto int_client = std::array<char, 16>{};
    auto int_port = std::array<char, 6>{};

    auto const port_str = std::to_string(handle->advertised_port.host());

#if (MINIUPNPC_API_VERSION >= 10) /* adds remoteHost arg */
    int const err = UPNP_GetSpecificPortMappingEntry(
        handle->urls.controlURL,
        handle->data.first.servicetype,
        port_str.c_str(),
        proto,
        nullptr /*remoteHost*/,
        std::data(int_client),
        std::data(int_port),
        nullptr /*desc*/,
        nullptr /*enabled*/,
        nullptr /*duration*/);
#else // MINIUPNPC_API_VERSION >= 8 (adds desc, enabled and leaseDuration args)
    int const err = UPNP_GetSpecificPortMappingEntry(
        handle->urls.controlURL,
        handle->data.first.servicetype,
        port_str.c_str(),
        proto,
        std::data(int_client),
        std::data(int_port),
        nullptr /*desc*/,
        nullptr /*enabled*/,
        nullptr /*duration*/);
#endif

    return err;
}

[[nodiscard]] int upnp_add_port_mapping(
    tr_upnp const* handle,
    char const* proto,
    tr_port advertised_port,
    tr_port local_port,
    char const* desc)
{
    int const old_errno = errno;
    errno = 0;

    auto const advertised_port_str = std::to_string(advertised_port.host());
    auto const local_port_str = std::to_string(local_port.host());

    // MINIUPNPC_API_VERSION >= 8
    int const err = UPNP_AddPortMapping(
        handle->urls.controlURL,
        handle->data.first.servicetype,
        advertised_port_str.c_str(),
        local_port_str.c_str(),
        handle->lanaddr.c_str(),
        desc,
        proto,
        nullptr,
        nullptr);

    if (err != 0) {
        tr_logAddDebug(fmt::format("{} Port forwarding failed with error {}: {} ({})", proto, err, tr_strerror(errno), errno));
    }

    errno = old_errno;
    return err;
}

void tr_upnpDeletePortMapping(tr_upnp const* handle, char const* proto, tr_port advertised_port)
{
    auto const port_str = std::to_string(advertised_port.host());

    UPNP_DeletePortMapping(handle->urls.controlURL, handle->data.first.servicetype, port_str.c_str(), proto, nullptr);
}

[[nodiscard]] constexpr std::string_view igd_status_string(int const status) noexcept
{
    switch (status) {
    case UPNP_NO_IGD:
        return "no IGD found";

    case UPNP_CONNECTED_IGD:
        return "connected IGD";

#if (MINIUPNPC_API_VERSION >= 18)
    case UPNP_PRIVATEIP_IGD:
        return "connected IGD with a private WAN address";
#endif

    case UPNP_DISCONNECTED_IGD:
        return "IGD without a connected WAN";

    case UPNP_UNKNOWN_DEVICE:
        return "invalid IGD";

    default:
        return "unknown IGD status";
    }
}

// NOLINTBEGIN(performance-unnecessary-value-param): the thread needs its own copies
auto discover_and_validate_thread_func(
    std::string bindaddr,
    std::string bind_interface,
    std::shared_ptr<std::atomic<bool> const> is_canceled)
// NOLINTEND(performance-unnecessary-value-param)
{
    [[maybe_unused]] auto const socket_policy = ScopedSocketPolicy{ bind_interface, is_canceled.get() };
    auto const is_bound = !std::empty(bind_interface);

    // If multicastif is not NULL, it will be used instead of the default
    // multicast interface for sending SSDP discover packets.
    // It can be an interface's address or, except on Windows, its name.
    auto const& multicastif = is_bound ? bind_interface : bindaddr;

    // A local minissdpd may know gateways from any interface, so skip it when bound.
    char const* const minissdpdsock = is_bound ? "" : nullptr;

    auto* const devlist = upnp_discover(2000, std::empty(multicastif) ? nullptr : multicastif.c_str(), minissdpdsock);
    auto result = std::make_unique<UpnpDiscoveryResult>();
    result->did_discover_device = devlist != nullptr;
    if (*is_canceled) {
        freeUPNPDevlist(devlist);
    } else if (result->did_discover_device) {
        errno = 0;
#if (MINIUPNPC_API_VERSION >= 18)
        result->igd_status = UPNP_GetValidIGD(
            devlist,
            &result->urls,
            &result->data,
            std::data(result->lanaddr),
            static_cast<int>(std::size(result->lanaddr) - 1),
            nullptr,
            0);
#else
        result->igd_status = UPNP_GetValidIGD(
            devlist,
            &result->urls,
            &result->data,
            std::data(result->lanaddr),
            static_cast<int>(std::size(result->lanaddr) - 1));
#endif
        result->error = errno;

        freeUPNPDevlist(devlist);
    }

    return result;
}

template<typename T>
[[nodiscard]] bool is_future_ready(std::future<T> const& future)
{
    return future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}
} // namespace

// ---

tr_upnp* tr_upnpInit()
{
    return new tr_upnp();
}

bool tr_upnpCanBindInterface() noexcept
{
#ifdef MINIUPNPC_HAS_SOCKET_CALLBACK
    return true;
#else
    return false;
#endif
}

void tr_upnpClose(tr_upnp const* const handle)
{
    if (handle != nullptr) {
        TR_ASSERT(!handle->isMapped);
        TR_ASSERT(
            handle->state == UpnpState::Idle || handle->state == UpnpState::WillDiscover ||
            handle->state == UpnpState::Discovering);
    }

    delete handle;
}

void tr_upnpDiscard(tr_upnp* handle)
{
    // A discovery thread may still be running. It shares ownership of what
    // it uses, so deleting the handle cancels it without waiting for it.
    delete handle;
}

tr_port_forwarding_state tr_upnpPulse(
    tr_upnp* handle,
    tr_port advertised_port,
    tr_port local_port,
    bool is_enabled,
    bool do_port_check,
    std::string bindaddr,
    std::string_view const bind_interface)
{
    [[maybe_unused]] auto const socket_policy = ScopedSocketPolicy{ bind_interface };

    if (is_enabled && handle->state == UpnpState::WillDiscover) {
        TR_ASSERT(!handle->discover_future);

        auto task = std::packaged_task{ discover_and_validate_thread_func };
        handle->discover_future = task.get_future();
        handle->state = UpnpState::Discovering;

        std::thread(std::move(task), std::move(bindaddr), std::string{ bind_interface }, handle->is_canceled).detach();
    }

    if (is_enabled && handle->state == UpnpState::Discovering && handle->discover_future &&
        is_future_ready(*handle->discover_future)) {
        auto result = handle->discover_future->get();
        handle->discover_future.reset();

        FreeUPNPUrls(&handle->urls);
        if (result->igd_status == UPNP_CONNECTED_IGD) {
            handle->urls = std::exchange(result->urls, {});
            handle->data = result->data;
            handle->lanaddr = std::data(result->lanaddr);
            tr_logAddInfo(fmt::format("Found Internet Gateway Device '{url}'", fmt::arg("url", handle->urls.controlURL)));
            tr_logAddInfo(fmt::format("Local Address is '{address}'", fmt::arg("address", handle->lanaddr)));
            handle->state = UpnpState::Idle;
        } else {
            handle->state = UpnpState::WillDiscover;
            if (!result->did_discover_device) {
                tr_logAddDebug("No UPnP devices responded to discovery");
            } else if (result->error != 0) {
                tr_logAddDebug(
                    fmt::format(
                        "UPNP_GetValidIGD returned {} ({}): {} ({})",
                        igd_status_string(result->igd_status),
                        result->igd_status,
                        tr_strerror(result->error),
                        result->error));
            } else {
                tr_logAddDebug(
                    fmt::format(
                        "UPNP_GetValidIGD returned {} ({})",
                        igd_status_string(result->igd_status),
                        result->igd_status));
            }
            tr_logAddDebug("If your router supports UPnP, please make sure UPnP is enabled!");
        }
    }

    if (handle->state == UpnpState::Idle && handle->isMapped &&
        (!is_enabled || handle->advertised_port != advertised_port || handle->local_port != local_port)) {
        handle->state = UpnpState::WillUnmap;
    }

    if (is_enabled && handle->isMapped && do_port_check &&
        (get_specific_port_mapping_entry(handle, "TCP") != UPNPCOMMAND_SUCCESS ||
         get_specific_port_mapping_entry(handle, "UDP") != UPNPCOMMAND_SUCCESS)) {
        tr_logAddInfo(
            fmt::format(
                "Local port {local_port} is not forwarded to {advertised_port}",
                fmt::arg("local_port", handle->local_port.host()),
                fmt::arg("advertised_port", handle->advertised_port.host())));
        handle->isMapped = false;
    }

    if (handle->state == UpnpState::WillUnmap) {
        tr_upnpDeletePortMapping(handle, "TCP", handle->advertised_port);
        tr_upnpDeletePortMapping(handle, "UDP", handle->advertised_port);

        tr_logAddInfo(
            fmt::format(
                "Stopping port forwarding through '{url}', service '{type}'",
                fmt::arg("url", handle->urls.controlURL),
                fmt::arg("type", handle->data.first.servicetype)));

        handle->isMapped = false;
        handle->state = UpnpState::Idle;
        handle->advertised_port = {};
        handle->local_port = {};
    }

    if (handle->state == UpnpState::Idle && is_enabled && !handle->isMapped) {
        handle->state = UpnpState::WillMap;
    }

    if (handle->state == UpnpState::WillMap) {
        errno = 0;

        if (handle->urls.controlURL == nullptr) {
            handle->isMapped = false;
        } else {
            auto const desc = fmt::format("{:s} at {:d}", TR_PROJ_APPNAME_TITLECASE, local_port.host());
            int const err_tcp = upnp_add_port_mapping(handle, "TCP", advertised_port, local_port, desc.c_str());
            int const err_udp = upnp_add_port_mapping(handle, "UDP", advertised_port, local_port, desc.c_str());

            handle->isMapped = err_tcp == 0 || err_udp == 0;
        }

        tr_logAddDebug(
            fmt::format(
                "Port forwarding through '{url}', service '{type}'. (local address: {address}:{port})",
                fmt::arg("url", handle->urls.controlURL),
                fmt::arg("type", handle->data.first.servicetype),
                fmt::arg("address", handle->lanaddr),
                fmt::arg("port", local_port.host())));

        if (handle->isMapped) {
            tr_logAddInfo(
                fmt::format(
                    "Forwarded local port {local_port} to {advertised_port}",
                    fmt::arg("local_port", local_port.host()),
                    fmt::arg("advertised_port", advertised_port.host())));
            handle->advertised_port = advertised_port;
            handle->local_port = local_port;
        } else {
            tr_logAddInfo("If your router supports UPnP, please make sure UPnP is enabled!");
            handle->advertised_port = {};
            handle->local_port = {};
        }
        handle->state = UpnpState::Idle;
    }

    return port_fwd_state(handle->state, handle->isMapped);
}
