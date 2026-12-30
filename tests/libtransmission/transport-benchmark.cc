// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

// Peer transport throughput, TCP against µTP, with nothing else in the path.
//
// Two sessions in one process share one connection over loopback: session A
// writes bytes into its peer IO and session B's peer IO discards them. Both
// ends are the app's own tr_peerIo, peer sockets, bandwidth allocation and
// libutp, so the result isolates the transport from handshakes, the peer
// protocol, torrents and disk.
//
//     transport-benchmark [--transport tcp|utp|both] [--size-mib N] [--seconds N] [--sample-ms N]
//                         [--repeat N] [--timeout SECONDS] [--listen ADDRESS:PORT | --connect ADDRESS:PORT]
//                         [--idle-seconds N] [--receiver-address ADDRESS] [--peers N]
//                         [--receive-buffer BYTES] [--udp-gro on|off] [--burst-ms N --burst-kib N]
//
// --listen and --connect split the two ends across two processes, normally on two hosts, to measure
// through real network cards. The --listen side receives and the --connect side sends; start the
// --listen side first, and give both the same --transport, --size-mib and --repeat. Each prints its
// own CPU cost, from its first byte. TCP and µTP both use PORT. --seconds needs both ends in one process.
//
// --seconds streams for that long instead of a fixed size. --sample-ms prints the receive
// rate every N ms as `sample <transport> <seconds since start> <MiB/s>`, which lets a caller
// follow how the rate reacts to changes on the link. Before the first sample it prints
// `started <transport> <Unix time>`, so a caller can put samples on its own clock.
//
// --receiver-address ADDRESS binds the receiving session to that loopback address instead of 127.0.0.1,
// so a caller can tell the two directions apart: transport-link.py sends only the data through its
// bottleneck queue, and the ACKs back on a path of their own.
//
// --peers N sends to N receiving sessions at once, one connection each, as a seed serves N peers.
// Each receives --size-mib, each on a UDP socket of its own; the result row counts them together.
// It needs both ends in one process.
//
// These receiver options make the receiving sockets behave like a peer other than our own:
// - --receive-buffer BYTES sets SO_RCVBUF on each receiving session's UDP sockets, as setsockopt() takes
//   it: Linux doubles it and caps it at net.core.rmem_max. 106496 gives Linux's default of 212992.
// - --udp-gro off turns UDP_GRO off on them (Linux only), so a segmented send arrives as one queued
//   datagram per segment, as it does for a peer that doesn't coalesce its reads.
// Each prints the resulting buffer size on stderr.
//
// --burst-ms N --burst-kib K sends in bursts: every N ms the sender may queue K KiB more, and what it
// doesn't queue before the next tick is not carried over. This is how a peer with a download limit
// takes data: its window opens once a period, and the sender's congestion window goes out at once.
//
// --idle-seconds N measures what the sessions cost with nothing to send: it sleeps N seconds before the
// first connection, and again after each transfer with the connection still open. Each sleep prints
// `idle <phase> seconds=N cpu_ms_per_s=X wakeups_per_s=Y`, where wake-ups are the process's voluntary
// context switches. It needs both ends in one process and getrusage(), so not on Windows. It also needs a
// --size-mib run: a --seconds run ends with bytes still in flight, and their cost swamps the idle reading.

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring> // std::strerror()
#include <ctime>
#include <filesystem>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h> // GetProcessTimes()
#else
#include <netinet/in.h>
#include <sys/resource.h> // getrusage()
#include <sys/socket.h>
#include <unistd.h> // sysconf()
#endif

#ifdef __linux__
#include <netinet/udp.h> // UDP_GRO
#endif

#include <event2/util.h>

#include <fmt/format.h>

#ifdef WITH_UTP
#include <libutp/utp.h>
#endif

#include "libtransmission/transmission.h"

#include "libtransmission/error.h"
#include "libtransmission/file.h"
#include "libtransmission/net.h"
#include "libtransmission/peer-io.h"
#include "libtransmission/peer-socket-tcp.h"
#include "libtransmission/peer-socket-utp.h"
#include "libtransmission/quark.h"
#include "libtransmission/session.h"
#include "libtransmission/timer.h"
#include "libtransmission/utils.h" // tr_lib_init(), tr_time_msec()
#include "libtransmission/variant.h"

using namespace std::literals;

namespace
{
using Clock = std::chrono::steady_clock;

[[nodiscard]] tr_address loopbackIpv4()
{
    return *tr_address::from_string("127.0.0.1"sv);
}

struct Options {
    std::vector<std::string_view> transports = { "tcp"sv, "utp"sv };
    uint64_t size_mib = 1024U;
    std::optional<std::chrono::seconds> duration; // streams for this long instead of size_mib
    std::chrono::milliseconds sample_interval = {}; // zero: no samples
    int repeat = 1;
    std::chrono::seconds timeout = 60s;
    std::optional<tr_socket_address> listen; // receive what a --connect on another host sends
    std::optional<tr_socket_address> connect; // send to a --listen on another host
    std::chrono::seconds idle = {}; // zero: no idle measurement
    tr_address receiver_address = loopbackIpv4(); // with both ends in one process
    int peers = 1; // receiving sessions, with both ends in one process
    std::optional<int> receive_buffer; // SO_RCVBUF of the receiving sessions' UDP sockets
    bool udp_gro = true; // false: UDP_GRO off on those sockets
    std::chrono::milliseconds burst_interval = {}; // zero: no bursts
    uint64_t burst_bytes = 0;
};

struct Result {
    std::string_view transport;
    uint64_t bytes = 0;
    double connect_seconds = 0;
    double transfer_seconds = 0;
    double cpu_seconds = 0;
};

// The two ends of one measured connection. Each peer IO runs on its own session's thread.
struct Transfer {
    uint64_t total_bytes = 0;

    std::shared_ptr<tr_peerIo> sender;
    std::unique_ptr<tr::Timer> refill_timer; // sender thread only
    std::shared_ptr<tr_peerIo> receiver;

    uint64_t bytes_queued = 0; // sender thread only
    // With --burst-ms: what the sender may still queue before the next tick (sender thread only).
    std::chrono::milliseconds burst_interval = {};
    uint64_t burst_bytes = 0;
    std::optional<uint64_t> burst_left;
    std::atomic<uint64_t> bytes_received = 0;
    std::optional<Clock::time_point> first_byte_at; // receiver thread only; with --connect, the first write
    Clock::time_point last_byte_at;
    std::atomic<bool> connected = false;

    // With --connect, the receiver is on another host, and the bytes the peer IO has written stand in
    // for the bytes received. Only the sender thread writes them; the waiting thread reads them on a timeout.
    bool remote_receiver = false;
    std::atomic<uint64_t> bytes_written = 0;

    [[nodiscard]] uint64_t delivered() const noexcept
    {
        return remote_receiver ? bytes_written.load() : bytes_received.load();
    }

    [[nodiscard]] uint64_t unreceived() const noexcept
    {
        return bytes_queued - delivered();
    }

    std::optional<double> cpu_at_first_byte; // with --listen or --connect; that end's thread only

    std::promise<std::string> done; // empty on success, else an error message
    std::atomic<bool> finished = false;

    // With --seconds, the bytes received and the time when the run ended (main thread only).
    // Bytes still in flight then arrive during teardown and are not counted.
    std::optional<std::pair<uint64_t, Clock::time_point>> ended;

    void finish(std::string error)
    {
        if (!finished.exchange(true)) {
            done.set_value(std::move(error));
        }
    }
};

auto constexpr ChunkSize = size_t{ 16U } * 1024U; // one BitTorrent block
auto const Chunk = std::array<std::byte, ChunkSize>{};
auto constexpr RefillInterval = 50ms;
// Bytes sent but not yet received, at most: a peer's 500-block request queue (peer-msgs'
// PeerReqQDefault). Without a cap, an unlimited sender copies gigabytes into its output
// buffer, and that copying, not the transport, sets the rate.
auto constexpr MaxUnreceived = uint64_t{ 500U } * ChunkSize;
auto constexpr InfoHash = tr_sha1_digest_t{ std::byte{ 1 } };

// Runs `func` on `session`'s thread and waits for it.
template<typename Func>
void runBlocking(tr_session* const session, Func const& func)
{
    auto finished = std::promise<void>{};
    session->run_in_session_thread([&] {
        func();
        finished.set_value();
    });
    finished.get_future().wait();
}

// Keeps the sender's output buffer as full as its bandwidth allows, as peer-msgs does with piece data.
void refill(tr_peerIo* const io, Transfer& transfer)
{
    // A sender that kept writing after the run ended would hold up the teardown on its thread.
    if (transfer.finished) {
        return;
    }

    auto space = io->get_write_buffer_space(tr_time_msec());
    auto const burst_left = [&transfer] {
        return transfer.burst_left.value_or(UINT64_MAX);
    };
    while (
        space > 0U && transfer.bytes_queued < transfer.total_bytes && transfer.unreceived() < MaxUnreceived &&
        burst_left() > 0U) {
        auto const n = std::min<uint64_t>({ ChunkSize,
                                            space,
                                            transfer.total_bytes - transfer.bytes_queued,
                                            MaxUnreceived - transfer.unreceived(),
                                            burst_left() });
        io->write_bytes(std::data(Chunk), n, true /*is_piece_data*/);
        transfer.bytes_queued += n;
        space -= n;
        if (transfer.burst_left) {
            *transfer.burst_left -= n;
        }
    }
}

void onError(tr_peerIo* /*io*/, tr_error const& error, void* vtransfer)
{
    auto& transfer = *static_cast<Transfer*>(vtransfer);
    // A receiver on another host closes the connection once it has every byte.
    if (transfer.remote_receiver && transfer.bytes_written >= transfer.total_bytes) {
        transfer.finish({});
        return;
    }

    transfer.finish(std::string{ error.message() });
}

[[nodiscard]] double processCpuSeconds();

void onSenderWrote(tr_peerIo* const io, size_t const bytes_written, bool /*was_piece_data*/, void* vtransfer)
{
    auto& transfer = *static_cast<Transfer*>(vtransfer);
    if (transfer.remote_receiver && !transfer.first_byte_at) {
        transfer.first_byte_at = Clock::now();
        transfer.cpu_at_first_byte = processCpuSeconds();
    }
    transfer.bytes_written += bytes_written;
    // Refill once half the cap is free, not after every write: each refill reads the clock and the
    // bandwidth history, and doing that for every packet libutp takes lets the sender's own
    // bookkeeping, not the transport, set the rate on a slow CPU (a Pentium G4620: 1,000 MiB/s falling
    // to 170 within a minute, the session thread busy throughout).
    if (transfer.unreceived() < MaxUnreceived / 2U) {
        refill(io, transfer);
    }
}

ReadState onSenderReadable(tr_peerIo* const io, void* /*vtransfer*/, size_t* /*setme_piece_byte_count*/)
{
    io->read_buffer_discard();
    return ReadState::Later;
}

ReadState onReceiverReadable(tr_peerIo* const io, void* vtransfer, size_t* const setme_piece_byte_count)
{
    auto& transfer = *static_cast<Transfer*>(vtransfer);
    auto const now = Clock::now();
    if (!transfer.first_byte_at) {
        transfer.first_byte_at = now;
        transfer.cpu_at_first_byte = processCpuSeconds();
    }

    auto const n = io->read_buffer_size();
    io->read_buffer_discard(n);
    *setme_piece_byte_count = n;
    transfer.last_byte_at = now;

    if (transfer.bytes_received += n; transfer.bytes_received >= transfer.total_bytes) {
        transfer.finish({});
    }

    return ReadState::Later;
}

void startSender(tr_session* const session, Transfer& transfer, std::shared_ptr<tr_peerIo> io)
{
    transfer.sender = std::move(io);
    transfer.sender->set_callbacks(onSenderReadable, onSenderWrote, onError, &transfer);
    auto const bursting = transfer.burst_interval > std::chrono::milliseconds::zero();
    if (bursting) {
        transfer.burst_left = transfer.burst_bytes;
    }
    refill(transfer.sender.get(), transfer);

    // Write callbacks alone leave the buffer empty once a bandwidth period's budget is spent,
    // so also refill on a timer, as peer-msgs does on its pulse. With bursts, the timer opens each burst.
    transfer.refill_timer = session->timerMaker().create([&transfer] {
        if (transfer.burst_left) {
            transfer.burst_left = transfer.burst_bytes;
        }
        refill(transfer.sender.get(), transfer);
    });
    transfer.refill_timer->start_repeating(bursting ? transfer.burst_interval : RefillInterval);
}

void startReceiver(tr_session* const session, Transfer& transfer, std::shared_ptr<tr_peer_socket> socket)
{
    transfer.receiver = tr_peerIo::new_incoming(session, &session->top_bandwidth_, std::move(socket));
    transfer.receiver->set_callbacks(onReceiverReadable, nullptr, onError, &transfer);
    transfer.connected = true;
}

#ifdef WITH_UTP
// The receiving sessions' µTP accepts go to the benchmark instead of their peer managers: each to the
// transfer in its session's slot. run() lists every receiving session before any connects, and each
// slot is then set and read only on its own session's thread.
std::vector<std::pair<tr_session*, Transfer*>> utp_transfers;

[[nodiscard]] Transfer*& utpTransfer(tr_session const* const session)
{
    return std::ranges::find(utp_transfers, session, &std::pair<tr_session*, Transfer*>::first)->second;
}

uint64_t onUtpAccept(utp_callback_arguments* const args)
{
    auto* const session = static_cast<tr_session*>(utp_context_get_userdata(args->context));
    auto* const transfer = utpTransfer(session);
    auto storage = sockaddr_storage{};
    auto len = socklen_t{ sizeof(storage) };
    utp_getpeername(args->socket, reinterpret_cast<sockaddr*>(&storage), &len);
    auto const address = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&storage));
    // A second connection, such as a scan of the --listen port, would replace the measured one.
    if (transfer == nullptr || transfer->receiver || !address) {
        utp_close(args->socket);
        return 0;
    }

    startReceiver(
        session,
        *transfer,
        tr_peer_socket_utp::create(*address, args->socket, session->timerMaker(), session->utp_receive_window));
    return 0;
}

// libutp's built-in clock keeps unguarded process-wide state. A daemon has one µTP context,
// but this benchmark runs two on two threads, which would race on that state and skew the
// delay samples that LEDBAT congestion control reacts to.
uint64_t utpMilliseconds(utp_callback_arguments* /*args*/)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

uint64_t utpMicroseconds(utp_callback_arguments* /*args*/)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

void useThreadSafeUtpClock(tr_session* const session)
{
    runBlocking(session, [session] {
        utp_set_callback(session->utp_context, UTP_GET_MILLISECONDS, utpMilliseconds);
        utp_set_callback(session->utp_context, UTP_GET_MICROSECONDS, utpMicroseconds);
    });
}
#endif

// A TCP listener that the benchmark accepts on itself, bypassing the receiving session's own listener.
class Listener
{
public:
    explicit Listener(tr_socket_address const& at)
    {
        auto [addr, len] = at.to_sockaddr();
        sock_ = socket(addr.ss_family, SOCK_STREAM, 0);
        if (!is_valid_socket(sock_) || evutil_make_listen_socket_reuseable(sock_) != 0 ||
            bind(sock_, reinterpret_cast<sockaddr*>(&addr), len) != 0 || listen(sock_, 1) != 0 ||
            getsockname(sock_, reinterpret_cast<sockaddr*>(&addr), &len) != 0 || evutil_make_socket_nonblocking(sock_) != 0) {
            if (is_valid_socket(sock_)) {
                tr_net_close_socket(sock_);
            }
            throw std::runtime_error{ "couldn't open a TCP listener on " + at.display_name() };
        }
        address_ = *tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&addr));
    }

    Listener(Listener const&) = delete;
    Listener& operator=(Listener const&) = delete;
    Listener(Listener&&) = delete;
    Listener& operator=(Listener&&) = delete;

    ~Listener()
    {
        tr_net_close_socket(sock_);
    }

    [[nodiscard]] constexpr auto const& address() const noexcept
    {
        return address_;
    }

    [[nodiscard]] constexpr auto sock() const noexcept
    {
        return sock_;
    }

private:
    tr_socket_t sock_ = TR_BAD_SOCKET;
    tr_socket_address address_;
};

// Whether a socket of this type can bind this address now. Only a port in use counts as no: where the
// host lacks the address family or the address, such as ::1 with IPv6 turned off, the session's own
// bind fails too, and it carries on without it.
[[nodiscard]] bool canBind(tr_socket_address const& at, int const type)
{
    auto [addr, len] = at.to_sockaddr();
    auto const sock = socket(addr.ss_family, type, 0);
    if (!is_valid_socket(sock)) {
        return true;
    }
    auto const in_use = bind(sock, reinterpret_cast<sockaddr*>(&addr), len) != 0 && sockerrno == EADDRINUSE;
    tr_net_close_socket(sock);
    return !in_use;
}

// A port that a session can bind for TCP and UDP on both its addresses. A session that picks its own
// (peer-port-random-on-start) doesn't check, so dozens of benchmarks on one host collide. The kernel
// picks a free UDP port on ipv4; the other three binds are checked. Another process can still take the
// port before the session binds it, but the kernel's random pick makes that unlikely.
[[nodiscard]] tr_port freePort(tr_address const& ipv4, tr_address const& ipv6)
{
    // A port free for UDP is rarely taken for TCP or on the other address, so a few tries are plenty.
    for (int attempt = 0; attempt < 16; ++attempt) {
        auto [addr, len] = tr_socket_address{ ipv4, tr_port{} }.to_sockaddr();
        auto const udp = socket(addr.ss_family, SOCK_DGRAM, 0);
        if (!is_valid_socket(udp)) {
            break;
        }
        auto port = tr_port{};
        if (bind(udp, reinterpret_cast<sockaddr*>(&addr), len) == 0 &&
            getsockname(udp, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            port = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&addr))->port();
        }
        auto const usable = !port.empty() && canBind({ ipv4, port }, SOCK_STREAM) && canBind({ ipv6, port }, SOCK_DGRAM) &&
            canBind({ ipv6, port }, SOCK_STREAM);
        tr_net_close_socket(udp);
        if (usable) {
            return port;
        }
    }
    throw std::runtime_error{ "couldn't find a free port on " + ipv4.display_name() };
}

// Where a session binds: the given loopback address when both ends share the process, any address for
// --connect, and the given address and port for --listen.
enum class Bind : uint8_t {
    Loopback,
    Any,
    Listen,
};

class Session
{
public:
    explicit Session(
        std::filesystem::path const& config_dir,
        Bind const bind = Bind::Loopback,
        tr_socket_address const& at = {})
    {
        std::filesystem::create_directories(config_dir / "Downloads");
        auto settings = tr::Settings{};
        settings.insert_or_assign(TR_KEY_download_dir, (config_dir / "Downloads").string());
        auto ipv4 = bind == Bind::Loopback ? "127.0.0.1"s : "0.0.0.0"s;
        auto ipv6 = bind == Bind::Loopback ? "::1"s : "::"s;
        if (bind != Bind::Any) {
            (at.address().is_ipv4() ? ipv4 : ipv6) = at.address().display_name();
        }
        if (bind == Bind::Listen) {
            settings.insert_or_assign(TR_KEY_peer_port, at.port().host());
        } else if (bind == Bind::Loopback) {
            auto const port = freePort(*tr_address::from_string(ipv4), *tr_address::from_string(ipv6));
            settings.insert_or_assign(TR_KEY_peer_port, port.host());
        }
        settings.insert_or_assign(TR_KEY_bind_address_ipv4, ipv4);
        settings.insert_or_assign(TR_KEY_bind_address_ipv6, ipv6);
        settings.insert_or_assign(TR_KEY_peer_port_random_on_start, bind == Bind::Any);
        settings.insert_or_assign(TR_KEY_port_forwarding_enabled, false);
        settings.insert_or_assign(TR_KEY_dht_enabled, false);
        settings.insert_or_assign(TR_KEY_lpd_enabled, false);
        // With --listen, the benchmark's own TCP listener takes the session's peer port.
        settings.insert_or_assign(TR_KEY_tcp_enabled, bind != Bind::Listen);
        settings.insert_or_assign(TR_KEY_utp_enabled, true);
        settings.insert_or_assign(TR_KEY_message_level, TR_LOG_ERROR);
        settings.insert_or_assign(TR_KEY_ip_endpoints_ipv4, tr_variant::Vector{});
        settings.insert_or_assign(TR_KEY_ip_endpoints_ipv6, tr_variant::Vector{});
        session_ = tr_sessionInit(config_dir.string(), false, settings);
    }

    Session(Session const&) = delete;
    Session& operator=(Session const&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;

    ~Session()
    {
        tr_sessionClose(session_, 1.0);
    }

    [[nodiscard]] constexpr tr_session* get() const noexcept
    {
        return session_;
    }

private:
    tr_session* session_;
};

// NaN when the clock can't be read, so the CPU columns print nan, not a wrong number.
[[nodiscard]] double processCpuSeconds()
{
#ifdef _WIN32
    // MSVC's std::clock() is wall time.
    auto creation = FILETIME{};
    auto exit = FILETIME{};
    auto kernel = FILETIME{};
    auto user = FILETIME{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user) == 0) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    auto const ticks = [](FILETIME const& ft) {
        return (static_cast<uint64_t>(ft.dwHighDateTime) << 32U) | ft.dwLowDateTime;
    };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 1e7; // 100 ns ticks
#else
    auto const ticks = std::clock();
    if (ticks == static_cast<std::clock_t>(-1)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return static_cast<double>(ticks) / CLOCKS_PER_SEC;
#endif
}

#ifndef _WIN32
// Applies --receive-buffer and --udp-gro to the UDP sockets that `session` bound to `bound4` and `bound6`
// at its peer port. tr_udp_core keeps its sockets to itself, so they are found among the process's.
void tuneReceiveSockets(tr_session* const session, tr_address const& bound4, tr_address const& bound6, Options const& options)
{
    if (!options.receive_buffer && options.udp_gro) {
        return;
    }
    auto const port = tr_port::from_host(tr_sessionGetPeerPort(session));
    auto const fail = [](std::string_view const call) {
        auto const error_code = errno;
        return std::runtime_error{ fmt::format("{}: {} ({})", call, std::strerror(error_code), error_code) };
    };
    auto const open_max = sysconf(_SC_OPEN_MAX);
    // RLIM_INFINITY reads as -1; the session's sockets are among the first few hundred.
    auto const fd_end = open_max > 0 ? std::min(open_max, long{ 65536 }) : long{ 65536 };
    auto tuned = 0;
    for (int fd = 0; fd < fd_end; ++fd) {
        auto type = int{};
        auto type_len = socklen_t{ sizeof(type) };
        auto storage = sockaddr_storage{};
        auto len = socklen_t{ sizeof(storage) };
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_len) != 0 || type != SOCK_DGRAM ||
            getsockname(fd, reinterpret_cast<sockaddr*>(&storage), &len) != 0) {
            continue;
        }
        auto const at = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&storage));
        if (!at || (*at != tr_socket_address{ bound4, port } && *at != tr_socket_address{ bound6, port })) {
            continue;
        }
        if (options.receive_buffer &&
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &*options.receive_buffer, sizeof(*options.receive_buffer)) != 0) {
            throw fail("setsockopt(SO_RCVBUF)");
        }
#ifdef UDP_GRO
        if (int const off = 0; !options.udp_gro && setsockopt(fd, IPPROTO_UDP, UDP_GRO, &off, sizeof(off)) != 0) {
            throw fail("setsockopt(UDP_GRO)");
        }
#endif
        auto rcvbuf = int{};
        auto rcvbuf_len = socklen_t{ sizeof(rcvbuf) };
        if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &rcvbuf_len) != 0) {
            throw fail("getsockopt(SO_RCVBUF)");
        }
        fmt::print(
            stderr,
            "receiver {}: SO_RCVBUF {} bytes, UDP_GRO {}\n",
            at->display_name(),
            rcvbuf,
            options.udp_gro ? "on" : "off");
        ++tuned;
    }
    if (tuned == 0) {
        throw std::runtime_error{ fmt::format("found no UDP socket on port {} to set up", port.host()) };
    }
}
#endif

// Sleeps for --idle-seconds and prints the process's CPU time and voluntary context switches
// (wake-ups of its threads) over that time, per second. parseOptions() rejects --idle-seconds on Windows.
void measureIdle([[maybe_unused]] std::string_view const phase, [[maybe_unused]] Options const& options)
{
#ifndef _WIN32
    if (options.idle == std::chrono::seconds::zero()) {
        return;
    }
    auto const switches = [] -> std::optional<long> {
        auto usage = rusage{};
        if (getrusage(RUSAGE_SELF, &usage) != 0) {
            fmt::print(stderr, "getrusage: {} ({})\n", std::strerror(errno), errno);
            return {};
        }
        // glibc declares ru_nvcsw in an anonymous union, beside a padding word.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access)
        return usage.ru_nvcsw;
    };
    auto const cpu_before = processCpuSeconds();
    auto const switches_before = switches();
    std::this_thread::sleep_for(options.idle);
    auto const cpu_after = processCpuSeconds();
    auto const switches_after = switches();
    if (!switches_before || !switches_after) {
        return;
    }
    auto const seconds = static_cast<double>(options.idle.count());
    fmt::print(
        "idle {} seconds={:.0f} cpu_ms_per_s={:.3f} wakeups_per_s={:.1f}\n",
        phase,
        seconds,
        (cpu_after - cpu_before) * 1000.0 / seconds,
        static_cast<double>(*switches_after - *switches_before) / seconds);
    (void)std::fflush(stdout);
#endif
}

// Prints why a transfer failed and returns true, or returns false if it succeeded.
// A transfer that ended without its first byte failed with `nothing`.
[[nodiscard]] bool transferFailed(
    std::string_view const transport,
    Transfer const& transfer,
    std::string error,
    std::string_view const nothing)
{
    if (std::empty(error) && !transfer.first_byte_at) {
        error = nothing;
    }
    if (std::empty(error)) {
        return false;
    }
    fmt::print(stderr, "{}: {}\n", transport, error);
    return true;
}

// Tear down on each session's thread, where its callbacks run.
void stopSender(tr_session* const session, Transfer& transfer)
{
    runBlocking(session, [&] {
        transfer.refill_timer.reset();
        if (transfer.sender) {
            transfer.sender->clear_callbacks();
            transfer.sender.reset();
        }
    });
}

void stopReceiver(tr_session* const session, Transfer& transfer)
{
    runBlocking(session, [&] {
        if (transfer.receiver) {
            transfer.receiver->clear_callbacks();
            transfer.receiver.reset();
        }
#ifdef WITH_UTP
        utpTransfer(session) = nullptr;
#endif
    });
}

// Waits for every transfer to finish, or for --seconds to pass, printing samples on the way.
// `done` holds each transfer's future, in the same order. Returns the first error message, or an
// empty string on success.
[[nodiscard]] std::string wait(
    std::vector<Transfer*> const& transfers,
    std::vector<std::future<std::string>>& done,
    std::string_view const transport,
    Clock::time_point const started,
    Options const& options)
{
    auto const deadline = started + (options.duration ? *options.duration : options.timeout);
    auto const sampling = options.sample_interval > std::chrono::milliseconds::zero();
    auto next_sample = started + options.sample_interval;
    auto sampled_at = started;
    auto sampled_bytes = uint64_t{};
    auto const sum = [&transfers](auto const& bytes) {
        auto total = uint64_t{};
        for (auto const* const transfer : transfers) {
            total += bytes(*transfer);
        }
        return total;
    };

    if (sampling) {
        auto const since_epoch = std::chrono::system_clock::now() - (Clock::now() - started);
        fmt::print("started {} {:.3f}\n", transport, std::chrono::duration<double>{ since_epoch.time_since_epoch() }.count());
    }

    // A future is valid until its result is taken.
    auto const pending = [&done] {
        return std::ranges::find_if(done, [](auto const& future) { return future.valid(); });
    };
    for (;;) {
        auto const wake = sampling ? std::min(next_sample, deadline) : deadline;
        for (
            auto next = pending(); next != std::end(done) && next->wait_until(wake) == std::future_status::ready;
            next = pending()) {
            if (auto error = next->get(); !std::empty(error)) {
                return error;
            }
        }
        if (pending() == std::end(done)) {
            return {};
        }

        if (auto const now = Clock::now(); sampling && now >= next_sample) {
            // A late wakeup makes one longer sample; the ticks it overslept are skipped, since
            // samples taken back to back would cover almost no time and read as a stall.
            auto const bytes = sum([](Transfer const& transfer) { return transfer.bytes_received.load(); });
            auto const seconds = std::chrono::duration<double>{ now - sampled_at }.count();
            fmt::print(
                "sample {} {:.3f} {:.3f}\n",
                transport,
                std::chrono::duration<double>{ now - started }.count(),
                static_cast<double>(bytes - sampled_bytes) / (1024.0 * 1024.0) / seconds);
            (void)std::fflush(stdout);
            sampled_bytes = bytes;
            sampled_at = now;
            while (next_sample <= now) {
                next_sample += options.sample_interval;
            }
        }

        if (auto const now = Clock::now(); now >= deadline) {
            if (options.duration) {
                for (auto* const transfer : transfers) {
                    transfer->ended.emplace(transfer->bytes_received.load(), now);
                    transfer->finish({});
                }
                // an error that came in after wait_until() returned wins
                for (auto next = pending(); next != std::end(done); next = pending()) {
                    if (auto error = next->get(); !std::empty(error)) {
                        return error;
                    }
                }
                return {};
            }
            return "timed out after " + std::to_string(sum([](Transfer const& transfer) { return transfer.delivered(); })) +
                " bytes";
        }
    }
}

[[nodiscard]] std::optional<Result> measure(
    Session const& sender,
    std::vector<std::unique_ptr<Session>> const& receivers,
    std::string_view const transport,
    Options const& options)
{
    auto transfers = std::vector<std::unique_ptr<Transfer>>{};
    auto done = std::vector<std::future<std::string>>{};
    for (size_t i = 0; i < std::size(receivers); ++i) {
        auto& transfer = *transfers.emplace_back(std::make_unique<Transfer>());
        transfer.total_bytes = options.duration ? UINT64_MAX : options.size_mib * 1024U * 1024U;
        transfer.burst_interval = options.burst_interval;
        transfer.burst_bytes = options.burst_bytes;
        done.emplace_back(transfer.done.get_future());
    }
    auto const connected = [&transfers] {
        return std::ranges::all_of(transfers, [](auto const& transfer) { return transfer->receiver || transfer->finished; });
    };

    auto const cpu_started = processCpuSeconds();
    auto const started = Clock::now();

    auto listeners = std::vector<std::unique_ptr<Listener>>{};
    if (transport == "tcp"sv) {
        for (auto& transfer : transfers) {
            auto const& listener = listeners.emplace_back(
                std::make_unique<Listener>(tr_socket_address{ options.receiver_address, tr_port{} }));
            runBlocking(sender.get(), [&] {
                auto* const session = sender.get();
                if (auto io = tr_peerIo::new_outgoing(
                        session,
                        &session->top_bandwidth_,
                        listener->address(),
                        InfoHash,
                        false /*seed*/,
                        false /*utp*/)) {
                    startSender(session, *transfer, std::move(io));
                }
            });
        }
        auto const deadline = Clock::now() + options.timeout;
        while (
            std::ranges::all_of(transfers, [](auto const& transfer) { return transfer->sender != nullptr; }) && !connected() &&
            Clock::now() < deadline) {
            for (size_t i = 0; i < std::size(transfers); ++i) {
                auto& transfer = *transfers[i];
                auto* const session = receivers[i]->get();
                runBlocking(session, [&] {
                    if (transfer.receiver) {
                        return;
                    }
                    if (auto incoming = tr_netAccept(listeners[i]->sock())) {
                        auto& [socket_address, sock] = *incoming;
                        startReceiver(session, transfer, tr_peer_socket_tcp::create(*session, socket_address, sock));
                    }
                });
            }
            std::this_thread::sleep_for(1ms);
        }
    } else {
#ifdef WITH_UTP
        for (size_t i = 0; i < std::size(transfers); ++i) {
            auto* const session = receivers[i]->get();
            runBlocking(session, [&] {
                utpTransfer(session) = transfers[i].get();
                utp_set_callback(session->utp_context, UTP_ON_ACCEPT, onUtpAccept);
            });
            auto const port = tr_port::from_host(tr_sessionGetPeerPort(session));
            runBlocking(sender.get(), [&] {
                auto* const sending = sender.get();
                if (auto io = tr_peerIo::new_outgoing_utp(
                        sending,
                        &sending->top_bandwidth_,
                        tr_socket_address{ options.receiver_address, port },
                        InfoHash,
                        false /*seed*/)) {
                    startSender(sending, *transfers[i], std::move(io));
                }
            });
        }
#else
        fmt::print(stderr, "this build has no µTP support\n");
        return {};
#endif
    }

    auto error = std::string{};
    if (!std::ranges::all_of(transfers, [](auto const& transfer) { return transfer->sender != nullptr; })) {
        error = "couldn't open the outgoing connection";
    } else {
        auto waiting = std::vector<Transfer*>{};
        for (auto const& transfer : transfers) {
            waiting.push_back(transfer.get());
        }
        error = wait(waiting, done, transport, started, options);
    }
    auto const cpu_seconds = processCpuSeconds() - cpu_started;

    if (std::empty(error) && options.idle > std::chrono::seconds::zero()) {
        // The connections stay open with nothing to send.
        runBlocking(sender.get(), [&] {
            for (auto& transfer : transfers) {
                transfer->refill_timer.reset();
            }
        });
        measureIdle(std::string{ transport } + "-connected", options);
    }

    for (size_t i = 0; i < std::size(transfers); ++i) {
        stopSender(sender.get(), *transfers[i]);
        stopReceiver(receivers[i]->get(), *transfers[i]);
    }

    // The error, if any, is the whole run's; each transfer must also have received something.
    if (transferFailed(transport, *transfers.front(), std::move(error), "received nothing"sv) ||
        std::ranges::any_of(transfers, [transport](auto const& transfer) {
            return transferFailed(transport, *transfer, {}, "received nothing"sv);
        })) {
        return {};
    }

    auto const seconds = [](auto const from, auto const to) {
        return std::chrono::duration<double>{ to - from }.count();
    };
    auto bytes = uint64_t{};
    auto first_byte_at = *transfers.front()->first_byte_at;
    auto last_byte_at = Clock::time_point{};
    for (auto const& transfer : transfers) {
        bytes += transfer->ended ? transfer->ended->first : transfer->bytes_received.load();
        first_byte_at = std::min(first_byte_at, *transfer->first_byte_at);
        last_byte_at = std::max(last_byte_at, transfer->ended ? transfer->ended->second : transfer->last_byte_at);
    }
    return Result{
        .transport = transport,
        .bytes = bytes,
        .connect_seconds = seconds(started, first_byte_at),
        .transfer_seconds = seconds(first_byte_at, last_byte_at),
        .cpu_seconds = cpu_seconds,
    };
}

// How long --listen waits for each connection. The first one waits for the other host to start.
auto constexpr AcceptWait = 600s;
// --connect waits this long before each connection, so the --listen side is ready for it.
auto constexpr ConnectDelay = 1s;

// --listen: receives one connection's bytes from a --connect on another host.
[[nodiscard]] std::optional<Result> measureReceive(
    Session const& receiver,
    Listener const* const listener,
    std::string_view const transport,
    Options const& options)
{
    auto transfer = Transfer{};
    transfer.total_bytes = options.size_mib * 1024U * 1024U;
    auto done = std::vector<std::future<std::string>>{};
    done.emplace_back(transfer.done.get_future());
    auto* const session = receiver.get();

#ifdef WITH_UTP
    if (transport == "utp"sv) {
        runBlocking(session, [&] {
            utpTransfer(session) = &transfer;
            utp_set_callback(session->utp_context, UTP_ON_ACCEPT, onUtpAccept);
        });
    }
#else
    if (transport == "utp"sv) {
        fmt::print(stderr, "this build has no µTP support\n");
        return {};
    }
#endif

    auto const accept_deadline = Clock::now() + AcceptWait;
    while (!transfer.connected && Clock::now() < accept_deadline) {
        if (transport == "tcp"sv) {
            runBlocking(session, [&] {
                if (auto incoming = tr_netAccept(listener->sock())) {
                    auto& [socket_address, sock] = *incoming;
                    startReceiver(session, transfer, tr_peer_socket_tcp::create(*session, socket_address, sock));
                }
            });
        }
        std::this_thread::sleep_for(1ms);
    }

    auto error = std::string{};
    if (!transfer.connected) {
        error = fmt::format("nothing connected within {} s", AcceptWait.count());
    } else {
        error = wait({ &transfer }, done, transport, Clock::now(), options);
    }
    stopReceiver(session, transfer);

    if (transferFailed(transport, transfer, std::move(error), "received nothing"sv)) {
        return {};
    }

    return Result{
        .transport = transport,
        .bytes = transfer.bytes_received.load(),
        .connect_seconds = 0.0, // the --connect side measures it
        .transfer_seconds = std::chrono::duration<double>{ transfer.last_byte_at - *transfer.first_byte_at }.count(),
        .cpu_seconds = processCpuSeconds() - *transfer.cpu_at_first_byte,
    };
}

// --connect: sends one connection's bytes to a --listen on another host, until it closes the connection.
[[nodiscard]] std::optional<Result> measureSend(
    Session const& sender,
    tr_socket_address const& peer,
    std::string_view const transport,
    Options options)
{
    options.sample_interval = {}; // the receiving side samples
    auto transfer = Transfer{};
    transfer.total_bytes = options.size_mib * 1024U * 1024U;
    transfer.remote_receiver = true;
    transfer.burst_interval = options.burst_interval;
    transfer.burst_bytes = options.burst_bytes;
    auto done = std::vector<std::future<std::string>>{};
    done.emplace_back(transfer.done.get_future());
    auto* const session = sender.get();

    std::this_thread::sleep_for(ConnectDelay);
    auto const started = Clock::now();
    runBlocking(session, [&] {
        auto io = transport == "tcp"sv ?
            tr_peerIo::new_outgoing(session, &session->top_bandwidth_, peer, InfoHash, false /*seed*/, false /*utp*/) :
            tr_peerIo::new_outgoing_utp(session, &session->top_bandwidth_, peer, InfoHash, false /*seed*/);
        if (io) {
            startSender(session, transfer, std::move(io));
        }
    });

    auto error = std::string{};
    if (!transfer.sender) {
        error = "couldn't open the outgoing connection";
    } else {
        error = wait({ &transfer }, done, transport, started, options);
    }
    auto const ended = Clock::now();
    auto const cpu_ended = processCpuSeconds();
    stopSender(session, transfer);

    if (transferFailed(transport, transfer, std::move(error), "sent nothing"sv)) {
        return {};
    }

    return Result{
        .transport = transport,
        .bytes = transfer.total_bytes,
        .connect_seconds = std::chrono::duration<double>{ *transfer.first_byte_at - started }.count(),
        .transfer_seconds = std::chrono::duration<double>{ ended - *transfer.first_byte_at }.count(),
        .cpu_seconds = cpu_ended - *transfer.cpu_at_first_byte,
    };
}

[[nodiscard]] std::optional<Options> parseOptions(int const argc, char** const argv)
{
    auto options = Options{};
    auto const parse_number = [](std::string_view const sv, auto& setme) {
        auto const [ptr, ec] = std::from_chars(std::data(sv), std::data(sv) + std::size(sv), setme);
        return ec == std::errc{} && ptr == std::data(sv) + std::size(sv) && setme > 0;
    };

    for (int i = 1; i < argc; i += 2) {
        auto const arg = std::string_view{ argv[i] };
        auto const value = i + 1 < argc ? std::string_view{ argv[i + 1] } : std::string_view{};
        auto seconds = int64_t{};
        auto msec = int64_t{};
        if (arg == "--transport"sv && (value == "tcp"sv || value == "utp"sv)) {
            options.transports = { value };
        } else if (arg == "--transport"sv && value == "both"sv) {
            options.transports = { "tcp"sv, "utp"sv };
        } else if (auto mib = uint64_t{}; arg == "--size-mib"sv && parse_number(value, mib)) {
            options.size_mib = mib;
        } else if (arg == "--seconds"sv && parse_number(value, seconds)) {
            options.duration = std::chrono::seconds{ seconds };
        } else if (arg == "--sample-ms"sv && parse_number(value, msec)) {
            options.sample_interval = std::chrono::milliseconds{ msec };
        } else if (auto repeat = int{}; arg == "--repeat"sv && parse_number(value, repeat)) {
            options.repeat = repeat;
        } else if (arg == "--timeout"sv && parse_number(value, seconds)) {
            options.timeout = std::chrono::seconds{ seconds };
        } else if (auto at = tr_socket_address::from_string(value); arg == "--listen"sv && at) {
            options.listen = at;
        } else if (arg == "--connect"sv && at) {
            options.connect = at;
        } else if (arg == "--idle-seconds"sv && parse_number(value, seconds)) {
            options.idle = std::chrono::seconds{ seconds };
        } else if (auto address = tr_address::from_string(value); arg == "--receiver-address"sv && address) {
            options.receiver_address = *address;
        } else if (auto peers = int{}; arg == "--peers"sv && parse_number(value, peers)) {
            options.peers = peers;
        } else if (auto bytes = int{}; arg == "--receive-buffer"sv && parse_number(value, bytes)) {
            options.receive_buffer = bytes;
        } else if (arg == "--udp-gro"sv && (value == "on"sv || value == "off"sv)) {
            options.udp_gro = value == "on"sv;
        } else if (arg == "--burst-ms"sv && parse_number(value, msec)) {
            options.burst_interval = std::chrono::milliseconds{ msec };
        } else if (auto kib = uint64_t{}; arg == "--burst-kib"sv && parse_number(value, kib)) {
            options.burst_bytes = kib * 1024U;
        } else {
            fmt::print(
                stderr,
                "usage: {} [--transport tcp|utp|both] [--size-mib N] [--seconds N] [--sample-ms N] [--repeat N] "
                "[--timeout SECONDS] [--listen ADDRESS:PORT | --connect ADDRESS:PORT] [--idle-seconds N] "
                "[--receiver-address ADDRESS] [--peers N] [--receive-buffer BYTES] [--udp-gro on|off] "
                "[--burst-ms N --burst-kib N]\n",
                argv[0]);
            return {};
        }
    }

    if (options.listen && options.connect) {
        fmt::print(stderr, "--listen and --connect are the two ends: give each process one\n");
        return {};
    }
    if ((options.listen || options.connect) && options.duration) {
        fmt::print(stderr, "--seconds needs both ends in one process\n");
        return {};
    }
    if ((options.listen || options.connect) && options.idle > std::chrono::seconds::zero()) {
        fmt::print(stderr, "--idle-seconds needs both ends in one process\n");
        return {};
    }
    if ((options.listen || options.connect) && options.receiver_address != loopbackIpv4()) {
        fmt::print(stderr, "--receiver-address needs both ends in one process\n");
        return {};
    }
    if ((options.listen || options.connect) && options.peers > 1) {
        fmt::print(stderr, "--peers needs both ends in one process\n");
        return {};
    }
    if (options.connect && (options.receive_buffer || !options.udp_gro)) {
        fmt::print(stderr, "--receive-buffer and --udp-gro set up the receiving end: give them to --listen\n");
        return {};
    }
    if ((options.burst_interval > std::chrono::milliseconds::zero()) != (options.burst_bytes > 0U)) {
        fmt::print(stderr, "--burst-ms and --burst-kib go together\n");
        return {};
    }
    if (options.listen && options.burst_bytes > 0U) {
        fmt::print(stderr, "--burst-ms sets up the sending end: give it to --connect\n");
        return {};
    }
#ifdef _WIN32
    if (options.receive_buffer || !options.udp_gro) {
        fmt::print(stderr, "--receive-buffer and --udp-gro are not available on Windows\n");
        return {};
    }
#elif !defined(UDP_GRO)
    if (!options.udp_gro) {
        fmt::print(stderr, "--udp-gro needs UDP_GRO, which only Linux has\n");
        return {};
    }
#endif
    if (options.duration && options.idle > std::chrono::seconds::zero()) {
        fmt::print(stderr, "--idle-seconds needs a --size-mib run: --seconds ends with bytes still in flight\n");
        return {};
    }
#ifdef _WIN32
    if (options.idle > std::chrono::seconds::zero()) {
        fmt::print(stderr, "--idle-seconds needs getrusage(), which Windows doesn't have\n");
        return {};
    }
#endif

    return options;
}

int run(int argc, char** argv)
{
    auto const options = parseOptions(argc, argv);
    if (!options) {
        return 2;
    }

    auto config_template = (std::filesystem::temp_directory_path() / "transport-benchmark-XXXXXX").string();
    if (!tr_sys_dir_create_temp(std::data(config_template))) {
        fmt::print(stderr, "couldn't create a temporary directory\n");
        return 1;
    }
    auto const root = std::filesystem::path{ config_template };

    auto results = std::vector<Result>{};
    auto failed = false;
    if (options->listen) {
        auto const receiver = Session{ root / "receiver", Bind::Listen, *options->listen };
#ifndef _WIN32
        // --listen binds the one address it is given; its other family keeps the wildcard.
        auto const& listen_address = options->listen->address();
        tuneReceiveSockets(
            receiver.get(),
            listen_address.is_ipv4() ? listen_address : *tr_address::from_string("0.0.0.0"sv),
            listen_address.is_ipv4() ? *tr_address::from_string("::"sv) : listen_address,
            *options);
#endif
#ifdef WITH_UTP
        utp_transfers.emplace_back(receiver.get(), nullptr);
#endif
        auto listener = std::optional<Listener>{};
        if (std::ranges::find(options->transports, "tcp"sv) != std::end(options->transports)) {
            listener.emplace(*options->listen);
        }
#ifdef WITH_UTP
        useThreadSafeUtpClock(receiver.get());
#endif
        fmt::print("listening on {}\n", options->listen->display_name());
        (void)std::fflush(stdout);
        for (int round = 0; round < options->repeat && !failed; ++round) {
            for (auto const transport : options->transports) {
                if (auto result = measureReceive(receiver, listener ? &*listener : nullptr, transport, *options)) {
                    results.emplace_back(*result);
                } else {
                    failed = true;
                    break;
                }
            }
        }
    } else if (options->connect) {
        auto const sender = Session{ root / "sender", Bind::Any };
#ifdef WITH_UTP
        useThreadSafeUtpClock(sender.get());
#endif
        for (int round = 0; round < options->repeat && !failed; ++round) {
            for (auto const transport : options->transports) {
                if (auto result = measureSend(sender, *options->connect, transport, *options)) {
                    results.emplace_back(*result);
                } else {
                    failed = true;
                    break;
                }
            }
        }
    } else {
        auto const sender = Session{ root / "sender", Bind::Loopback, { loopbackIpv4(), {} } };
        auto receivers = std::vector<std::unique_ptr<Session>>{};
        for (int i = 0; i < options->peers; ++i) {
            auto const& receiver = receivers.emplace_back(
                std::make_unique<Session>(
                    root / fmt::format("receiver-{}", i),
                    Bind::Loopback,
                    tr_socket_address{ options->receiver_address, {} }));
#ifndef _WIN32
            // As Session binds them: the given address, and its family's other loopback.
            auto const& address = options->receiver_address;
            tuneReceiveSockets(
                receiver->get(),
                address.is_ipv4() ? address : loopbackIpv4(),
                address.is_ipv4() ? *tr_address::from_string("::1"sv) : address,
                *options);
#endif
#ifdef WITH_UTP
            utp_transfers.emplace_back(receiver->get(), nullptr);
#endif
        }
#ifdef WITH_UTP
        useThreadSafeUtpClock(sender.get());
        for (auto const& receiver : receivers) {
            useThreadSafeUtpClock(receiver->get());
        }
#endif

        measureIdle("unconnected", *options);

        // Alternate transports so slow drift on the host affects both alike.
        for (int round = 0; round < options->repeat && !failed; ++round) {
            for (auto const transport : options->transports) {
                if (auto result = measure(sender, receivers, transport, *options)) {
                    results.emplace_back(*result);
                } else {
                    failed = true;
                    break;
                }
            }
        }
    }
    auto ec = std::error_code{};
    std::filesystem::remove_all(root, ec);
    if (ec) {
        fmt::print(stderr, "couldn't remove {}: {}\n", root.string(), ec.message());
    }

    // Throughput counts from the first byte received, so the connect time is excluded.
    // CPU is the whole process: both sessions' threads, or with --listen or --connect, this end's
    // from its first byte.
    if (options->listen || options->connect) {
        fmt::print("# {} side\n", options->listen ? "receiving" : "sending");
    }
    fmt::print("transport  size_mib  connect_s  transfer_s    MiB/s  Gbit/s   cpu_s  cpu_s/GiB\n");
    for (auto const& [transport, bytes, connect_seconds, transfer_seconds, cpu_seconds] : results) {
        auto const mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
        fmt::print(
            "{:<9}  {:8.0f}  {:9.3f}  {:10.3f}  {:7.1f}  {:6.2f}  {:6.2f}  {:9.2f}\n",
            transport,
            mib,
            connect_seconds,
            transfer_seconds,
            mib / transfer_seconds,
            mib * 1024 * 1024 * 8 / transfer_seconds / 1e9,
            cpu_seconds,
            cpu_seconds / (mib / 1024.0));
    }

    return failed ? 1 : 0;
}
} // namespace

int main(int argc, char** argv)
{
    // fmt::print() can throw, so the handlers report through stdio
    try {
        tr_lib_init(); // Windows sockets
        return run(argc, argv);
    } catch (std::exception const& error) {
        (void)std::fputs(error.what(), stderr);
        (void)std::fputc('\n', stderr);
    } catch (...) {
        (void)std::fputs("unknown error\n", stderr);
    }
    return 1;
}
