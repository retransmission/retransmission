// This file Copyright © Juliusz Chroboczek.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <algorithm> // std::min, std::ranges::find_if
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint> // uint16_t
#include <cstdlib> // std::abs
#include <cstring> // std::memcpy
#include <ctime> // clock_gettime, time_t, timespec
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility> // std::cmp_less

#ifdef _WIN32
#include <ws2tcpip.h>
#include <mswsock.h> // LPFN_WSARECVMSG, WSAID_WSARECVMSG
#else
#include <netinet/in.h> // IPPROTO_UDP
#include <sys/socket.h> // setsockopt, SOL_SOCKET, bind
#endif

#ifdef __linux__
#include <netinet/udp.h> // UDP_GRO, UDP_SEGMENT
#endif

#include <event2/event.h>

#include <fmt/format.h>

#include "libtransmission/announcer.h"
#include "libtransmission/crypto-utils.h" // tr_base64_encode()
#include "libtransmission/ip-cache.h"
#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/session.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/macros.h"
#include "libtransmission/tr-dht.h"
#include "libtransmission/tr-utp.h"
#include "libtransmission/utils.h" // tr_time()

namespace
{
// Loopback needs no source address in its IP protocol.
[[nodiscard]] bool has_route(tr_session const& session, sockaddr const* const to)
{
    if (session.ip_cache().has_source_addr(tr_af_to_ip_protocol(to->sa_family))) {
        return true;
    }
    auto const addrport = tr_socket_address::from_sockaddr(to);
    return addrport && (addrport->address().is_ipv4_loopback() || addrport->address().is_ipv6_loopback());
}

// Sets a socket buffer size. With `force` on Linux, a process with CAP_NET_ADMIN may
// exceed net.core.rmem_max and wmem_max with the *FORCE options; others fall back to the
// plain option, which the kernel caps at those limits. Only the large µTP buffers force:
// each *FORCE attempt is a capability check, which an LSM may audit.
int set_buffer_size(tr_socket_t fd, int optname, int size, [[maybe_unused]] bool force)
{
#ifdef __linux__
    auto const force_optname = optname == SO_RCVBUF ? SO_RCVBUFFORCE : SO_SNDBUFFORCE;
    if (force && setsockopt(fd, SOL_SOCKET, force_optname, reinterpret_cast<char const*>(&size), sizeof(size)) == 0) {
        return 0;
    }
#endif
    return setsockopt(fd, SOL_SOCKET, optname, reinterpret_cast<char const*>(&size), sizeof(size));
}

// Since we use a single UDP socket in order to implement multiple
// µTP sockets, try to set up huge buffers. Returns the receive buffer
// getsockopt() reports, 0 for small buffers or when it is unknown.
int set_socket_buffers(tr_socket_t fd, bool large)
{
    static auto constexpr RecvBufferSize = 4 * 1024 * 1024;
    static auto constexpr SendBufferSize = 1 * 1024 * 1024;
    static auto constexpr SmallBufferSize = 32 * 1024;

    int rbuf = 0;
    int sbuf = 0;
    socklen_t rbuf_len = sizeof(rbuf);
    socklen_t sbuf_len = sizeof(sbuf);

    int size = large ? RecvBufferSize : SmallBufferSize;
    auto ret = set_buffer_size(fd, SO_RCVBUF, size, large);
    // The BSDs refuse a size above kern.ipc.maxsockbuf, where Linux caps it at rmem_max.
    // Halve it down to SendBufferSize, which FreeBSD's default limit of 2 MiB still holds.
    while (ret < 0 && large && size > SendBufferSize) {
        size /= 2;
        ret = set_buffer_size(fd, SO_RCVBUF, size, large);
    }
    if (ret < 0) {
        tr_logAddDebug(fmt::format("Couldn't set receive buffer: {}", tr_net_strerror(sockerrno)));
    }

    size = large ? SendBufferSize : SmallBufferSize;
    if (set_buffer_size(fd, SO_SNDBUF, size, large) < 0) {
        tr_logAddDebug(fmt::format("Couldn't set send buffer: {}", tr_net_strerror(sockerrno)));
    }

    if (large) {
        if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&rbuf), &rbuf_len) < 0) {
            rbuf = 0;
        }

        if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&sbuf), &sbuf_len) < 0) {
            sbuf = 0;
        }

        if (sbuf < SendBufferSize) {
            tr_logAddDebug(fmt::format("Couldn't set send buffer: requested {}, got {}", SendBufferSize, sbuf));
#ifdef __linux__
            tr_logAddDebug(fmt::format("Please add the line 'net.core.wmem_max = {}' to /etc/sysctl.conf", SendBufferSize));
#endif
        }
    }

    return rbuf;
}

// Hands one datagram to its protocol. Returns true for a µTP packet.
// buf must have room for one more byte after buflen.
bool handle_packet(
    tr_session* const session,
    unsigned char* const buf,
    size_t const buflen,
    sockaddr* const from_sa,
    socklen_t const fromlen,
    uint64_t const received_us)
{
    auto const from_str = [from_sa] {
        return tr_socket_address::from_sockaddr(from_sa).value_or(tr_socket_address{}).display_name();
    };

    // Since most packets we receive here are µTP, make quick inline
    // checks for the other protocols. The logic is as follows:
    // - all DHT packets start with 'd' (100)
    // - all UDP tracker packets start with a 32-bit (!) "action", which
    //   is between 0 and 3
    // - the above cannot be µTP packets, since these start with a 4-bit
    //   "type" between 0 and 4, followed by a 4-bit version number (1)
    if (buf[0] == 'd') {
        if (session->dht_) {
            buf[buflen] = '\0'; // libdht requires zero-terminated messages
            session->dht_->handle_message(buf, buflen, from_sa, fromlen);
        }
    } else if (buflen >= 8U && buf[0] == 0U && buf[1] == 0U && buf[2] == 0U && buf[3] <= 3U) {
        if (!session->announcer_udp_->handle_message(buf, buflen, from_sa, fromlen)) {
            tr_logAddTrace(fmt::format("{} Couldn't parse UDP tracker packet.", from_str()));
        }
    } else if (session->allowsUTP() && session->utp_context != nullptr) {
        if (tr_utp_packet(buf, buflen, from_sa, fromlen, session, received_us)) {
            return true;
        }

        tr_logAddTrace(
            fmt::format(
                "{} Unexpected UDP packet... len {} [{}]",
                from_str(),
                buflen,
                tr_base64_encode({ reinterpret_cast<char const*>(buf), buflen })));
    }

    return false;
}

// The largest UDP datagram, and the most a coalesced read of several datagrams holds.
auto constexpr DatagramBufferSize = size_t{ 65536U };

#ifdef UDP_COALESCED_INFO
// WSARecvMsg() is reachable only through a pointer from the socket's provider. A layered provider
// installed over only one IP protocol hands out its own, so each socket looks up its own.
LPFN_WSARECVMSG find_wsa_recvmsg(tr_socket_t const sock)
{
    auto guid = GUID(WSAID_WSARECVMSG);
    auto ptr = LPFN_WSARECVMSG{};
    auto bytes = DWORD{};
    auto const err = WSAIoctl(
        sock,
        SIO_GET_EXTENSION_FUNCTION_POINTER,
        &guid,
        sizeof(guid),
        static_cast<void*>(&ptr),
        sizeof(ptr),
        &bytes,
        nullptr,
        nullptr);
    return err == 0 ? ptr : nullptr;
}
#endif

#ifdef HAVE_RECVMMSG
// Linux before 2.6.33 declares recvmmsg() but fails it with ENOSYS; syscall filters refuse it with ENOSYS
// or EPERM. A call on no socket tells which: only a kernel that runs the call gets to EBADF.
[[nodiscard]] bool has_recvmmsg()
{
    // One message, not none: FreeBSD's libc reads the first one before it calls the kernel.
    static auto const has = [] {
        auto msg = mmsghdr{};
        return recvmmsg(TR_BAD_SOCKET, &msg, 1U, 0, nullptr) != -1 || sockerrno == EBADF;
    }();
    return has;
}
#endif

// Lets the kernel coalesce incoming datagrams of one flow into one read, where it can.
void enable_receive_coalescing([[maybe_unused]] tr_socket_t const sock)
{
    // Only the recvmmsg() version of read_datagrams() splits a UDP_GRO read.
#if defined(UDP_GRO) && defined(HAVE_RECVMMSG)
    if (has_recvmmsg()) {
        static int constexpr On = 1;
        (void)setsockopt(sock, IPPROTO_UDP, UDP_GRO, &On, sizeof(On));
    }
#elif defined(UDP_COALESCED_INFO)
    // Windows before 10 version 2004 refuses the option and keeps datagrams apart.
    if (find_wsa_recvmsg(sock) != nullptr) {
        static DWORD constexpr MaxSize = DatagramBufferSize - 1U;
        if (setsockopt(
                sock,
                IPPROTO_UDP,
                UDP_RECV_MAX_COALESCED_SIZE,
                reinterpret_cast<char const*>(&MaxSize),
                sizeof(MaxSize)) != 0) {
            auto const error_code = sockerrno;
            tr_logAddDebug(fmt::format("UDP receive coalescing refused: {} ({})", tr_net_strerror(error_code), error_code));
        }
    }
#endif
}

// The kernel's wall-clock receive timestamps: the option that turns them on, and the control
// message that carries one.
#if defined(SO_TIMESTAMPNS) // Linux
#define TR_RECEIVE_STAMPS
auto constexpr ReceiveStampOption = SO_TIMESTAMPNS;
auto constexpr ReceiveStampType = SCM_TIMESTAMPNS;
using ReceiveStamp = timespec;
#elif defined(SO_TIMESTAMP) && !defined(_WIN32) // BSDs, macOS; Windows' SO_TIMESTAMP is no socket option
#define TR_RECEIVE_STAMPS
auto constexpr ReceiveStampOption = SO_TIMESTAMP;
auto constexpr ReceiveStampType = SCM_TIMESTAMP;
using ReceiveStamp = timeval;
#endif

// Has the kernel stamp each datagram with the time it arrived, for µTP's delay and round-trip
// samples; reads without the stamps use the time of the read. On Linux, turning it on for any
// socket makes the kernel read the wall clock for every packet the host receives, not only ours
// (netstamp_needed_key).
void enable_receive_timestamps([[maybe_unused]] tr_socket_t const sock, [[maybe_unused]] bool const utp)
{
#ifdef TR_RECEIVE_STAMPS
    if (utp) {
        int const on = 1;
        (void)setsockopt(sock, SOL_SOCKET, ReceiveStampOption, &on, sizeof(on));
    }
#endif
}

#ifndef _WIN32
// Turns the kernel's receive timestamps, which are wall-clock time, into times on
// steady_clock, libutp's clock, with one reading of each clock per read call.
//
// Each stamp is converted with the clocks' offset at the time of the read. A wall-clock step
// or a suspend (CLOCK_REALTIME counts suspended time, steady_clock on Linux does not) between
// a datagram's arrival and the read would date it wrongly, and libutp echoes the delay sample
// to the peer, whose LEDBAT takes a low sample as its new delay base and then reads every
// later sample as queueing; libtorrent keeps a base for at least 20 minutes. So the stamps are
// used only while the offset holds still: every datagram in a batch arrived after the last read
// that emptied its socket, and the offset then must be within MaxOffsetChangeNs of the current.
class ReceiveClock
{
public:
    explicit ReceiveClock([[maybe_unused]] evutil_socket_t const sock)
        : sock_{ sock }
    {
#ifdef TR_RECEIVE_STAMPS
        // 1 ms: a change this small misdates a datagram by no more than that, against LEDBAT's
        // 100 ms target, and covers the time between the two clock reads
        static auto constexpr MaxOffsetChangeNs = int64_t{ 1000000 };

        auto const now = std::chrono::steady_clock::now().time_since_epoch();
        now_us_ = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
        auto real = timespec{};
        (void)clock_gettime(CLOCK_REALTIME, &real);
        real_minus_now_ns_ = to_ns(real) - (static_cast<int64_t>(now_us_) * 1000);
        auto const emptied = emptied_offset_ns.find(sock_);
        stamps_usable_ = emptied != std::end(emptied_offset_ns) &&
            std::abs(real_minus_now_ns_ - emptied->second) <= MaxOffsetChangeNs;
#endif
    }

    // Call when this batch's read left the socket empty.
    void socket_emptied() const
    {
        emptied_offset_ns[sock_] = real_minus_now_ns_;
    }

    // When the datagram that `msg` read arrived, never after the batch was read; 0, which libutp
    // takes as unknown, when it has no stamp or the stamps are unusable.
    [[nodiscard]] uint64_t at([[maybe_unused]] msghdr& msg) const noexcept
    {
#ifdef TR_RECEIVE_STAMPS
        for (auto* cmsg = CMSG_FIRSTHDR(&msg); stamps_usable_ && cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == ReceiveStampType) {
                auto stamp = ReceiveStamp{};
                std::memcpy(&stamp, CMSG_DATA(cmsg), sizeof(stamp));
                auto const ns = to_ns(stamp) - real_minus_now_ns_;
                return ns > 0 ? std::min(now_us_, static_cast<uint64_t>(ns / 1000)) : 0U;
            }
        }
#endif
        return 0U;
    }

private:
    [[nodiscard]] static int64_t to_ns(timespec const& ts) noexcept
    {
        return (static_cast<int64_t>(ts.tv_sec) * 1000000000) + ts.tv_nsec;
    }

    [[nodiscard]] static int64_t to_ns(timeval const& tv) noexcept
    {
        return (static_cast<int64_t>(tv.tv_sec) * 1000000000) + (static_cast<int64_t>(tv.tv_usec) * 1000);
    }

    // Per socket, the offset at the last read that emptied it; per thread, as the reads are.
    // A socket that reuses a closed one's number is newer than that read, so the entry holds.
    static thread_local inline std::unordered_map<evutil_socket_t, int64_t> emptied_offset_ns;

    uint64_t now_us_ = 0U;
    evutil_socket_t sock_;
    int64_t real_minus_now_ns_ = 0;
    bool stamps_usable_ = false;
};

// Room for a UDP_GRO segment size and two receive timestamps: a 32-bit libc with 64-bit time_t
// adds a 64-bit copy when the kernel (Linux before 5.1) sends a 32-bit time.
auto constexpr ReadControlSize = CMSG_SPACE(sizeof(int)) + (2 * CMSG_SPACE(sizeof(timespec)));
#endif

#if (defined(HAVE_RECVMMSG) && defined(UDP_GRO)) || defined(UDP_COALESCED_INFO)
// Hands each datagram in `buf` to handle_packet(). A coalesced read (UDP_GRO, UDP_COALESCED_INFO)
// holds several datagrams of `segment_size` bytes each, the last possibly shorter.
bool handle_read(
    tr_session* const session,
    unsigned char* const buf,
    size_t const buflen,
    size_t const segment_size,
    sockaddr* const from_sa,
    socklen_t const fromlen,
    uint64_t const received_us)
{
    if (segment_size >= buflen) {
        return handle_packet(session, buf, buflen, from_sa, fromlen, received_us);
    }

    auto got_utp_packet = false;
    for (size_t offset = 0; offset < buflen; offset += segment_size) {
        auto* const segment = buf + offset;
        auto const len = std::min(segment_size, buflen - offset);
        if (segment[0] == 'd') {
            // handle_packet() zero-terminates DHT packets, which would overwrite the next segment.
            // On the heap: see read_datagrams().
            thread_local auto const copy = std::make_unique<std::array<unsigned char, DatagramBufferSize>>();
            std::memcpy(std::data(*copy), segment, len);
            got_utp_packet |= handle_packet(session, std::data(*copy), len, from_sa, fromlen, received_us);
        } else {
            got_utp_packet |= handle_packet(session, segment, len, from_sa, fromlen, received_us);
        }
    }
    return got_utp_packet;
}
#endif

// Reads every pending datagram, one per call; returns true if any was a µTP packet.
bool read_datagrams_one_at_a_time(evutil_socket_t const s, tr_session* const session)
{
    // On the heap: see the recvmmsg() version of read_datagrams()
    thread_local auto const heap_buf = std::make_unique<std::array<unsigned char, DatagramBufferSize>>();
    auto& buf = *heap_buf;
    auto got_utp_packet = false;

    for (;;) {
        auto from = sockaddr_storage{};
        auto* const from_sa = reinterpret_cast<sockaddr*>(&from);
#ifdef _WIN32
        auto fromlen = socklen_t{ sizeof(from) };
        auto const n_read = recvfrom(s, reinterpret_cast<char*>(std::data(buf)), std::size(buf) - 1, 0, from_sa, &fromlen);
        if (n_read <= 0) {
            return got_utp_packet;
        }
        auto constexpr received_us = uint64_t{ 0U }; // unknown
#else
        auto iov = iovec{ .iov_base = std::data(buf), .iov_len = std::size(buf) - 1U };
        alignas(cmsghdr) auto control = std::array<unsigned char, ReadControlSize>{};
        auto msg = msghdr{};
        msg.msg_name = &from;
        msg.msg_namelen = sizeof(from);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1U;
        msg.msg_control = std::data(control);
        msg.msg_controllen = std::size(control);
        auto const n_read = recvmsg(s, &msg, 0);
        if (n_read <= 0) {
            // EAGAIN: see ReceiveClock. POSIX lets EWOULDBLOCK differ; Linux, macOS and the BSDs do not.
            if (n_read < 0 && sockerrno == EAGAIN) {
                ReceiveClock{ s }.socket_emptied();
            }
            return got_utp_packet;
        }
        auto const fromlen = msg.msg_namelen;
        auto const received_us = ReceiveClock{ s }.at(msg);
#endif

        got_utp_packet |= handle_packet(session, std::data(buf), static_cast<size_t>(n_read), from_sa, fromlen, received_us);
    }
}

#ifdef HAVE_RECVMMSG
// Reads per recvmmsg() call. µTP at full speed delivers tens of thousands of
// packets per second, so one syscall per datagram is a large part of its cost.
// Each read gets a buffer of DatagramBufferSize, and every thread that reads keeps
// its own, so the buffers are capped at 512 KiB: 8 reads.
auto constexpr DatagramsPerRead = size_t{ 512U * 1024U } / DatagramBufferSize;

// Reads every pending datagram; returns true if any was a µTP packet.
bool read_datagrams(evutil_socket_t const s, tr_session* const session)
{
    if (!has_recvmmsg()) {
        return read_datagrams_one_at_a_time(s, session);
    }

    struct Datagram {
        std::array<unsigned char, DatagramBufferSize> buf;
        sockaddr_storage from;
        iovec iov;
        alignas(cmsghdr) std::array<unsigned char, ReadControlSize> control;
    };
    // Per thread, so that a read neither shares nor value-initialises the buffers. On the heap, because
    // a thread_local object takes up space in every thread of the process, whether it reads or not.
    thread_local auto const buffers = std::make_unique<std::array<Datagram, DatagramsPerRead>>();
    auto& datagrams = *buffers;
    thread_local auto headers = std::array<mmsghdr, DatagramsPerRead>{};

    auto got_utp_packet = false;
    for (;;) {
        for (size_t i = 0; i < DatagramsPerRead; ++i) {
            auto& datagram = datagrams[i];
            datagram.iov = { .iov_base = std::data(datagram.buf), .iov_len = std::size(datagram.buf) - 1U };
            headers[i] = {};
            headers[i].msg_hdr.msg_name = &datagram.from;
            headers[i].msg_hdr.msg_namelen = sizeof(datagram.from);
            headers[i].msg_hdr.msg_iov = &datagram.iov;
            headers[i].msg_hdr.msg_iovlen = 1U;
            headers[i].msg_hdr.msg_control = std::data(datagram.control);
            headers[i].msg_hdr.msg_controllen = std::size(datagram.control);
        }

        auto const n_read = recvmmsg(s, std::data(headers), DatagramsPerRead, 0, nullptr);
        if (n_read <= 0) {
            return got_utp_packet;
        }

        auto const clock = ReceiveClock{ s };
        for (int i = 0; i < n_read; ++i) {
            auto& datagram = datagrams[i];
            auto& header = headers[i];
            // An empty datagram leaves the buffer's old bytes in place, and a truncated one
            // is not the datagram its sender wrote; no protocol here sends either. Without
            // all its control data, a read's segment size is unknown.
            if (header.msg_len == 0U || (header.msg_hdr.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0) {
                continue;
            }
            auto const received_us = clock.at(header.msg_hdr);
#ifdef UDP_GRO
            auto segment_size = static_cast<size_t>(header.msg_len);
            for (auto* cmsg = CMSG_FIRSTHDR(&header.msg_hdr); cmsg != nullptr; cmsg = CMSG_NXTHDR(&header.msg_hdr, cmsg)) {
                if (cmsg->cmsg_level == SOL_UDP && cmsg->cmsg_type == UDP_GRO) {
                    auto gso_size = int{};
                    std::memcpy(&gso_size, CMSG_DATA(cmsg), sizeof(gso_size));
                    segment_size = gso_size > 0 ? static_cast<size_t>(gso_size) : segment_size;
                }
            }
            got_utp_packet |= handle_read(
                session,
                std::data(datagram.buf),
                header.msg_len,
                segment_size,
                reinterpret_cast<sockaddr*>(&datagram.from),
                header.msg_hdr.msg_namelen,
                received_us);
#else
            got_utp_packet |= handle_packet(
                session,
                std::data(datagram.buf),
                header.msg_len,
                reinterpret_cast<sockaddr*>(&datagram.from),
                header.msg_hdr.msg_namelen,
                received_us);
#endif
        }

        // a short batch means the socket is drained
        if (std::cmp_less(n_read, DatagramsPerRead)) {
            clock.socket_emptied();
            return got_utp_packet;
        }
    }
}
#elif defined(UDP_COALESCED_INFO)
// Reads every pending datagram; returns true if any was a µTP packet.
bool read_datagrams(evutil_socket_t const s, tr_session* const session)
{
    auto* const recvmsg = session->udp_core_->wsa_recvmsg(static_cast<tr_socket_t>(s));
    if (recvmsg == nullptr) {
        return read_datagrams_one_at_a_time(s, session);
    }

    // On the heap: see the recvmmsg() version of read_datagrams()
    thread_local auto const heap_buf = std::make_unique<std::array<unsigned char, DatagramBufferSize>>();
    auto& buf = *heap_buf;
    auto got_utp_packet = false;

    for (;;) {
        auto from = sockaddr_storage{};
        alignas(WSACMSGHDR) auto control = std::array<char, WSA_CMSG_SPACE(sizeof(DWORD))>{};
        auto data = WSABUF{ .len = static_cast<ULONG>(std::size(buf) - 1U), .buf = reinterpret_cast<char*>(std::data(buf)) };
        auto msg = WSAMSG{};
        msg.name = reinterpret_cast<sockaddr*>(&from);
        msg.namelen = sizeof(from);
        msg.lpBuffers = &data;
        msg.dwBufferCount = 1U;
        msg.Control = { .len = static_cast<ULONG>(std::size(control)), .buf = std::data(control) };

        auto n_read = DWORD{};
        if (recvmsg(s, &msg, &n_read, nullptr, nullptr) != 0) {
            return got_utp_packet;
        }
        // See the recvmmsg() version of read_datagrams()
        if (n_read == 0U || (msg.dwFlags & (MSG_TRUNC | MSG_CTRUNC)) != 0) {
            continue;
        }

        auto segment_size = static_cast<size_t>(n_read);
        for (auto* cmsg = WSA_CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = WSA_CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == IPPROTO_UDP && cmsg->cmsg_type == UDP_COALESCED_INFO) {
                auto coalesced_size = DWORD{};
                std::memcpy(&coalesced_size, WSA_CMSG_DATA(cmsg), sizeof(coalesced_size));
                segment_size = coalesced_size > 0U ? static_cast<size_t>(coalesced_size) : segment_size;
            }
        }

        got_utp_packet |= handle_read(session, std::data(buf), n_read, segment_size, msg.name, msg.namelen, 0U);
    }
}
#else
// Reads every pending datagram; returns true if any was a µTP packet.
bool read_datagrams(evutil_socket_t const s, tr_session* const session)
{
    return read_datagrams_one_at_a_time(s, session);
}
#endif

void event_callback(evutil_socket_t s, [[maybe_unused]] short type, void* vsession)
{
    TR_ASSERT(vsession != nullptr);
    TR_ASSERT(type == EV_READ);

    auto* const session = static_cast<tr_session*>(vsession);
    if (read_datagrams(s, session)) {
        // To reduce protocol overhead, we wait until we've read all UDP packets
        // we can, then send one ACK for each µTP socket that received packet(s).
        tr_utp_issue_deferred_acks(session);
    }
    // Before the next poll: libevent runs the next pass's socket callbacks before its timers,
    // so the flush timer would hold these ACKs while another batch is read.
    session->udp_core_->flush();
}

[[nodiscard]] std::string display_name(sockaddr const* const to)
{
    auto const addrport = tr_socket_address::from_sockaddr(to);
    return addrport ? addrport->display_name() : std::string{};
}

void log_send_error(sockaddr const* const to, int const error_code)
{
    tr_logAddWarn(
        fmt::format(
            "Couldn't send to {address}: {errno} ({error})",
            fmt::arg("address", display_name(to)),
            fmt::arg("errno", error_code),
            fmt::arg("error", tr_net_strerror(error_code))));
}

// Sends one datagram and returns 0 or the socket error.
//
// Don't-fragment is a socket option, so it is set for this one send and then put back: the DHT and
// UDP trackers share the socket and keep the system default. Every send runs on the session thread,
// so no other send comes between.
[[nodiscard]] int send_datagram(
    tr_socket_t const sock,
    void const* const buf,
    size_t const buflen,
    sockaddr const* const to,
    socklen_t const tolen,
    bool const dont_fragment)
{
    auto const option = dont_fragment ? tr_net_dont_fragment_option(to->sa_family) : std::nullopt;
    auto const set_to = [sock, &option](int const& value) {
        return setsockopt(sock, option->level, option->name, reinterpret_cast<char const*>(&value), sizeof(value)) == 0;
    };
    auto old = int{};
    auto old_len = socklen_t{ sizeof(old) };
    auto const set = option && getsockopt(sock, option->level, option->name, reinterpret_cast<char*>(&old), &old_len) == 0 &&
        set_to(option->value);

    auto const len = static_cast<TR_IF_WIN32(int, size_t)>(buflen);
    // NOLINTNEXTLINE(readability-redundant-casting)
    auto const sent = ::sendto(sock, static_cast<char const*>(buf), len, 0, to, tolen);
    auto const err = sent == -1 ? sockerrno : 0;

    if (set && !set_to(old)) {
        // the DHT and UDP trackers now send with don't-fragment too
        tr_logAddWarn(fmt::format("Couldn't clear don't-fragment on the UDP socket: {}", tr_net_strerror(sockerrno)));
    }

    return err;
}

} // namespace

#ifdef HAVE_SENDMMSG
// Datagrams waiting to go out on one socket in one sendmmsg() call.
//
// With UDP_SEGMENT, consecutive datagrams to one address and of one size (the last may be
// shorter) go out as one message that the kernel splits as late as it can, as it does
// for TCP. That saves per-datagram work through the whole network stack.
class tr_session::tr_udp_core::SendQueue
{
public:
    // µTP packets stay below 1500 bytes; anything larger is sent on its own.
    static constexpr auto MaxDatagramSize = size_t{ 2048U };
    // Enough for one flush to fill a segmented message to MaxSegmentedBytes with full-size µTP packets
    // (about 44) or to MaxSegments with smaller ones. Each slot costs 2 KiB.
    static constexpr auto Capacity = size_t{ 64U };

    [[nodiscard]] static constexpr bool fits(size_t const buflen, socklen_t const tolen) noexcept
    {
        return buflen <= MaxDatagramSize && tolen <= sizeof(sockaddr_storage);
    }

    // Linux before 3.0 declares sendmmsg() but fails it with ENOSYS; syscall filters refuse it with ENOSYS
    // or EPERM. A call on no socket tells which: only a kernel that runs the call gets to EBADF.
    [[nodiscard]] static bool is_available()
    {
        // One message, not none: FreeBSD's libc reads the first one before it calls the kernel.
        static auto const available = [] {
            auto msg = mmsghdr{};
            return sendmmsg(TR_BAD_SOCKET, &msg, 1U, 0) != -1 || sockerrno == EBADF;
        }();
        return available;
    }

    // Returns true when the queue is full.
    bool add(void const* const buf, size_t const buflen, sockaddr const* const to, socklen_t const tolen)
    {
        // sendto_soon() hands what doesn't fit to sendto(), and flushes the queue once add() fills it.
        TR_ASSERT(fits(buflen, tolen));
        TR_ASSERT(size_ < Capacity);
        auto& datagram = datagrams_[size_];
        std::memcpy(std::data(datagram.buf), buf, buflen);
        std::memcpy(&datagram.to, to, tolen);
        datagram.tolen = tolen;
        iovs_[size_] = { .iov_base = std::data(datagram.buf), .iov_len = buflen };
        return ++size_ == Capacity;
    }

    // Segments sends on `sock` if the kernel can. Before Linux 4.18 it ignores UDP_SEGMENT
    // without an error and sends each message as one datagram.
    void enable_segmentation([[maybe_unused]] tr_socket_t const sock)
    {
#ifdef UDP_SEGMENT
        auto gso_size = int{};
        auto len = socklen_t{ sizeof(gso_size) };
        use_gso_ = getsockopt(sock, IPPROTO_UDP, UDP_SEGMENT, &gso_size, &len) == 0;
#endif
    }

    void flush(tr_socket_t const sock)
    {
        for (size_t next = 0; next < size_;) {
            auto const n_messages = build_messages(next);
            auto const n_sent = sendmmsg(sock, std::data(messages_), n_messages, 0);
            if (n_sent > 0) {
                next = message_ends_[n_sent - 1];
                continue;
            }
            if (n_sent == 0) {
                // Linux returns 0 only for an empty vector, which build_messages() never makes;
                // skipping the message keeps the loop finite.
                next = message_ends_[0];
                continue;
            }

            // sendmmsg() fails only when its first message does, so none of this call's messages went out.
            // Earlier calls sent everything before `next`.
            auto const error_code = sockerrno;
            if (message_ends_[0] - next > 1U && is_gso_error(error_code)) {
                // Rebuilt without segmentation, these datagrams go out on the next try;
                // the kernel fragments an oversized one.
                refuse_gso(next, error_code);
                continue;
            }
            if (is_send_buffer_full(error_code)) {
                // The rest of the queue would fail the same way. µTP takes the drop as loss and backs off.
                tr_logAddDebug(
                    fmt::format(
                        "Dropped {count} UDP datagrams: {error} ({error_code})",
                        fmt::arg("count", size_ - next),
                        fmt::arg("error", tr_net_strerror(error_code)),
                        fmt::arg("error_code", error_code)));
                break;
            }
            // Drop only the datagram that failed; the next call starts with the one after it.
            log_send_error(reinterpret_cast<sockaddr const*>(&datagrams_[next].to), error_code);
            ++next;
        }
        size_ = 0;
    }

private:
#ifdef UDP_SEGMENT
    // Linux's UDP_MAX_SEGMENTS
    static constexpr auto MaxSegments = size_t{ 64U };
    // Linux refuses a message whose IP packet exceeds 64 KiB; 1 KiB is left for the IP and UDP headers,
    // IPv4 options and IPv6 extension headers.
    static constexpr auto MaxSegmentedBytes = size_t{ 63U * 1024U };
#endif
    // How long a refusal stops segmentation: Linux's default for forgetting a learnt path MTU
    // (net.ipv4.route.mtu_expires), after which a route may take larger segments again.
    // Retrying costs one refused call.
    static constexpr auto GsoRetrySeconds = time_t{ 600 };

    [[nodiscard]] static bool constexpr is_gso_error(int const error_code) noexcept
    {
        return error_code == EMSGSIZE || error_code == EIO || error_code == EINVAL;
    }

    // The socket's send buffer (EAGAIN) or the device queue (ENOBUFS) is full.
    [[nodiscard]] static bool constexpr is_send_buffer_full(int const error_code) noexcept
    {
#if EWOULDBLOCK != EAGAIN // POSIX lets them differ; where they don't, gcc warns of a repeated test
        if (error_code == EWOULDBLOCK) {
            return true;
        }
#endif
        return error_code == EAGAIN || error_code == ENOBUFS;
    }

    // EMSGSIZE and EINVAL: the segment size exceeds the MTU towards this address, so segmentation
    // stops for it at that size and above. EIO: the route cannot offload segmentation at any size, as
    // over IPsec; a socket's peers mostly share one route, so segmentation stops for the socket.
    // So it does when more addresses refuse than gso_refused_ holds: the cause is then local, not
    // one route. Either lasts GsoRetrySeconds.
    void refuse_gso(size_t const datagram, int const error_code)
    {
        auto const now = tr_time();
        auto const until = now + GsoRetrySeconds;
        auto const segment_size = iovs_[datagram].iov_len;
        auto const* const to = reinterpret_cast<sockaddr const*>(&datagrams_[datagram].to);
        if (error_code == EIO) {
            gso_refused_until_ = until;
            log_gso_refused(to, error_code, "sending unsegmented on this socket");
            return;
        }
        if (auto const known = find_gso_refused(datagram)) {
            auto& refused = gso_refused_[*known];
            auto const expired = refused.until <= now;
            refused.segment_size = expired ? segment_size : std::min(refused.segment_size, segment_size);
            refused.until = until;
            log_gso_refused(to, error_code, "sending unsegmented to this address");
            return;
        }
        auto const refused = std::ranges::find_if(gso_refused_, [now](Destination const& known) { return known.until <= now; });
        if (refused == std::end(gso_refused_)) {
            gso_refused_until_ = until;
            log_gso_refused(
                to,
                error_code,
                fmt::format("{} other addresses refuse too, sending unsegmented on this socket", std::size(gso_refused_)));
            return;
        }
        refused->tolen = datagrams_[datagram].tolen;
        std::memcpy(&refused->to, &datagrams_[datagram].to, refused->tolen);
        refused->segment_size = segment_size;
        refused->until = until;
        log_gso_refused(to, error_code, "sending unsegmented to this address");
    }

    // Info, not a warning: the datagrams still go out unsegmented, and the user can't act on it.
    static void log_gso_refused(sockaddr const* const to, int const error_code, std::string_view const action)
    {
        tr_logAddInfo(
            fmt::format(
                "UDP segmentation refused for {address}: {error} ({error_code}); {action} for {minutes} minutes",
                fmt::arg("address", display_name(to)),
                fmt::arg("error", tr_net_strerror(error_code)),
                fmt::arg("error_code", error_code),
                fmt::arg("action", action),
                fmt::arg("minutes", GsoRetrySeconds / 60)));
    }

    // Where gso_refused_ holds the address of `datagram`, if it does.
    [[nodiscard]] std::optional<size_t> find_gso_refused(size_t const datagram) const noexcept
    {
        auto const& sent = datagrams_[datagram];
        for (size_t i = 0; i < std::size(gso_refused_); ++i) {
            if (auto const& refused = gso_refused_[i];
                refused.tolen == sent.tolen && std::memcmp(&refused.to, &sent.to, sent.tolen) == 0) {
                return i;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] bool is_gso_refused(size_t const datagram, time_t const now) const noexcept
    {
        if (now < gso_refused_until_) {
            return true;
        }
        auto const known = find_gso_refused(datagram);
        return known && now < gso_refused_[*known].until && iovs_[datagram].iov_len >= gso_refused_[*known].segment_size;
    }

    [[nodiscard]] bool same_destination(size_t const a, size_t const b) const noexcept
    {
        return datagrams_[a].tolen == datagrams_[b].tolen &&
            std::memcmp(&datagrams_[a].to, &datagrams_[b].to, datagrams_[a].tolen) == 0;
    }

    // Fills messages_ from datagram `first` on; returns how many messages it made.
    size_t build_messages(size_t const first)
    {
        [[maybe_unused]] auto const now = tr_time();
        auto n_messages = size_t{};
        for (auto start = first; start < size_; ++n_messages) {
            auto n_datagrams = size_t{ 1U };
            [[maybe_unused]] auto const segment_size = iovs_[start].iov_len;
#ifdef UDP_SEGMENT
            auto const may_segment = use_gso_ && start + n_datagrams < size_ && !is_gso_refused(start, now);
            for (auto bytes = segment_size; may_segment && start + n_datagrams < size_ && n_datagrams < MaxSegments;) {
                auto const len = iovs_[start + n_datagrams].iov_len;
                if (!same_destination(start, start + n_datagrams) || len > segment_size || bytes + len > MaxSegmentedBytes) {
                    break;
                }
                bytes += len;
                ++n_datagrams;
                if (len < segment_size) {
                    break; // only the last segment may be shorter
                }
            }
#endif

            auto& message = messages_[n_messages];
            message = {};
            message.msg_hdr.msg_name = &datagrams_[start].to;
            message.msg_hdr.msg_namelen = datagrams_[start].tolen;
            message.msg_hdr.msg_iov = &iovs_[start];
            message.msg_hdr.msg_iovlen = n_datagrams;
#ifdef UDP_SEGMENT
            if (n_datagrams > 1U) {
                auto& control = controls_[n_messages];
                message.msg_hdr.msg_control = std::data(control);
                message.msg_hdr.msg_controllen = std::size(control);
                auto* const cmsg = CMSG_FIRSTHDR(&message.msg_hdr);
                cmsg->cmsg_level = SOL_UDP;
                cmsg->cmsg_type = UDP_SEGMENT;
                cmsg->cmsg_len = CMSG_LEN(sizeof(uint16_t));
                auto const gso_size = static_cast<uint16_t>(segment_size);
                std::memcpy(CMSG_DATA(cmsg), &gso_size, sizeof(gso_size));
            }
#endif
            start += n_datagrams;
            message_ends_[n_messages] = start;
        }
        return n_messages;
    }

    struct Datagram {
        std::array<unsigned char, MaxDatagramSize> buf;
        sockaddr_storage to;
        socklen_t tolen;
    };

    std::array<Datagram, Capacity> datagrams_ = {};
    std::array<iovec, Capacity> iovs_ = {}; // contiguous, so one message can span several datagrams
    std::array<mmsghdr, Capacity> messages_ = {};
    std::array<size_t, Capacity> message_ends_ = {}; // one past each message's last datagram
#ifdef UDP_SEGMENT
    struct alignas(cmsghdr) Control : std::array<unsigned char, CMSG_SPACE(sizeof(uint16_t))> {};
    std::array<Control, Capacity> controls_ = {};
#endif
    struct Destination {
        sockaddr_storage to;
        socklen_t tolen;
        size_t segment_size; // the smallest the kernel refused; smaller segments may still go out
        time_t until; // free once passed; unused entries are 0
    };
    // Addresses the kernel refused segmented sends to. Routes with a smaller MTU, such as tunnels, are
    // few: 8 is more than one host normally reaches.
    // TODO: keep this per µTP connection instead, where its packet size lives. It needs each queued
    // datagram to know its connection, which may be destroyed before the flush.
    std::array<Destination, 8> gso_refused_ = {};
    time_t gso_refused_until_ = 0; // no segmentation on this socket before then

    size_t size_ = 0;
#ifdef UDP_SEGMENT
    bool use_gso_ = false;
#endif
};
#else
// No batched sends here: sendto_soon() always falls back to sendto().
// TODO: Windows 10 version 2004 and later can segment sends as UDP_SEGMENT does on Linux,
// with UDP_SEND_MSG_SIZE (WSASetUdpSendMessageSize()) and WSASendMsg().
class tr_session::tr_udp_core::SendQueue
{
public:
    [[nodiscard]] static constexpr bool is_available() noexcept
    {
        return false;
    }

    [[nodiscard]] static constexpr bool fits(size_t /*buflen*/, socklen_t /*tolen*/) noexcept
    {
        return false;
    }

    // NOLINTNEXTLINE(readability-convert-member-functions-to-static): same calls as the batching SendQueue
    void enable_segmentation(tr_socket_t /*sock*/)
    {
    }

    // NOLINTNEXTLINE(readability-convert-member-functions-to-static): same calls as the batching SendQueue
    bool add(void const* /*buf*/, size_t /*buflen*/, sockaddr const* /*to*/, socklen_t /*tolen*/)
    {
        return true;
    }

    void flush(tr_socket_t /*sock*/)
    {
    }
};
#endif

// BEP-32 explains why we need to bind to one IPv6 address

tr_session::tr_udp_core::tr_udp_core(tr_session& session, tr_port udp_port)
    : udp_port_{ udp_port }
    , session_{ session }
    , send_queue4_{ SendQueue::is_available() ? std::make_unique<SendQueue>() : nullptr }
    , send_queue6_{ SendQueue::is_available() ? std::make_unique<SendQueue>() : nullptr }
    , flush_timer_{ session.timerMaker().create([this] {
        is_flush_scheduled_ = false;
        flush();
    }) }
{
    if (std::empty(udp_port_)) {
        return;
    }

    // keeps the smallest known size: every µTP connection may use either socket
    auto const note_buffers = [this](int const size) {
        if (size > 0 && (receive_buffer_ == 0 || size < receive_buffer_)) {
            receive_buffer_ = size;
        }
    };

    if (!session.has_ip_protocol(TR_AF_INET)) {
        // no IPv4; do nothing
    } else if (tr_socket_t const sock = socket(PF_INET, SOCK_DGRAM, 0); is_valid_socket(sock)) {
        (void)evutil_make_listen_socket_reuseable(static_cast<evutil_socket_t>(sock));

        auto const addr = session_.bind_address(TR_AF_INET);
        auto const [ss, sslen] = tr_socket_address::to_sockaddr(addr, udp_port_);

        if (evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(sock)) != 0) {
            auto const error_code = errno;
            tr_logAddWarn(
                fmt::format(
                    "Couldn't make IPv4 socket non-blocking {address}: {error} ({error_code})",
                    fmt::arg("address", tr_socket_address::display_name(addr, udp_port_)),
                    fmt::arg("error", tr_strerror(error_code)),
                    fmt::arg("error_code", error_code)));

            tr_net_close_socket(sock);
        } else if (bind(sock, reinterpret_cast<sockaddr const*>(&ss), sslen) != 0) {
            auto const error_code = errno;
            tr_logAddWarn(
                fmt::format(
                    "Couldn't bind IPv4 socket {address}: {error} ({error_code})",
                    fmt::arg("address", tr_socket_address::display_name(addr, udp_port_)),
                    fmt::arg("error", tr_strerror(error_code)),
                    fmt::arg("error_code", error_code)));

            tr_net_close_socket(sock);
        } else {
            tr_logAddInfo(fmt::format("Bound UDP IPv4 address {:s}", tr_socket_address::display_name(addr, udp_port_)));
            session_.setSocketDiffServ(sock, TR_AF_INET);
            note_buffers(set_socket_buffers(sock, session_.allowsUTP()));
            enable_receive_coalescing(sock);
            if (send_queue4_) {
                send_queue4_->enable_segmentation(sock);
            }
            enable_receive_timestamps(sock, session_.allowsUTP());
            udp4_socket_ = sock;
#ifdef UDP_COALESCED_INFO
            wsa_recvmsg4_ = find_wsa_recvmsg(sock);
#endif
            udp4_event_.reset(
                tr::evhelpers::event_new_pri2(
                    session_.event_base(),
                    static_cast<evutil_socket_t>(udp4_socket_),
                    EV_READ | EV_PERSIST,
                    event_callback,
                    &session_));
            event_add(udp4_event_.get(), nullptr);
        }
    }

    if (!session.has_ip_protocol(TR_AF_INET6)) {
        // no IPv6; do nothing
    } else if (tr_socket_t const sock = socket(PF_INET6, SOCK_DGRAM, 0); is_valid_socket(sock)) {
        (void)evutil_make_listen_socket_reuseable(static_cast<evutil_socket_t>(sock));
        (void)tr_make_listen_socket_ipv6only(static_cast<evutil_socket_t>(sock));

        auto const addr = session_.bind_address(TR_AF_INET6);
        auto const [ss, sslen] = tr_socket_address::to_sockaddr(addr, udp_port_);

        if (evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(sock)) != 0) {
            auto const error_code = errno;
            tr_logAddWarn(
                fmt::format(
                    "Couldn't make IPv6 socket non-blocking {address}: {error} ({error_code})",
                    fmt::arg("address", tr_socket_address::display_name(addr, udp_port_)),
                    fmt::arg("error", tr_strerror(error_code)),
                    fmt::arg("error_code", error_code)));

            tr_net_close_socket(sock);
        } else if (bind(sock, reinterpret_cast<sockaddr const*>(&ss), sslen) != 0) {
            auto const error_code = errno;
            tr_logAddWarn(
                fmt::format(
                    "Couldn't bind IPv6 socket {address}: {error} ({error_code})",
                    fmt::arg("address", tr_socket_address::display_name(addr, udp_port_)),
                    fmt::arg("error", tr_strerror(error_code)),
                    fmt::arg("error_code", error_code)));

            tr_net_close_socket(sock);
        } else {
            tr_logAddInfo(fmt::format("Bound UDP IPv6 address {:s}", tr_socket_address::display_name(addr, udp_port_)));
            session_.setSocketDiffServ(sock, TR_AF_INET6);
            note_buffers(set_socket_buffers(sock, session_.allowsUTP()));
            enable_receive_coalescing(sock);
            if (send_queue6_) {
                send_queue6_->enable_segmentation(sock);
            }
            enable_receive_timestamps(sock, session_.allowsUTP());
            udp6_socket_ = sock;
#ifdef UDP_COALESCED_INFO
            wsa_recvmsg6_ = find_wsa_recvmsg(sock);
#endif
            udp6_event_.reset(
                tr::evhelpers::event_new_pri2(
                    session_.event_base(),
                    static_cast<evutil_socket_t>(udp6_socket_),
                    EV_READ | EV_PERSIST,
                    event_callback,
                    &session_));
            event_add(udp6_event_.get(), nullptr);
        }
    }

    if (!is_valid_socket(udp4_socket_) && !is_valid_socket(udp6_socket_)) {
        tr_logAddError("Couldn't create any UDP sockets.");
    }

    // At session start, tr_utp_init() applies them instead: the µTP context doesn't exist yet.
    if (session_.allowsUTP()) {
        tr_utp_set_udp_buffers(&session_, receive_buffer_);
    }
}

tr_session::tr_udp_core::~tr_udp_core()
{
    flush_timer_.reset();
    flush();

    udp6_event_.reset();

    if (is_valid_socket(udp6_socket_)) {
        tr_net_close_socket(udp6_socket_);
        udp6_socket_ = TR_BAD_SOCKET;
    }

    udp4_event_.reset();

    if (is_valid_socket(udp4_socket_)) {
        tr_net_close_socket(udp4_socket_);
        udp4_socket_ = TR_BAD_SOCKET;
    }
}

void tr_session::tr_udp_core::sendto(
    void const* buf,
    size_t buflen,
    struct sockaddr const* to,
    socklen_t const tolen,
    bool const dont_fragment) const
{
    auto err = int{};
    if (to->sa_family != AF_INET && to->sa_family != AF_INET6) {
        err = EAFNOSUPPORT;
    } else if (auto const sock = to->sa_family == AF_INET ? udp4_socket_ : udp6_socket_; !is_valid_socket(sock)) {
        // don't warn on bad sockets; the system may not support IPv6
        return;
    } else if (!has_route(session_, to)) {
        // don't try to send if we don't have a route in this IP protocol
        return;
    } else if (err = send_datagram(sock, buf, buflen, to, tolen, dont_fragment); err == 0) {
        return;
    } else if (dont_fragment && err == EMSGSIZE) {
        // Too large for the interface, or for a learnt IPv4 path MTU. Dropped here like a probe dropped
        // further along the path.
        return;
    }

    log_send_error(to, err);
}

void tr_session::tr_udp_core::sendto_soon(
    void const* buf,
    size_t buflen,
    struct sockaddr const* to,
    socklen_t const tolen,
    bool const dont_fragment)
{
    auto* queue = static_cast<SendQueue*>(nullptr);
    if (to->sa_family == AF_INET) {
        queue = send_queue4_.get();
    } else if (to->sa_family == AF_INET6) {
        queue = send_queue6_.get();
    }
    auto const sock = to->sa_family == AF_INET ? udp4_socket_ : udp6_socket_;
    if (dont_fragment || queue == nullptr || !is_valid_socket(sock) || !SendQueue::fits(buflen, tolen) ||
        !has_route(session_, to)) {
        // nothing to batch: sendto() sends it or explains why not, and sets don't-fragment for this one send
        sendto(buf, buflen, to, tolen, dont_fragment);
        return;
    }

    if (queue->add(buf, buflen, to, tolen)) {
        queue->flush(sock);
    } else if (!is_flush_scheduled_) {
        is_flush_scheduled_ = true;
        flush_timer_->start_single_shot(std::chrono::milliseconds::zero());
    }
}

void tr_session::tr_udp_core::flush()
{
    if (send_queue4_) {
        send_queue4_->flush(udp4_socket_);
    }
    if (send_queue6_) {
        send_queue6_->flush(udp6_socket_);
    }
}
