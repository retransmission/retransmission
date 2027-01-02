// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

// Only macOS can bind sockets to an interface.
#ifdef __APPLE__

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fmt/format.h>

#include <gtest/gtest.h>

#define LIBTRANSMISSION_PORT_FORWARDING_MODULE

#include <libtransmission/net.h>
#include <libtransmission/port-forwarding-upnp.h>
#include <libtransmission/port-forwarding.h>
#include <libtransmission/timer.h>
#include <libtransmission/types.h>

#include "fake-timer.h"
#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{
constexpr auto Loopback = "lo0"sv;
constexpr auto LocalPort = tr_port::from_host(51413);

[[nodiscard]] sockaddr_in make_sockaddr(char const* const address, uint16_t const port)
{
    auto ret = sockaddr_in{};
    ret.sin_len = sizeof(ret);
    ret.sin_family = AF_INET;
    ret.sin_port = htons(port);
    inet_pton(AF_INET, address, &ret.sin_addr);
    return ret;
}

// A UPnP gateway that listens only on the loopback interface.
// It sees only this process's searches, so tests can run in parallel.
class FakeGateway
{
public:
    explicit FakeGateway(bool const answers_searches)
        : answers_searches_{ answers_searches }
    {
        auto constexpr On = 1;
        auto group = make_sockaddr("239.255.255.250", 1900);
        auto membership = ip_mreq{ .imr_multiaddr = group.sin_addr, .imr_interface = { htonl(INADDR_LOOPBACK) } };
        auto http = make_sockaddr("127.0.0.1", 0);
        auto http_len = socklen_t{ sizeof(http) };

        is_ok_ = setsockopt(ssdp_, SOL_SOCKET, SO_REUSEADDR, &On, sizeof(On)) == 0 &&
            setsockopt(ssdp_, SOL_SOCKET, SO_REUSEPORT, &On, sizeof(On)) == 0 &&
            bind(ssdp_, reinterpret_cast<sockaddr*>(&group), sizeof(group)) == 0 &&
            setsockopt(ssdp_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof(membership)) == 0 &&
            bind(http_, reinterpret_cast<sockaddr*>(&http), http_len) == 0 &&
            getsockname(http_, reinterpret_cast<sockaddr*>(&http), &http_len) == 0 && listen(http_, 16) == 0;
        http_port_ = ntohs(http.sin_port);

        if (is_ok_) {
            thread_ = std::thread{ &FakeGateway::run, this };
        }
    }

    ~FakeGateway()
    {
        is_stopping_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
        close(ssdp_);
        close(reply_);
        close(http_);
    }

    FakeGateway(FakeGateway&&) = delete;
    FakeGateway(FakeGateway const&) = delete;
    FakeGateway& operator=(FakeGateway&&) = delete;
    FakeGateway& operator=(FakeGateway const&) = delete;

    [[nodiscard]] bool is_ok() const
    {
        return is_ok_;
    }

    [[nodiscard]] int searches() const
    {
        return searches_;
    }

    [[nodiscard]] int connections() const
    {
        return connections_;
    }

    // how many requests contained `text`
    [[nodiscard]] auto count_requests(std::string_view const text) const
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return std::ranges::count_if(requests_, [text](auto const& request) { return request.contains(text); });
    }

private:
    // true if one of this process's sockets sends from `addr`
    [[nodiscard]] static bool is_our_address(sockaddr_in const& addr)
    {
        for (int fd = 0, n = getdtablesize(); fd < n; ++fd) {
            auto name = sockaddr_in{};
            auto len = socklen_t{ sizeof(name) };
            if (getsockname(fd, reinterpret_cast<sockaddr*>(&name), &len) == 0 && name.sin_family == AF_INET &&
                name.sin_port == addr.sin_port) {
                return true;
            }
        }
        return false;
    }

    void run()
    {
        while (!is_stopping_) {
            auto fds = std::array{ pollfd{ .fd = ssdp_, .events = POLLIN, .revents = 0 },
                                   pollfd{ .fd = http_, .events = POLLIN, .revents = 0 } };
            if (poll(std::data(fds), std::size(fds), 20) <= 0) {
                continue;
            }
            if (fds[0].revents != 0) {
                on_search();
            }
            if (fds[1].revents != 0) {
                on_connection();
            }
        }
    }

    void on_search()
    {
        auto buf = std::array<char, 2048>{};
        auto from = sockaddr_in{};
        auto from_len = socklen_t{ sizeof(from) };
        auto const n = recvfrom(ssdp_, std::data(buf), std::size(buf), 0, reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n <= 0 || !std::string_view{ std::data(buf), static_cast<size_t>(n) }.starts_with("M-SEARCH"sv) ||
            !is_our_address(from)) {
            return;
        }

        ++searches_;
        if (!answers_searches_) {
            return;
        }

        auto const reply = fmt::format(
            "HTTP/1.1 200 OK\r\n"
            "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
            "USN: uuid:fake::urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
            "LOCATION: http://127.0.0.1:{}/desc.xml\r\n\r\n",
            http_port_);
        // not from ssdp_: a socket bound to a multicast address can't send
        sendto(reply_, std::data(reply), std::size(reply), 0, reinterpret_cast<sockaddr*>(&from), from_len);
    }

    void on_connection()
    {
        auto const sock = accept(http_, nullptr, nullptr);
        if (sock < 0) {
            return;
        }
        ++connections_;

        auto const timeout = timeval{ .tv_sec = 2, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        auto request = std::string{};
        auto const is_complete = [&request] {
            return request.starts_with("GET") ? request.contains("\r\n\r\n") : request.contains("</s:Envelope>");
        };
        auto buf = std::array<char, 4096>{};
        while (!is_complete()) {
            auto const n = recv(sock, std::data(buf), std::size(buf), 0);
            if (n <= 0) {
                break;
            }
            request.append(std::data(buf), static_cast<size_t>(n));
        }

        auto const body = response_body(request);
        auto const response = fmt::format(
            "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
            std::size(body),
            body);
        {
            auto const lock = std::scoped_lock{ mutex_ };
            requests_.emplace_back(std::move(request));
        }
        send(sock, std::data(response), std::size(response), 0);
        close(sock);
    }

    [[nodiscard]] static std::string response_body(std::string_view const request)
    {
        if (request.starts_with("GET")) {
            return "<?xml version=\"1.0\"?><root><device>"
                   "<deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType><serviceList>"
                   "<service><serviceType>urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1</serviceType>"
                   "<controlURL>/cif</controlURL><SCPDURL>/cif.xml</SCPDURL></service>"
                   "<service><serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>"
                   "<controlURL>/control</controlURL><SCPDURL>/ip.xml</SCPDURL></service>"
                   "</serviceList></device></root>";
        }

        // must be a public address, or miniupnpc reports the gateway as not connected to the internet
        return "<?xml version=\"1.0\"?><s:Envelope><s:Body><u:Response>"
               "<NewConnectionStatus>Connected</NewConnectionStatus><NewUptime>1</NewUptime>"
               "<NewExternalIPAddress>1.2.3.4</NewExternalIPAddress>"
               "</u:Response></s:Body></s:Envelope>";
    }

    int const ssdp_ = socket(AF_INET, SOCK_DGRAM, 0);
    int const reply_ = socket(AF_INET, SOCK_DGRAM, 0);
    int const http_ = socket(AF_INET, SOCK_STREAM, 0);
    uint16_t http_port_ = 0;
    bool const answers_searches_;
    bool is_ok_ = false;

    std::atomic<bool> is_stopping_ = false;
    std::atomic<int> searches_ = 0;
    std::atomic<int> connections_ = 0;

    mutable std::mutex mutex_;
    std::vector<std::string> requests_;

    std::thread thread_;
};

class MockMediator final : public tr_port_forwarding::Mediator
{
public:
    [[nodiscard]] tr_port advertised_peer_port() const override
    {
        return LocalPort;
    }

    [[nodiscard]] tr_port local_peer_port() const override
    {
        return LocalPort;
    }

    [[nodiscard]] tr_address incoming_peer_address() const override
    {
        return tr_address::any(TR_AF_INET);
    }

    [[nodiscard]] std::string_view bind_interface() const override
    {
        return Loopback;
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() override
    {
        return timer_maker_;
    }

    void on_port_forwarded(tr_port /*advertised_port*/) override
    {
    }

    FakeTimerMaker timer_maker_;
};

[[nodiscard]] std::string non_loopback_interface()
{
    auto ret = std::string{};
    if (auto* const interfaces = if_nameindex(); interfaces != nullptr) {
        for (auto const* iter = interfaces; iter->if_index != 0 && std::empty(ret); ++iter) {
            if (!std::string_view{ iter->if_name }.starts_with("lo"sv)) {
                ret = iter->if_name;
            }
        }
        if_freenameindex(interfaces);
    }
    return ret;
}
} // namespace

class PortForwardingTest : public TransmissionTest
{
protected:
    void SetUp() override
    {
        TransmissionTest::SetUp();

        if (!tr_upnpCanBindInterface()) {
            GTEST_SKIP() << "this miniupnpc can't bind to an interface";
        }
    }
};

TEST_F(PortForwardingTest, upnpMapsAndUnmapsOverBoundInterface)
{
    auto const gateway = FakeGateway{ true };
    ASSERT_TRUE(gateway.is_ok());

    auto mediator = MockMediator{};
    auto const forwarding = tr_port_forwarding::create(mediator);
    forwarding->set_enabled(true);

    EXPECT_TRUE(waitFor(
        [&] {
            mediator.timer_maker_.timers().back()->fire();
            return forwarding->state() == TR_PORT_MAPPED;
        },
        10s));
    EXPECT_EQ(2, gateway.count_requests("#AddPortMapping"sv));
    EXPECT_EQ(2, gateway.count_requests("<NewInternalClient>127.0.0.1</NewInternalClient>"sv));
    EXPECT_EQ(0, gateway.count_requests("#DeletePortMapping"sv));

    forwarding->bind_interface_changing();
    EXPECT_EQ(TR_PORT_UNMAPPED, forwarding->state());
    EXPECT_EQ(2, gateway.count_requests("#DeletePortMapping"sv));
}

TEST_F(PortForwardingTest, upnpRequestsDoNotLeaveTheBoundInterface)
{
    auto const other_interface = non_loopback_interface();
    if (std::empty(other_interface)) {
        GTEST_SKIP() << "no interface but loopback";
    }

    auto const gateway = FakeGateway{ true };
    ASSERT_TRUE(gateway.is_ok());

    auto* const upnp = tr_upnpInit();
    auto const pulse = [upnp](bool const is_enabled, std::string_view const bind_interface) {
        return tr_upnpPulse(upnp, LocalPort, LocalPort, is_enabled, false, "127.0.0.1", bind_interface);
    };
    EXPECT_TRUE(waitFor([&] { return pulse(true, Loopback) == TR_PORT_MAPPED; }, 10s));

    // the unmap would reach the gateway over any route but this one
    auto const n_connections = gateway.connections();
    EXPECT_EQ(TR_PORT_UNMAPPED, pulse(false, other_interface));
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(n_connections, gateway.connections());
    EXPECT_EQ(0, gateway.count_requests("#DeletePortMapping"sv));

    tr_upnpClose(upnp);
}

// as when the setting changes from no binding to an interface
TEST_F(PortForwardingTest, closingAnUnboundHandleCancelsUpnpDiscovery)
{
    auto const gateway = FakeGateway{ false };
    ASSERT_TRUE(gateway.is_ok());

    auto* const upnp = tr_upnpInit();
    EXPECT_EQ(TR_PORT_UNMAPPED, tr_upnpPulse(upnp, LocalPort, LocalPort, true, false, "127.0.0.1", {}));
    EXPECT_TRUE(waitFor([&] { return gateway.searches() == 1; }, 5s));

    // the next search would follow 2 seconds after the first
    tr_upnpClose(upnp);
    std::this_thread::sleep_for(3s);
    EXPECT_EQ(1, gateway.searches());
}

TEST_F(PortForwardingTest, bindingChangeCancelsUpnpDiscovery)
{
    auto const gateway = FakeGateway{ false };
    ASSERT_TRUE(gateway.is_ok());

    auto mediator = MockMediator{};
    auto const forwarding = tr_port_forwarding::create(mediator);
    forwarding->set_enabled(true);
    mediator.timer_maker_.timers().back()->fire();
    ASSERT_TRUE(waitFor([&] { return gateway.searches() == 1; }, 5s));

    // the next search would follow 2 seconds after the first
    forwarding->bind_interface_changing();
    std::this_thread::sleep_for(3s);
    EXPECT_EQ(1, gateway.searches());
}
} // namespace tr::test

#endif // __APPLE__
