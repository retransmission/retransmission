// This file Copyright © Retransmission authors and contributors.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

#include <event2/util.h>

#include <gtest/gtest.h>

#define LIBTRANSMISSION_PORT_FORWARDING_MODULE

#include <libtransmission/macros.h> // TR_IF_WIN32
#include <libtransmission/net.h>
#include <libtransmission/port-forwarding-natpmp.h>
#include <libtransmission/utils.h> // tr_time(), tr_timeUpdate()

#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{

// Answers NAT-PMP (RFC 6886) requests on port 5351 of a loopback address, granting what is asked.
class FakeNatpmpGateway
{
public:
    struct Request {
        uint8_t opcode = 0;
        uint16_t internal_port = 0;
        uint16_t external_port = 0; // suggested by the client
        uint32_t lifetime = 0;

        [[nodiscard]] bool isUnmap() const noexcept
        {
            return opcode != 0U && lifetime == 0U;
        }
    };

    explicit FakeNatpmpGateway(in_addr_t address = htonl(INADDR_LOOPBACK))
        : sock_{ socket(AF_INET, SOCK_DGRAM, 0) }
    {
        if (!is_valid_socket(sock_)) {
            return;
        }

        auto addr = sockaddr_in{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(NATPMP_PORT);
        addr.sin_addr.s_addr = address;
        if (bind(sock_, reinterpret_cast<sockaddr const*>(&addr), sizeof(addr)) != 0 ||
            evutil_make_socket_nonblocking(sock_) != 0) {
            tr_net_close_socket(sock_);
            sock_ = TR_BAD_SOCKET;
        }
    }

    ~FakeNatpmpGateway()
    {
        if (is_valid_socket(sock_)) {
            tr_net_close_socket(sock_);
        }
    }

    FakeNatpmpGateway(FakeNatpmpGateway const&) = delete;
    FakeNatpmpGateway(FakeNatpmpGateway&&) = delete;
    FakeNatpmpGateway& operator=(FakeNatpmpGateway const&) = delete;
    FakeNatpmpGateway& operator=(FakeNatpmpGateway&&) = delete;

    [[nodiscard]] bool isListening() const noexcept
    {
        return is_valid_socket(sock_);
    }

    [[nodiscard]] auto const& requests() const noexcept
    {
        return requests_;
    }

    // RFC 6886 result codes for later replies; 0 is success
    void setAddressResultCode(uint16_t code) noexcept
    {
        address_result_code_ = code;
    }

    void setMapResultCode(uint16_t code) noexcept
    {
        map_result_code_ = code;
    }

    void setUnmapResultCode(uint16_t code) noexcept
    {
        unmap_result_code_ = code;
    }

    // for UDP mapping requests only
    void setUdpMapResultCode(uint16_t code) noexcept
    {
        udp_map_result_code_ = code;
    }

    // grant external port = internal port + `offset`
    void setExternalPortOffset(uint16_t offset) noexcept
    {
        external_port_offset_ = offset;
    }

    // answers every request, until none comes for a while.
    // Loopback may deliver a packet after send() returns (macOS, BSD).
    void serve()
    {
        for (;;) {
            auto buf = std::array<uint8_t, 16>{};
            auto peer = sockaddr_in{};
            auto peer_len = socklen_t{ sizeof(peer) };
            auto len = TR_IF_WIN32(int, ssize_t){ -1 };
            auto const receive = [&] {
                len = recvfrom(
                    sock_,
                    reinterpret_cast<char*>(std::data(buf)),
                    std::size(buf),
                    0,
                    reinterpret_cast<sockaddr*>(&peer),
                    &peer_len);
                return len >= 0;
            };
            if (!waitFor(receive, 50ms) || len < 2 || buf[0] != 0U) {
                return;
            }

            auto request = Request{ .opcode = buf[1] };
            auto reply = std::vector<uint8_t>{ 0U, static_cast<uint8_t>(128U + request.opcode) };
            if (request.opcode == 0U) { // public address
                put16(reply, address_result_code_);
                put32(reply, 1U); // seconds since the router's mappings were reset
                reply.insert(std::end(reply), { 203U, 0U, 113U, 7U });
            } else if (len >= 12) { // port mapping; lifetime 0 means unmap
                request.internal_port = get16(&buf[4]);
                request.external_port = get16(&buf[6]);
                request.lifetime = get32(&buf[8]);
                auto const map_code = request.opcode == NATPMP_PROTOCOL_UDP && udp_map_result_code_ != 0U ?
                    udp_map_result_code_ :
                    map_result_code_;
                put16(reply, request.lifetime == 0U ? unmap_result_code_ : map_code);
                put32(reply, 1U);
                put16(reply, request.internal_port);
                put16(reply, static_cast<uint16_t>(request.internal_port + external_port_offset_));
                put32(reply, request.lifetime);
            } else {
                continue;
            }

            requests_.push_back(request);
            auto const n_sent = sendto(
                sock_,
                reinterpret_cast<char const*>(std::data(reply)),
                static_cast<int>(std::size(reply)),
                0,
                reinterpret_cast<sockaddr const*>(&peer),
                peer_len);
            EXPECT_EQ(std::size(reply), static_cast<size_t>(n_sent));
        }
    }

private:
    static void put16(std::vector<uint8_t>& out, uint16_t val)
    {
        out.push_back(static_cast<uint8_t>(val >> 8U));
        out.push_back(static_cast<uint8_t>(val));
    }

    static void put32(std::vector<uint8_t>& out, uint32_t val)
    {
        put16(out, static_cast<uint16_t>(val >> 16U));
        put16(out, static_cast<uint16_t>(val));
    }

    [[nodiscard]] static uint16_t get16(uint8_t const* in)
    {
        return static_cast<uint16_t>((in[0] << 8U) | in[1]);
    }

    [[nodiscard]] static uint32_t get32(uint8_t const* in)
    {
        return (static_cast<uint32_t>(get16(in)) << 16U) | get16(in + 2);
    }

    tr_socket_t sock_;
    uint16_t address_result_code_ = 0U;
    uint16_t map_result_code_ = 0U;
    uint16_t unmap_result_code_ = 0U;
    uint16_t udp_map_result_code_ = 0U;
    uint16_t external_port_offset_ = 0U;
    std::vector<Request> requests_;
};

auto constexpr PortA = tr_port::from_host(51413);
auto constexpr PortB = tr_port::from_host(51414);

class PortForwardingNatpmpTest : public TransmissionTest
{
protected:
    using Result = tr_natpmp::PulseResult;

    void SetUp() override
    {
        TransmissionTest::SetUp();
        saved_time_ = tr_time();
        tr_timeUpdate(std::time(nullptr));
        reset();
        if (!gateway_->isListening()) {
            GTEST_SKIP() << "could not bind UDP 127.0.0.1:" << NATPMP_PORT;
        }
    }

    void TearDown() override
    {
        tr_timeUpdate(saved_time_);
        TransmissionTest::TearDown();
    }

    // a new router and a new tr_natpmp, for each case of a table
    void reset()
    {
        natpmp_.emplace([this] { return default_gateway_; });
        startGateway(htonl(INADDR_LOOPBACK));
    }

    void startGateway(in_addr_t address)
    {
        default_gateway_ = address;
        gateway_.emplace(address); // closes the old one first
    }

    // one pulse, then the router (if there is one) answers
    Result pulseOnce(tr_port port, bool is_enabled = true)
    {
        auto const result = natpmp_->pulse(port, is_enabled);
        if (gateway_) {
            gateway_->serve();
        }
        return result;
    }

    // tr_natpmp spaces its requests by tr_time(), so the clock is moved by `step`
    Result pulseUntil(tr_port port, std::function<bool(Result const&)> const& done, time_t step)
    {
        auto result = Result{};
        for (int i = 0; i < 100; ++i) {
            result = pulseOnce(port);
            if (done(result)) {
                break;
            }

            std::this_thread::sleep_for(10ms); // let the reply reach natpmp's socket
            tr_timeUpdate(tr_time() + step);
        }
        return result;
    }

    Result pulseUntil(tr_port port, tr_port_forwarding_state wanted, time_t step = 10)
    {
        return pulseUntil(port, [wanted](Result const& result) { return result.state == wanted; }, step);
    }

    // the router has the request; its reply waits unread
    void pulseUntilMapRequested(tr_port port)
    {
        auto const requested = [this](Result const&) {
            return !std::empty(requests()) && requests().back().opcode == NATPMP_PROTOCOL_TCP;
        };
        (void)pulseUntil(port, requested, 0);
        ASSERT_FALSE(std::empty(requests()));
        std::this_thread::sleep_for(10ms);
    }

    void map(tr_port port)
    {
        ASSERT_EQ(TR_PORT_MAPPED, pulseUntil(port, TR_PORT_MAPPED).state);
    }

    // renew a mapping of `port` and have the router refuse it
    void refuseRenewal(tr_port port)
    {
        gateway_->setMapResultCode(4); // out of resources
        tr_timeUpdate(natpmp_->renewTime());
        ASSERT_EQ(TR_PORT_ERROR, pulseUntil(port, TR_PORT_ERROR, 1).state);
        gateway_->setMapResultCode(0);
    }

    [[nodiscard]] std::vector<FakeNatpmpGateway::Request> const& requests() const
    {
        return gateway_->requests();
    }

    [[nodiscard]] bool unmapped(tr_port port) const
    {
        return std::ranges::any_of(requests(), [port](auto const& r) { return r.isUnmap() && r.internal_port == port.host(); });
    }

    in_addr_t default_gateway_ = 0;
    std::optional<FakeNatpmpGateway> gateway_;
    std::optional<tr_natpmp> natpmp_;

private:
    time_t saved_time_ = {};
};

} // namespace

TEST_F(PortForwardingNatpmpTest, mapsAsSoonAsTheGatewayAnswers)
{
    auto const result = pulseUntil(PortA, TR_PORT_MAPPED, 0); // the clock stands still
    EXPECT_EQ(TR_PORT_MAPPED, result.state);
    EXPECT_EQ(PortA, result.local_port);
}

TEST_F(PortForwardingNatpmpTest, renewsAtHalfTheLease)
{
    ASSERT_NO_FATAL_FAILURE(map(PortA));
    auto const n_requests = std::size(requests());
    tr_timeUpdate(natpmp_->renewTime() - 1);
    (void)pulseOnce(PortA);
    EXPECT_EQ(n_requests, std::size(requests()));
    tr_timeUpdate(natpmp_->renewTime());
    (void)pulseOnce(PortA);
    EXPECT_EQ(n_requests + 1U, std::size(requests()));
}

TEST_F(PortForwardingNatpmpTest, findsAGatewayThatAppearsLater)
{
    gateway_.reset(); // loopback refuses the packet
    ASSERT_EQ(TR_PORT_ERROR, pulseUntil(PortA, TR_PORT_ERROR, 0).state);

    gateway_.emplace();
    ASSERT_TRUE(gateway_->isListening());
    for (int i = 0; i < 5; ++i) { // the clock stands still, so it is too early to ask again
        (void)pulseOnce(PortA);
    }
    EXPECT_TRUE(std::empty(requests()));
    EXPECT_EQ(TR_PORT_MAPPED, pulseUntil(PortA, TR_PORT_MAPPED).state);
    ASSERT_FALSE(std::empty(requests()));
    EXPECT_EQ(0U, requests().front().opcode); // asked for the public address, so it started over
}

TEST_F(PortForwardingNatpmpTest, startsOverWhenTheGatewayIsGoneAtRenewal)
{
    ASSERT_NO_FATAL_FAILURE(map(PortA));
    gateway_.reset();
    tr_timeUpdate(natpmp_->renewTime());
    ASSERT_EQ(TR_PORT_ERROR, pulseUntil(PortA, TR_PORT_ERROR).state);
    EXPECT_EQ(0, natpmp_->renewTime());

    gateway_.emplace();
    ASSERT_TRUE(gateway_->isListening());
    EXPECT_EQ(TR_PORT_MAPPED, pulseUntil(PortA, TR_PORT_MAPPED).state);
    ASSERT_FALSE(std::empty(requests()));
    EXPECT_EQ(0U, requests().front().opcode);
}

TEST_F(PortForwardingNatpmpTest, mapsWhenThePublicAddressIsRefused)
{
    gateway_->setAddressResultCode(3); // network failure
    EXPECT_EQ(TR_PORT_MAPPED, pulseUntil(PortA, TR_PORT_MAPPED).state);
}

TEST_F(PortForwardingNatpmpTest, keepsTheMappingWhenARenewalIsRefused)
{
    ASSERT_NO_FATAL_FAILURE(map(PortA));
    ASSERT_NO_FATAL_FAILURE(refuseRenewal(PortA));
    EXPECT_EQ(TR_PORT_MAPPED, pulseUntil(PortA, TR_PORT_MAPPED).state);
    EXPECT_TRUE(std::ranges::none_of(requests(), [](auto const& r) { return r.isUnmap(); }));
}

TEST_F(PortForwardingNatpmpTest, disableUnmapsAtOnce)
{
    struct Case {
        char const* name;
        std::function<void()> arrange;
    };
    auto const cases = std::array{
        Case{ .name = "map request in flight", .arrange = [this] { pulseUntilMapRequested(PortA); } },
        Case{ .name = "renewal in flight",
              .arrange =
                  [this] {
                      map(PortA);
                      tr_timeUpdate(natpmp_->renewTime());
                      (void)natpmp_->pulse(PortA, true); // sends the renewal, which nobody answers yet
                  } },
    };

    for (auto const& [name, arrange] : cases) {
        SCOPED_TRACE(name);
        reset();
        ASSERT_NO_FATAL_FAILURE(arrange());

        auto const result = pulseOnce(PortA, false);
        EXPECT_EQ(TR_PORT_UNMAPPED, result.state);
        EXPECT_TRUE(std::empty(result.advertised_port));
        ASSERT_FALSE(std::empty(requests()));
        EXPECT_TRUE(requests().back().isUnmap());
        EXPECT_EQ(PortA.host(), requests().back().internal_port);
    }
}

TEST_F(PortForwardingNatpmpTest, disableWithoutAMappingSendsNothing)
{
    (void)pulseOnce(PortA, false);
    (void)pulseOnce(PortA, false);
    EXPECT_TRUE(std::empty(requests()));
}

TEST_F(PortForwardingNatpmpTest, ignoresALateReplyForTheOldPort)
{
    ASSERT_NO_FATAL_FAILURE(pulseUntilMapRequested(PortA));

    auto const late = pulseOnce(PortB);
    EXPECT_NE(TR_PORT_MAPPED, late.state);
    EXPECT_TRUE(std::empty(late.advertised_port));
    EXPECT_EQ(0, natpmp_->renewTime()); // the coordinator must not sleep until the old renewal
}

TEST_F(PortForwardingNatpmpTest, mapsTheNewPortAtOnce)
{
    struct Case {
        char const* name;
        std::function<void()> arrange;
        bool unmaps_old_port;
    };
    auto const cases = std::array{
        Case{ .name = "public address request in flight",
              .arrange = [this] { (void)pulseOnce(PortA); },
              .unmaps_old_port = false },
        Case{ .name = "map request in flight", .arrange = [this] { pulseUntilMapRequested(PortA); }, .unmaps_old_port = true },
        Case{ .name = "the old unmap is refused",
              .arrange =
                  [this] {
                      map(PortA);
                      gateway_->setUnmapResultCode(2); // not authorized
                  },
              .unmaps_old_port = true },
        Case{ .name = "a refused renewal waits to be sent again",
              .arrange =
                  [this] {
                      map(PortA);
                      refuseRenewal(PortA);
                      (void)pulseOnce(PortA);
                  },
              .unmaps_old_port = true },
    };

    for (auto const& [name, arrange, unmaps_old_port] : cases) {
        SCOPED_TRACE(name);
        reset();
        ASSERT_NO_FATAL_FAILURE(arrange());

        auto const result = pulseUntil(PortB, TR_PORT_MAPPED);
        EXPECT_EQ(TR_PORT_MAPPED, result.state);
        EXPECT_EQ(PortB, result.local_port);
        EXPECT_EQ(unmaps_old_port, unmapped(PortA));
        if (unmaps_old_port) { // the old port is unmapped before the new one is mapped
            auto const unmap = std::ranges::find_if(requests(), [](auto const& r) { return r.isUnmap(); });
            EXPECT_NE(
                std::end(requests()),
                std::ranges::find(unmap, std::end(requests()), PortB.host(), &FakeNatpmpGateway::Request::internal_port));
        }
        if (!unmaps_old_port) { // the old port was never asked for
            EXPECT_TRUE(std::ranges::none_of(requests(), [](auto const& r) { return r.internal_port == PortA.host(); }));
        }
    }
}

TEST_F(PortForwardingNatpmpTest, unmapForAPortChangeSuggestsNoExternalPort)
{
    gateway_->setExternalPortOffset(1000);
    ASSERT_NO_FATAL_FAILURE(map(PortA));

    (void)pulseOnce(PortB);
    ASSERT_TRUE(requests().back().isUnmap());
    EXPECT_EQ(0U, requests().back().external_port);
}

TEST_F(PortForwardingNatpmpTest, renewalSuggestsTheGrantedPort)
{
    gateway_->setExternalPortOffset(1000);
    ASSERT_NO_FATAL_FAILURE(map(PortA));

    tr_timeUpdate(natpmp_->renewTime());
    (void)pulseOnce(PortA);
    EXPECT_EQ(PortA.host() + 1000, requests().back().external_port);
}

TEST_F(PortForwardingNatpmpTest, mapsAndUnmapsUdpWithTcp)
{
    auto const sent = [this](uint8_t opcode, tr_port port, bool is_unmap) {
        return std::ranges::any_of(requests(), [=](auto const& r) {
            return r.opcode == opcode && r.internal_port == port.host() && r.isUnmap() == is_unmap;
        });
    };

    ASSERT_NO_FATAL_FAILURE(map(PortA));
    EXPECT_TRUE(sent(NATPMP_PROTOCOL_UDP, PortA, false));

    ASSERT_EQ(TR_PORT_MAPPED, pulseUntil(PortB, TR_PORT_MAPPED).state);
    EXPECT_TRUE(sent(NATPMP_PROTOCOL_UDP, PortA, true));
    EXPECT_TRUE(sent(NATPMP_PROTOCOL_UDP, PortB, false));

    (void)pulseOnce(PortB, false);
    EXPECT_TRUE(sent(NATPMP_PROTOCOL_TCP, PortB, true));
    EXPECT_TRUE(sent(NATPMP_PROTOCOL_UDP, PortB, true));
}

TEST_F(PortForwardingNatpmpTest, sendsTheNextRequestInThePulseThatReadsTheReply)
{
    auto const expect_one_request_per_pulse = [this](tr_port port, size_t n_requests) {
        auto const n_before = std::size(requests());
        for (size_t i = 1; i <= n_requests; ++i) {
            (void)pulseOnce(port);
            EXPECT_EQ(n_before + i, std::size(requests()));
            std::this_thread::sleep_for(10ms); // let the reply reach natpmp's socket
        }
        EXPECT_EQ(TR_PORT_MAPPED, pulseOnce(port).state);
    };

    expect_one_request_per_pulse(PortA, 3U); // address, map TCP, map UDP
    expect_one_request_per_pulse(PortB, 4U); // unmap TCP, unmap UDP, map TCP, map UDP
}

TEST_F(PortForwardingNatpmpTest, keepsTcpWhenUdpIsRefused)
{
    gateway_->setUdpMapResultCode(2); // not authorized
    auto const result = pulseUntil(PortA, TR_PORT_MAPPED);
    EXPECT_EQ(TR_PORT_MAPPED, result.state);
    EXPECT_EQ(PortA, result.advertised_port);
}

TEST_F(PortForwardingNatpmpTest, knowsThatTheRouterReplied)
{
    for (uint16_t const code : { 0, 3 }) { // success, network failure
        SCOPED_TRACE(code);
        reset();
        gateway_->setAddressResultCode(code);

        (void)pulseOnce(PortA);
        EXPECT_FALSE(natpmp_->hasReplied()); // the reply waits unread

        std::this_thread::sleep_for(10ms);
        (void)pulseOnce(PortA);
        EXPECT_TRUE(natpmp_->hasReplied());
    }
}

TEST_F(PortForwardingNatpmpTest, hasAReplySocketOnlyWhileAReplyIsDue)
{
    EXPECT_FALSE(is_valid_socket(natpmp_->replySocket()));

    for (int i = 0; i < 3; ++i) { // address, map TCP, map UDP
        EXPECT_EQ(TR_PORT_MAPPING, pulseOnce(PortA).state);
        EXPECT_TRUE(is_valid_socket(natpmp_->replySocket()));
        std::this_thread::sleep_for(10ms); // let the reply reach natpmp's socket
    }

    EXPECT_EQ(TR_PORT_MAPPED, pulseOnce(PortA).state);
    EXPECT_FALSE(is_valid_socket(natpmp_->replySocket()));
}

TEST_F(PortForwardingNatpmpTest, resendsAfterTheWaitsOfTheRfc)
{
    EXPECT_EQ(0ms, natpmp_->resendWait());
    (void)natpmp_->pulse(PortA, true); // nobody answers

    auto max_wait = 250ms;
    for (size_t n_requests = 1; n_requests <= 2; ++n_requests) {
        auto const wait = natpmp_->resendWait();
        EXPECT_LT(max_wait / 2, wait);
        EXPECT_GE(max_wait, wait);

        std::this_thread::sleep_for(wait);
        (void)natpmp_->pulse(PortA, true);
        max_wait *= 2;
    }

    gateway_->serve();
    EXPECT_EQ(3U, std::size(requests()));

    std::this_thread::sleep_for(10ms); // let the reply reach natpmp's socket
    (void)natpmp_->pulse(PortA, true); // reads the reply and sends the next request
    EXPECT_LT(0ms, natpmp_->resendWait());
    EXPECT_GE(250ms, natpmp_->resendWait());
}

TEST_F(PortForwardingNatpmpTest, mapsOnANewDefaultGatewayAtOnce)
{
    ASSERT_NO_FATAL_FAILURE(map(PortA));

    startGateway(htonl(INADDR_LOOPBACK + 1U));
    if (!gateway_->isListening()) {
        GTEST_SKIP() << "no second loopback address";
    }

    EXPECT_EQ(TR_PORT_MAPPING, pulseOnce(PortA).state);
    EXPECT_FALSE(natpmp_->hasReplied()); // the new one has not
    EXPECT_EQ(TR_PORT_MAPPED, pulseUntil(PortA, TR_PORT_MAPPED, 0).state); // the clock stands still
    EXPECT_FALSE(std::empty(requests()));
}

TEST_F(PortForwardingNatpmpTest, keepsTheMappingWithoutADefaultGateway)
{
    ASSERT_NO_FATAL_FAILURE(map(PortA));
    default_gateway_ = 0;
    EXPECT_EQ(TR_PORT_MAPPED, pulseOnce(PortA).state);
}

} // namespace tr::test
