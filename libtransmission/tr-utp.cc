// This file Copyright © Juliusz Chroboczek.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <cstddef>
#include <cstdint>

#include <fmt/format.h> // fmt::ptr

#ifdef WITH_UTP
#include <libutp/utp.h>
#endif

#include "libtransmission/crypto-utils.h" // tr_rand_int()
#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/peer-socket-utp.h"
#include "libtransmission/peer-socket.h"
#include "libtransmission/session.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-utp.h"

using namespace std::literals;

uint64_t tr_utp_now_us()
{
    auto const now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

#ifndef WITH_UTP

void tr_utp_init(tr_session* /*session*/)
{
}

bool tr_utp_packet(
    unsigned char const* /*buf*/,
    size_t /*buflen*/,
    struct sockaddr const* /*from*/,
    socklen_t /*fromlen*/,
    tr_session* /*ss*/,
    uint64_t /*received_us*/)
{
    return false;
}

void tr_utp_issue_deferred_acks(tr_session* /*ss*/)
{
}

tr_utp_time_scope::tr_utp_time_scope(struct_utp_context* /*ctx*/)
{
}

tr_utp_time_scope::tr_utp_time_scope(struct_utp_context* /*ctx*/, uint64_t /*now_us*/)
{
}

tr_utp_time_scope::~tr_utp_time_scope() = default;

void tr_utp_close(tr_session* /*session*/)
{
}

#else

void tr_utp_send_to(
    tr_session const* const ss,
    uint8_t const* const buf,
    size_t const buflen,
    struct sockaddr const* const to,
    socklen_t const tolen,
    uint32_t const flags)
{
    // libutp sets UTP_UDP_DONTFRAG on its MTU probes
    ss->udp_core_->sendto_soon(buf, buflen, to, tolen, (flags & UTP_UDP_DONTFRAG) != 0);
}

namespace
{
/* Greg says 50ms works for them. */
auto constexpr UtpInterval = 50ms;

void utp_on_accept(tr_session* const session, UTPSocket* const utp_sock)
{
    auto from_storage = sockaddr_storage{};
    auto* const from = reinterpret_cast<sockaddr*>(&from_storage);
    socklen_t fromlen = sizeof(from_storage);

    if (!session->allowsUTP() || tr_peer_socket::limit_reached(session)) {
        utp_close(utp_sock);
        return;
    }

    utp_getpeername(utp_sock, from, &fromlen);

    if (auto addrport = tr_socket_address::from_sockaddr(reinterpret_cast<struct sockaddr*>(&from_storage)); addrport) {
        session->addIncoming(tr_peer_socket_utp::create(*addrport, utp_sock, session->timerMaker()));
    } else {
        tr_logAddWarn("Unknown socket family");
        utp_close(utp_sock);
    }
}

uint64 utp_callback(utp_callback_arguments* args)
{
    auto* const session = static_cast<tr_session*>(utp_context_get_userdata(args->context));

    TR_ASSERT(session != nullptr);
    TR_ASSERT(session->utp_context == args->context);

    switch (args->callback_type) {
#ifdef TR_UTP_TRACE
    case UTP_LOG:
        tr_logAddTrace(fmt::format("[µTP] {}", reinterpret_cast<char const*>(args->buf)));
        break;
#endif

    case UTP_ON_ACCEPT:
        utp_on_accept(session, args->socket);
        break;

    case UTP_SENDTO:
        tr_utp_send_to(session, args->buf, args->len, args->address, args->address_len, args->flags);
        break;

    // libutp's own clock keeps unguarded state shared by every context
    case UTP_GET_MICROSECONDS:
        return tr_utp_now_us();

    case UTP_GET_MILLISECONDS:
        return tr_utp_now_us() / 1000U;

    default:
        break;
    }

    return 0;
}

void restart_timer(tr_session* session)
{
    auto interval = std::chrono::milliseconds{};
    auto const random_percent = tr_rand_int(1000U) / 1000.0;

    if (session->allowsUTP()) {
        static auto constexpr MinInterval = UtpInterval * 0.5;
        static auto constexpr MaxInterval = UtpInterval * 1.5;
        auto const target = MinInterval + random_percent * (MaxInterval - MinInterval);
        interval = std::chrono::duration_cast<std::chrono::milliseconds>(target);
    } else {
        // If somebody has disabled µTP, then we still want to run
        // utp_check_timeouts, in order to let closed sockets finish
        // gracefully and so on.  However, since we're not particularly
        // interested in that happening in a timely manner, we might as
        // well use a large timeout.
        static auto constexpr MinInterval = 2s;
        static auto constexpr MaxInterval = 3s;
        auto const target = MinInterval + random_percent * (MaxInterval - MinInterval);
        interval = std::chrono::duration_cast<std::chrono::milliseconds>(target);
    }

    session->utp_timer->start_single_shot(interval);
}

void timer_callback(void* vsession)
{
    auto* session = static_cast<tr_session*>(vsession);

    {
        auto const scope = tr_utp_time_scope{ session->utp_context };
        utp_check_timeouts(session->utp_context);
    }
    restart_timer(session);
}
} // namespace

void tr_utp_init(tr_session* session)
{
    if (session->utp_context != nullptr) {
        return;
    }

    auto* const ctx = utp_init(2);

    if (ctx == nullptr) {
        return;
    }

    utp_context_set_userdata(ctx, session);
    utp_set_callback(ctx, UTP_ON_ACCEPT, &utp_callback);
    utp_set_callback(ctx, UTP_SENDTO, &utp_callback);
    utp_set_callback(ctx, UTP_GET_MICROSECONDS, &utp_callback);
    utp_set_callback(ctx, UTP_GET_MILLISECONDS, &utp_callback);
    tr_peer_socket_utp::init(ctx);

#ifdef TR_UTP_TRACE
    utp_set_callback(ctx, UTP_LOG, &utp_callback);
    utp_context_set_option(ctx, UTP_LOG_NORMAL, 1);
    utp_context_set_option(ctx, UTP_LOG_MTU, 1);
    utp_context_set_option(ctx, UTP_LOG_DEBUG, 1);
#endif

    session->utp_context = ctx;
    session->utp_timer = session->timerMaker().create(timer_callback, session);
    restart_timer(session);
}

bool tr_utp_packet(
    unsigned char const* buf,
    size_t buflen,
    struct sockaddr const* from,
    socklen_t fromlen,
    tr_session* ss,
    uint64_t const received_us)
{
    // the delay libutp measures is from when the packet arrived
    auto const scope = tr_utp_time_scope{ ss->utp_context, received_us };
    return utp_process_udp(ss->utp_context, buf, buflen, from, fromlen) != 0;
}

// NOLINTNEXTLINE(misc-const-correctness)
void tr_utp_issue_deferred_acks(tr_session* ss)
{
    auto const scope = tr_utp_time_scope{ ss->utp_context };
    tr_peer_socket_utp::read_received();
    utp_issue_deferred_acks(ss->utp_context);
}

tr_utp_time_scope::tr_utp_time_scope(struct_utp_context* const ctx)
    : ctx_{ utp_context_hold_time(ctx) != 0 ? ctx : nullptr }
{
}

tr_utp_time_scope::tr_utp_time_scope(struct_utp_context* const ctx, uint64_t const now_us)
    : ctx_{ ctx }
{
    utp_context_set_time(ctx, now_us);
}

tr_utp_time_scope::~tr_utp_time_scope()
{
    if (ctx_ != nullptr) {
        utp_context_clear_time(ctx_);
    }
}

void tr_utp_close(tr_session* session)
{
    session->utp_timer.reset();

    if (session->utp_context != nullptr) {
        utp_destroy(session->utp_context);
        session->utp_context = nullptr;
    }
}

#endif /* #ifndef WITH_UTP ... else */
