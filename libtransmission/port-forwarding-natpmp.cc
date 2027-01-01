// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cerrno>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h> // AF_INET
#endif

#include <event2/util.h> /* evutil_inet_ntop() */

#include <fmt/format.h>

#define ENABLE_STRNATPMPERR
#include "natpmp.h"

#define LIBTRANSMISSION_PORT_FORWARDING_MODULE

#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/port-forwarding-natpmp.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/utils.h"

namespace
{
void log_val(char const* func, int ret)
{
    if (ret == NATPMP_TRYAGAIN) {
        return;
    }

    if (ret >= 0) {
        tr_logAddDebug(fmt::format("{} succeeded ({})", func, ret));
    } else {
        tr_logAddDebug(
            fmt::format(
                "{} failed. Natpmp returned {} ({}); errno is {} ({})",
                func,
                ret,
                strnatpmperr(ret),
                errno,
                tr_strerror(errno)));
    }
}
// the router answered, and refused. A version error counts as no answer.
constexpr bool is_result_code(int val) noexcept
{
    return val == NATPMP_ERR_NOTAUTHORIZED || val == NATPMP_ERR_NETWORKFAILURE || val == NATPMP_ERR_OUTOFRESOURCES ||
        val == NATPMP_ERR_UNSUPPORTEDOPCODE || val == NATPMP_ERR_UNDEFINEDERROR;
}
} // namespace

bool tr_natpmp::canSendCommand() const
{
    return tr_time() >= command_time_;
}

void tr_natpmp::setCommandTime()
{
    command_time_ = tr_time() + CommandWaitSecs;
}

void tr_natpmp::forgetMapping()
{
    is_mapped_ = false;
    local_port_.clear();
    advertised_port_.clear();
    renew_time_ = 0;
}

tr_natpmp::PulseResult tr_natpmp::pulse(tr_port local_port, bool is_enabled)
{
    if (!is_enabled) {
        // The caller may drop this object next, so unmap at once and don't wait for the reply.
        // A map request in flight may be granted, so unmap that too.
        if (is_mapped_ || state_ == State::RecvMap) {
            auto const val = sendnewportmappingrequest(&natpmp_, NATPMP_PROTOCOL_TCP, local_port_.host(), 0, 0);
            log_val("sendnewportmappingrequest", val);
        }

        forgetMapping();
        state_ = State::Discover;
        return { .state = TR_PORT_UNMAPPED, .local_port = {}, .advertised_port = {} };
    }

    if (state_ == State::Discover || (state_ == State::Err && !is_mapped_ && canSendCommand())) {
        closenatpmp(&natpmp_); // initnatpmp() overwrites the socket
        int val = initnatpmp(&natpmp_, gateway_ != 0 ? 1 : 0, gateway_);
        log_val("initnatpmp", val);
        if (val >= 0) {
            val = sendpublicaddressrequest(&natpmp_);
            log_val("sendpublicaddressrequest", val);
        }
        state_ = val < 0 ? State::Err : State::RecvPub;
        setCommandTime();
    }

    if (state_ == State::RecvPub) {
        natpmpresp_t response;
        auto const val = readnatpmpresponseorretry(&natpmp_, &response);
        log_val("readnatpmpresponseorretry", val);

        if (val >= 0) {
            auto str = std::array<char, 128>{};
            evutil_inet_ntop(AF_INET, &response.pnu.publicaddress.addr, std::data(str), std::size(str));
            tr_logAddInfo(fmt::format("Found public address '{address}'", fmt::arg("address", std::data(str))));
            state_ = State::Idle;
            command_time_ = 0;
        } else if (is_result_code(val)) {
            state_ = State::Idle; // the router is there, so ask for the mapping
            command_time_ = 0;
        } else if (val != NATPMP_TRYAGAIN) {
            state_ = State::Err;
        }
    }

    if ((state_ == State::Idle || state_ == State::Err || state_ == State::SendMap) && is_mapped_ &&
        local_port_ != local_port) {
        state_ = State::SendUnmap;
        renew_time_ = 0; // don't let the caller sleep until the old renewal
    }

    if (state_ == State::SendUnmap && canSendCommand()) {
        auto const val = sendnewportmappingrequest(
            &natpmp_,
            NATPMP_PROTOCOL_TCP,
            local_port_.host(),
            advertised_port_.host(),
            0);
        log_val("sendnewportmappingrequest", val);
        state_ = val < 0 ? State::Err : State::RecvUnmap;
        if (val < 0) {
            forgetMapping();
        }
        setCommandTime();
    }

    if (state_ == State::RecvUnmap) {
        auto resp = natpmpresp_t{};
        auto const val = readnatpmpresponseorretry(&natpmp_, &resp);
        log_val("readnatpmpresponseorretry", val);

        if (val >= 0) {
            command_time_ = 0;
            auto const unmapped_port = tr_port::from_host(resp.pnu.newportmapping.privateport);

            tr_logAddInfo(fmt::format("Port {port} is no longer forwarded", fmt::arg("port", unmapped_port.host())));

            if (local_port_ == unmapped_port) {
                forgetMapping();
                state_ = State::Idle;
            }
        } else if (is_result_code(val)) {
            forgetMapping(); // the old lease runs out by itself
            state_ = State::Idle;
            command_time_ = 0;
        } else if (val != NATPMP_TRYAGAIN) {
            state_ = State::Err;
            forgetMapping();
        }
    }

    if ((state_ == State::Idle || (state_ == State::Err && is_mapped_)) && tr_time() >= renew_time_) {
        state_ = State::SendMap;
    }

    if (state_ == State::SendMap && canSendCommand()) {
        auto const val = sendnewportmappingrequest(
            &natpmp_,
            NATPMP_PROTOCOL_TCP,
            local_port.host(),
            local_port.host(),
            LifetimeSecs);
        log_val("sendnewportmappingrequest", val);
        state_ = val < 0 ? State::Err : State::RecvMap;
        local_port_ = local_port;
        if (val < 0) {
            forgetMapping();
        }
        setCommandTime();
    }

    if (state_ == State::RecvMap) {
        auto resp = natpmpresp_t{};
        auto const val = readnatpmpresponseorretry(&natpmp_, &resp);
        log_val("readnatpmpresponseorretry", val);

        if (val >= 0) {
            state_ = State::Idle;
            command_time_ = 0;
            is_mapped_ = true;
            renew_time_ = tr_time() + (resp.pnu.newportmapping.lifetime / 2);
            local_port_ = tr_port::from_host(resp.pnu.newportmapping.privateport);
            advertised_port_ = tr_port::from_host(resp.pnu.newportmapping.mappedpublicport);
            tr_logAddInfo(fmt::format("Port {port} forwarded successfully", fmt::arg("port", local_port_.host())));

            if (local_port_ != local_port) { // the port changed while we waited
                state_ = State::SendUnmap;
                renew_time_ = 0;
            }
        } else if (val != NATPMP_TRYAGAIN) {
            state_ = State::Err;
            if (!is_result_code(val)) {
                forgetMapping();
            }
        }
    }

    switch (state_) {
    case State::Idle:
        return {
            .state = is_mapped_ ? TR_PORT_MAPPED : TR_PORT_UNMAPPED,
            .local_port = local_port_,
            .advertised_port = advertised_port_,
        };

    case State::Discover:
        return { .state = TR_PORT_UNMAPPED, .local_port = {}, .advertised_port = {} };

    case State::RecvPub:
    case State::SendMap:
    case State::RecvMap:
        return { .state = TR_PORT_MAPPING, .local_port = {}, .advertised_port = {} };

    case State::SendUnmap:
    case State::RecvUnmap:
        return { .state = TR_PORT_UNMAPPING, .local_port = {}, .advertised_port = {} };

    default:
        return { .state = TR_PORT_ERROR, .local_port = {}, .advertised_port = {} };
    }
}
