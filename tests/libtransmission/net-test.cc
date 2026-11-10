// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <cstddef> // std::byte, size_t
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <fmt/format.h>

#include <libtransmission/log.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-mgr.h>

#include "test-fixtures.h"

using NetTest = ::tr::test::TransmissionTest;
using tr::test::LoopbackInterface;
using namespace std::literals;

TEST_F(NetTest, conversionsIPv4)
{
    static auto constexpr Port = tr_port::from_host(80);
    static auto constexpr AddrStr = "127.0.0.1"sv;

    auto addr = tr_address::from_string(AddrStr);
    ASSERT_TRUE(addr.has_value());
    EXPECT_EQ(AddrStr, addr->display_name());

    auto [ss, sslen] = tr_socket_address::to_sockaddr(*addr, Port);
    EXPECT_EQ(AF_INET, ss.ss_family);
    EXPECT_EQ(Port.network(), reinterpret_cast<sockaddr_in const*>(&ss)->sin_port);

    auto addrport = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&ss));
    ASSERT_TRUE(addrport.has_value());
    EXPECT_EQ(addr, addrport->address());
    EXPECT_EQ(Port, addrport->port());
}

TEST_F(NetTest, trAddress)
{
    EXPECT_EQ("0.0.0.0", tr_address::any(TR_AF_INET).display_name());
    EXPECT_EQ("::", tr_address::any(TR_AF_INET6).display_name());
}

TEST_F(NetTest, compact4)
{
    static auto constexpr ExpectedReadable = "10.10.10.5"sv;
    static auto constexpr ExpectedPort = tr_port::from_host(128);
    static auto constexpr Compact4Bytes = tr_socket_address::CompactSockAddrBytes[TR_AF_INET];
    static auto constexpr Compact4 = std::array<std::byte, Compact4Bytes>{ std::byte{ 0x0A }, std::byte{ 0x0A },
                                                                           std::byte{ 0x0A }, std::byte{ 0x05 },
                                                                           std::byte{ 0x00 }, std::byte{ 0x80 } };

    /// compact <--> tr_address, port

    // extract the address and port from a compact stream...
    auto [socket_address, in] = tr_socket_address::from_compact_ipv4(std::data(Compact4));
    auto const& [addr, port] = socket_address;
    EXPECT_EQ(std::data(Compact4) + std::size(Compact4), in);
    EXPECT_EQ(ExpectedReadable, addr.display_name());
    EXPECT_EQ(ExpectedPort, port);

    // ...serialize it back again
    auto buf = std::array<std::byte, tr_address::CompactAddrMaxBytes>{};
    auto out = std::data(buf);
    out = socket_address.to_compact(out);
    EXPECT_EQ(std::size(Compact4), static_cast<size_t>(out - std::data(buf)));
    EXPECT_TRUE(std::equal(std::begin(Compact4), std::end(Compact4), std::data(buf)));

    /// tr_address --> compact
    buf.fill(std::byte{});
    out = std::data(buf);
    out = addr.to_compact(out);
    EXPECT_EQ(std::size(Compact4) - tr_port::CompactPortBytes, static_cast<size_t>(out - std::data(buf)));
    EXPECT_TRUE(
        std::equal(std::data(Compact4), std::data(Compact4) + std::size(Compact4) - tr_port::CompactPortBytes, std::data(buf)));
    EXPECT_TRUE(
        std::all_of(
            std::begin(buf) + std::size(Compact4) - tr_port::CompactPortBytes,
            std::end(buf),
            [](std::byte const& byte) { return static_cast<unsigned char>(byte) == 0U; }));

    /// sockaddr --> compact

    auto [ss, sslen] = socket_address.to_sockaddr();
    buf.fill(std::byte{});
    out = std::data(buf);
    out = tr_socket_address::to_compact(out, &ss);
    EXPECT_EQ(std::size(Compact4), static_cast<size_t>(out - std::data(buf)));
    EXPECT_TRUE(std::equal(std::begin(Compact4), std::end(Compact4), std::data(buf)));

    /// compact <--> tr_pex

    // extract them into a tr_pex struct...
    auto const pex = tr_pex::from_compact_ipv4(std::span{ buf }.first(out - std::data(buf)), {});
    ASSERT_EQ(1U, std::size(pex));
    EXPECT_EQ(addr, pex.front().socket_address.address());
    EXPECT_EQ(port, pex.front().socket_address.port());

    // ...serialize that back again too
    buf.fill(std::byte{});
    out = std::data(buf);
    out = tr_pex::to_compact(out, pex);
    EXPECT_EQ(std::size(Compact4), static_cast<size_t>(out - std::data(buf)));
    EXPECT_TRUE(std::equal(std::begin(Compact4), std::end(Compact4), std::data(buf)));
}

TEST_F(NetTest, compact4TemplatedOverload)
{
    static auto constexpr ExpectedReadable = std::to_array<std::string_view>({ "10.10.10.5"sv, "127.0.0.1"sv });
    static auto constexpr ExpectedPort = std::to_array({ tr_port::from_host(128), tr_port::from_host(6881) });
    static auto constexpr Compact4 = std::to_array<uint8_t>({
        0x0A,
        0x0A,
        0x0A,
        0x05,
        0x00,
        0x80,
        0x7F,
        0x00,
        0x00,
        0x01,
        0x1A,
        0xE1,
    });
    static auto constexpr AddedF = std::to_array<uint8_t>({ 0x01, 0x80 });

    auto const compact4 = std::string_view{ reinterpret_cast<char const*>(std::data(Compact4)), std::size(Compact4) };
    auto const added_f = std::string_view{ reinterpret_cast<char const*>(std::data(AddedF)), std::size(AddedF) };
    auto const pex = tr_pex::from_compact_ipv4(compact4, added_f);

    ASSERT_EQ(std::size(ExpectedReadable), std::size(pex));

    for (size_t i = 0; i < std::size(pex); ++i) {
        EXPECT_EQ(ExpectedReadable[i], pex[i].socket_address.address().display_name());
        EXPECT_EQ(ExpectedPort[i], pex[i].socket_address.port());
        EXPECT_EQ(AddedF[i], pex[i].flags);
    }
}

TEST_F(NetTest, compact6)
{
    static auto constexpr ExpectedReadable = "1002:1035:4527:3546:7854:1237:3247:3217"sv;
    static auto constexpr ExpectedPort = tr_port::from_host(6881);
    static auto constexpr Compact6Bytes = tr_socket_address::CompactSockAddrBytes[TR_AF_INET6];
    static auto constexpr Compact6 = std::array<std::byte, Compact6Bytes>{
        std::byte{ 0x10 }, std::byte{ 0x02 }, std::byte{ 0x10 }, std::byte{ 0x35 }, std::byte{ 0x45 }, std::byte{ 0x27 },
        std::byte{ 0x35 }, std::byte{ 0x46 }, std::byte{ 0x78 }, std::byte{ 0x54 }, std::byte{ 0x12 }, std::byte{ 0x37 },
        std::byte{ 0x32 }, std::byte{ 0x47 }, std::byte{ 0x32 }, std::byte{ 0x17 }, std::byte{ 0x1A }, std::byte{ 0xE1 }
    };

    /// compact <--> tr_address, tr_port

    // extract the address and port from a compact stream...
    auto [socket_address, in] = tr_socket_address::from_compact_ipv6(std::data(Compact6));
    auto const& [addr, port] = socket_address;
    EXPECT_EQ(std::data(Compact6) + std::size(Compact6), in);
    EXPECT_EQ(ExpectedReadable, addr.display_name());
    EXPECT_EQ(ExpectedPort, port);

    // ...serialize it back again
    auto compact6 = std::array<std::byte, Compact6Bytes>{};
    auto out = std::data(compact6);
    out = socket_address.to_compact(out);
    EXPECT_EQ(std::size(Compact6), static_cast<size_t>(out - std::data(compact6)));
    EXPECT_EQ(Compact6, compact6);

    /// tr_address --> compact
    compact6.fill(std::byte{});
    out = std::data(compact6);
    out = addr.to_compact(out);
    EXPECT_EQ(std::size(Compact6) - tr_port::CompactPortBytes, static_cast<size_t>(out - std::data(compact6)));
    EXPECT_TRUE(
        std::equal(
            std::data(Compact6),
            std::data(Compact6) + std::size(Compact6) - tr_port::CompactPortBytes,
            std::data(compact6)));
    EXPECT_TRUE(
        std::all_of(
            std::begin(compact6) + std::size(Compact6) - tr_port::CompactPortBytes,
            std::end(compact6),
            [](std::byte const& byte) { return static_cast<unsigned char>(byte) == 0U; }));

    /// sockaddr --> compact

    auto [ss, sslen] = socket_address.to_sockaddr();
    compact6.fill(std::byte{});
    out = std::data(compact6);
    out = tr_socket_address::to_compact(out, &ss);
    EXPECT_EQ(out, std::data(compact6) + std::size(compact6));
    EXPECT_EQ(Compact6, compact6);

    /// compact <--> tr_pex

    // extract them into a tr_pex struct...
    auto const pex = tr_pex::from_compact_ipv6(compact6, {});
    ASSERT_EQ(1U, std::size(pex));
    EXPECT_EQ(addr, pex.front().socket_address.address());
    EXPECT_EQ(port, pex.front().socket_address.port());

    // ...serialize that back again too
    std::ranges::fill(compact6, std::byte{});
    out = std::data(compact6);
    out = tr_pex::to_compact(out, pex);
    EXPECT_EQ(std::data(compact6) + std::size(compact6), out);
    EXPECT_EQ(Compact6, compact6);
}

TEST_F(NetTest, compact6TemplatedOverload)
{
    static auto constexpr ExpectedReadable = std::to_array<std::string_view>({
        "1002:1035:4527:3546:7854:1237:3247:3217"sv,
        "2001:db8:1234:5678:9abc:def0:1111:2222"sv,
    });
    static auto constexpr ExpectedPort = std::to_array({ tr_port::from_host(6881), tr_port::from_host(128) });
    static auto constexpr Compact6 = std::to_array<uint8_t>({
        0x10, 0x02, 0x10, 0x35, 0x45, 0x27, 0x35, 0x46, 0x78, 0x54, 0x12, 0x37, 0x32, 0x47, 0x32, 0x17, 0x1A, 0xE1,
        0x20, 0x01, 0x0D, 0xB8, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0, 0x11, 0x11, 0x22, 0x22, 0x00, 0x80,
    });
    static auto constexpr AddedF = std::to_array<uint8_t>({ 0xA5, 0x5A });

    auto const compact6 = std::string_view{ reinterpret_cast<char const*>(std::data(Compact6)), std::size(Compact6) };
    auto const added_f = std::string_view{ reinterpret_cast<char const*>(std::data(AddedF)), std::size(AddedF) };
    auto const pex = tr_pex::from_compact_ipv6(compact6, added_f);

    ASSERT_EQ(std::size(ExpectedReadable), std::size(pex));

    for (size_t i = 0; i < std::size(pex); ++i) {
        EXPECT_EQ(ExpectedReadable[i], pex[i].socket_address.address().display_name());
        EXPECT_EQ(ExpectedPort[i], pex[i].socket_address.port());
        EXPECT_EQ(AddedF[i], pex[i].flags);
    }
}

TEST_F(NetTest, isGlobalUnicastAddress)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "1.0.0.0"sv, true },
        { "10.0.0.0"sv, false },
        { "10.255.0.0"sv, false },
        { "10.255.0.255"sv, false },
        { "100.64.0.0"sv, false },
        { "100.128.0.0"sv, true },
        { "126.0.0.0"sv, true },
        { "127.0.0.0"sv, false },
        { "169.253.255.255"sv, true },
        { "169.254.0.0"sv, false },
        { "169.254.255.255"sv, false },
        { "169.255.0.0"sv, true },
        { "223.0.0.0"sv, true },
        { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, true },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_global_unicast()) << presentation;
    }
}

TEST_F(NetTest, isIPv4CurrentNetwork)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, true },
        { "0.25.37.132"sv, true },
        { "0.255.255.255"sv, true },
        { "1.0.0.0"sv, false },
        { "10.0.0.0"sv, false },
        { "10.255.0.0"sv, false },
        { "10.255.0.255"sv, false },
        { "100.64.0.0"sv, false },
        { "100.128.0.0"sv, false },
        { "126.0.0.0"sv, false },
        { "127.0.0.0"sv, false },
        { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },
        { "169.254.255.255"sv, false },
        { "169.255.0.0"sv, false },
        { "223.0.0.0"sv, false },
        { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_current_network()) << presentation;
    }
}

TEST_F(NetTest, isIPv4And10Private)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "9.255.255.255"sv, false },
        { "10.0.0.0"sv, true },
        { "10.255.0.0"sv, true },
        { "10.255.0.255"sv, true },
        { "10.255.255.255"sv, true },
        { "11.0.0.0"sv, false },
        { "100.128.0.0"sv, false },
        { "126.0.0.0"sv, false },
        { "127.0.0.0"sv, false },
        { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },
        { "169.254.255.255"sv, false },
        { "169.255.0.0"sv, false },
        { "223.0.0.0"sv, false },
        { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_10_private()) << presentation;
    }
}

TEST_F(NetTest, isIPv4CarrierGradeNAT)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "1.0.0.0"sv, false },
        { "10.0.0.0"sv, false },
        { "10.255.0.0"sv, false },
        { "100.63.255.255"sv, false },
        { "100.64.0.0"sv, true },
        { "100.100.32.0"sv, true },
        { "100.127.255.255"sv, true },
        { "100.128.0.0"sv, false },
        { "126.0.0.0"sv, false },
        { "127.0.0.0"sv, false },
        { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },
        { "169.254.255.255"sv, false },
        { "169.255.0.0"sv, false },
        { "223.0.0.0"sv, false },
        { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_carrier_grade_nat()) << presentation;
    }
}

TEST_F(NetTest, isIPv4Loopback)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "1.0.0.0"sv, false },
        { "10.0.0.0"sv, false },
        { "10.255.0.0"sv, false },
        { "10.255.0.255"sv, false },
        { "100.64.0.0"sv, false },
        { "100.128.0.0"sv, false },
        { "126.255.255.255"sv, false },
        { "127.0.0.0"sv, true },
        { "127.12.12.57"sv, true },
        { "127.255.255.255"sv, true },
        { "128.0.0.0"sv, false },
        { "169.254.0.0"sv, false },
        { "169.254.255.255"sv, false },
        { "169.255.0.0"sv, false },
        { "223.0.0.0"sv, false },
        { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_loopback()) << presentation;
    }
}

TEST_F(NetTest, isIPv4LinkLocal)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "1.0.0.0"sv, false },
        { "10.0.0.0"sv, false },
        { "10.255.0.0"sv, false },
        { "10.255.0.255"sv, false },
        { "100.64.0.0"sv, false },
        { "100.128.0.0"sv, false },
        { "126.0.0.0"sv, false },
        { "127.0.0.0"sv, false },
        { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, true },
        { "169.254.235.12"sv, true },
        { "169.254.255.255"sv, true },
        { "169.255.0.0"sv, false },
        { "223.0.0.0"sv, false },
        { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_link_local()) << presentation;
    }
}

TEST_F(NetTest, isIPv4And172Private)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.0"sv, false },      { "10.255.0.255"sv, false },
        { "100.64.0.0"sv, false },      { "100.128.0.0"sv, false },
        { "126.0.0.0"sv, false },       { "127.0.0.0"sv, false },
        { "169.253.255.255"sv, false }, { "169.254.0.0"sv, false },
        { "169.254.255.255"sv, false }, { "172.15.255.255"sv, false },
        { "172.16.0.0"sv, true },       { "172.17.78.245"sv, true },
        { "172.31.255.255"sv, true },   { "172.32.0.0"sv, false },
        { "223.0.0.0"sv, false },       { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_172_private()) << presentation;
    }
}

TEST_F(NetTest, isIPv4IetfProtocolAssignment)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "191.255.255.255"sv, false },
        { "192.0.0.0"sv, true },        { "192.0.0.14"sv, true },
        { "192.0.0.255"sv, true },      { "192.0.1.0"sv, false },
        { "223.0.0.0"sv, false },       { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_ietf_protocol_assignment()) << presentation;
    }
}

TEST_F(NetTest, isIPv4TestNet1)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "192.0.1.255"sv, false },
        { "192.0.2.0"sv, true },        { "192.0.2.14"sv, true },
        { "192.0.2.225"sv, true },      { "192.0.3.0"sv, false },
        { "223.0.0.0"sv, false },       { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_test_net_1()) << presentation;
    }
}

TEST_F(NetTest, isIPv4And6to4Relay)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "192.88.98.255"sv, false },
        { "192.88.99.0"sv, true },      { "192.88.99.14"sv, true },
        { "192.88.99.225"sv, true },    { "192.88.100.0"sv, false },
        { "223.0.0.0"sv, false },       { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_6to4_relay()) << presentation;
    }
}

TEST_F(NetTest, isIPv4And192Private)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "192.167.255.255"sv, false },
        { "192.168.0.0"sv, true },      { "192.168.99.14"sv, true },
        { "192.168.255.225"sv, true },  { "192.169.0.0"sv, false },
        { "223.0.0.0"sv, false },       { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_192_168_private()) << presentation;
    }
}

TEST_F(NetTest, isIPv4Benchmark)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "198.17.255.255"sv, false },
        { "198.18.0.0"sv, true },       { "198.19.99.14"sv, true },
        { "198.19.255.225"sv, true },   { "198.20.0.0"sv, false },
        { "223.0.0.0"sv, false },       { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_benchmark()) << presentation;
    }
}

TEST_F(NetTest, isIPv4TestNet2)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "198.51.99.255"sv, false },
        { "198.51.100.0"sv, true },     { "198.51.100.45"sv, true },
        { "198.51.100.255"sv, true },   { "198.51.101.0"sv, false },
        { "223.0.0.0"sv, false },       { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_test_net_2()) << presentation;
    }
}

TEST_F(NetTest, isIPv4TestNet3)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "203.0.112.255"sv, false },
        { "203.0.113.0"sv, true },      { "203.0.113.45"sv, true },
        { "203.0.113.255"sv, true },    { "203.0.114.0"sv, false },
        { "223.0.0.0"sv, false },       { "224.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_test_net_3()) << presentation;
    }
}

TEST_F(NetTest, isIPv4Multicast)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "203.0.113.255"sv, false },
        { "203.0.114.0"sv, false },     { "223.255.255.255"sv, false },
        { "224.0.0.0"sv, true },        { "230.124.45.18"sv, true },
        { "239.255.255.255"sv, true },  { "240.0.0.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_multicast()) << presentation;
    }
}

TEST_F(NetTest, isIPv4McastTestNet)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "203.0.113.255"sv, false },
        { "203.0.114.0"sv, false },     { "233.251.255.255"sv, false },
        { "233.252.0.0"sv, true },      { "233.252.0.18"sv, true },
        { "233.252.0.255"sv, true },    { "233.252.1.0"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_mcast_test_net()) << presentation;
    }
}

TEST_F(NetTest, isIPv4ReservedClassE)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "203.0.113.255"sv, false },
        { "203.0.114.0"sv, false },     { "239.255.255.255"sv, false },
        { "240.0.0.0"sv, true },        { "247.252.0.18"sv, true },
        { "255.255.255.254"sv, true },  { "255.255.255.255"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_reserved_class_e()) << presentation;
    }
}

TEST_F(NetTest, isIPv4LimitedBroadcast)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },         { "10.0.0.0"sv, false },
        { "10.255.0.255"sv, false },    { "100.64.0.0"sv, false },
        { "127.0.0.0"sv, false },       { "169.253.255.255"sv, false },
        { "169.254.0.0"sv, false },     { "169.254.255.255"sv, false },
        { "172.16.0.0"sv, false },      { "172.17.78.245"sv, false },
        { "172.31.255.255"sv, false },  { "203.0.113.255"sv, false },
        { "203.0.114.0"sv, false },     { "239.255.255.255"sv, false },
        { "240.0.0.0"sv, false },       { "247.252.0.18"sv, false },
        { "255.255.255.254"sv, false }, { "255.255.255.255"sv, true },
        { "0:0:0:0:0:0:0:1"sv, false }, { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv4_limited_broadcast()) << presentation;
    }
}

TEST_F(NetTest, isIPv6Unspecified)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "169.254.0.0"sv, false },
        { "::"sv, true },
        { "0:0:0:0:0:0:0:0"sv, true },
        { "::1"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "0:0:0:0:0:0:0:2"sv, false },
        { "::fffe:ffff:ffff"sv, false },
        { "::ffff:0:0"sv, false },
        { "::ffff:255.255.255.255"sv, false },
        { "::1:0:0:0"sv, false },
        { "2000:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001::"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
        { "2001:0:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001:1::"sv, false },
        { "2001:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2002::"sv, false },
        { "2002:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2003::"sv, false },
        { "fe80::"sv, false },
        { "fe80::1234:5678:9876:5432"sv, false },
        { "fe80::ffff:ffff:ffff:ffff"sv, false },
        { "feff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "ff00::"sv, false },
        { "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv6_unspecified()) << presentation;
    }
}

TEST_F(NetTest, isIPv6Loopback)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "169.254.0.0"sv, false },
        { "::"sv, false },
        { "0:0:0:0:0:0:0:0"sv, false },
        { "::1"sv, true },
        { "0:0:0:0:0:0:0:1"sv, true },
        { "0:0:0:0:0:0:0:2"sv, false },
        { "::fffe:ffff:ffff"sv, false },
        { "::ffff:0:0"sv, false },
        { "::ffff:255.255.255.255"sv, false },
        { "::1:0:0:0"sv, false },
        { "2000:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001::"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
        { "2001:0:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001:1::"sv, false },
        { "2001:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2002::"sv, false },
        { "2002:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2003::"sv, false },
        { "fe80::"sv, false },
        { "fe80::1234:5678:9876:5432"sv, false },
        { "fe80::ffff:ffff:ffff:ffff"sv, false },
        { "feff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "ff00::"sv, false },
        { "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv6_loopback()) << presentation;
    }
}

TEST_F(NetTest, isIPv6IPv4Mapped)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "169.254.0.0"sv, false },
        { "::"sv, false },
        { "0:0:0:0:0:0:0:0"sv, false },
        { "::1"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "0:0:0:0:0:0:0:2"sv, false },
        { "::fffe:ffff:ffff"sv, false },
        { "::ffff:0:0"sv, true },
        { "::ffff:255.255.255.255"sv, true },
        { "::1:0:0:0"sv, false },
        { "2000:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001::"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
        { "2001:0:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001:1::"sv, false },
        { "2001:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2002::"sv, false },
        { "2002:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2003::"sv, false },
        { "fe80::"sv, false },
        { "fe80::1234:5678:9876:5432"sv, false },
        { "fe80::ffff:ffff:ffff:ffff"sv, false },
        { "feff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "ff00::"sv, false },
        { "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv6_ipv4_mapped()) << presentation;
    }
}

TEST_F(NetTest, isIPv6Teredo)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "169.254.0.0"sv, false },
        { "::"sv, false },
        { "0:0:0:0:0:0:0:0"sv, false },
        { "::1"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "0:0:0:0:0:0:0:2"sv, false },
        { "::fffe:ffff:ffff"sv, false },
        { "::ffff:0:0"sv, false },
        { "::ffff:255.255.255.255"sv, false },
        { "::1:0:0:0"sv, false },
        { "2000:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001::"sv, true },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, true },
        { "2001:0:ffff:ffff:ffff:ffff:ffff:ffff"sv, true },
        { "2001:1::"sv, false },
        { "2001:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2002::"sv, false },
        { "2002:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2003::"sv, false },
        { "fe80::"sv, false },
        { "fe80::1234:5678:9876:5432"sv, false },
        { "fe80::ffff:ffff:ffff:ffff"sv, false },
        { "feff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "ff00::"sv, false },
        { "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv6_teredo()) << presentation;
    }
}

TEST_F(NetTest, isIPv6And6to4)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "169.254.0.0"sv, false },
        { "::"sv, false },
        { "0:0:0:0:0:0:0:0"sv, false },
        { "::1"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "0:0:0:0:0:0:0:2"sv, false },
        { "::fffe:ffff:ffff"sv, false },
        { "::ffff:0:0"sv, false },
        { "::ffff:255.255.255.255"sv, false },
        { "::1:0:0:0"sv, false },
        { "2000:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001::"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
        { "2001:0:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001:1::"sv, false },
        { "2001:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2002::"sv, true },
        { "2002:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, true },
        { "2003::"sv, false },
        { "fe80::"sv, false },
        { "fe80::1234:5678:9876:5432"sv, false },
        { "fe80::ffff:ffff:ffff:ffff"sv, false },
        { "feff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "ff00::"sv, false },
        { "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv6_6to4()) << presentation;
    }
}

TEST_F(NetTest, isIPv6LinkLocal)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "169.254.0.0"sv, false },
        { "::"sv, false },
        { "0:0:0:0:0:0:0:0"sv, false },
        { "::1"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "0:0:0:0:0:0:0:2"sv, false },
        { "::fffe:ffff:ffff"sv, false },
        { "::ffff:0:0"sv, false },
        { "::ffff:255.255.255.255"sv, false },
        { "::1:0:0:0"sv, false },
        { "2000:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001::"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
        { "2001:0:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001:1::"sv, false },
        { "2001:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2002::"sv, false },
        { "2002:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2003::"sv, false },
        { "fe80::"sv, true },
        { "fe80::1234:5678:9876:5432"sv, true },
        { "fe80::ffff:ffff:ffff:ffff"sv, true },
        { "feff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "ff00::"sv, false },
        { "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv6_link_local()) << presentation;
    }
}

TEST_F(NetTest, isIPv6Multicast)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "0.0.0.0"sv, false },
        { "169.254.0.0"sv, false },
        { "::"sv, false },
        { "0:0:0:0:0:0:0:0"sv, false },
        { "::1"sv, false },
        { "0:0:0:0:0:0:0:1"sv, false },
        { "0:0:0:0:0:0:0:2"sv, false },
        { "::fffe:ffff:ffff"sv, false },
        { "::ffff:0:0"sv, false },
        { "::ffff:255.255.255.255"sv, false },
        { "::1:0:0:0"sv, false },
        { "2000:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001::"sv, false },
        { "2001:0:0eab:dead::a0:abcd:4e"sv, false },
        { "2001:0:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2001:1::"sv, false },
        { "2001:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2002::"sv, false },
        { "2002:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "2003::"sv, false },
        { "fe80::"sv, false },
        { "fe80::1234:5678:9876:5432"sv, false },
        { "fe80::ffff:ffff:ffff:ffff"sv, false },
        { "feff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, false },
        { "ff00::"sv, true },
        { "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"sv, true },
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const address = tr_address::from_string(presentation);
        ASSERT_TRUE(address.has_value());
        EXPECT_EQ(expected, address->is_ipv6_multicast()) << presentation;
    }
}

TEST_F(NetTest, ipCompare)
{
    static constexpr auto IpPairs = std::array{
        std::tuple{ "223.18.245.229"sv, "8.8.8.8"sv, std::strong_ordering::greater },
        std::tuple{ "0.0.0.0"sv, "255.255.255.255"sv, std::strong_ordering::less },
        std::tuple{ "8.8.8.8"sv, "8.8.8.8"sv, std::strong_ordering::equal },
        std::tuple{ "8.8.8.8"sv, "2001:0:0eab:dead::a0:abcd:4e"sv, std::strong_ordering::less },
        std::tuple{ "2001:1890:1112:1::20"sv, "2001:0:0eab:dead::a0:abcd:4e"sv, std::strong_ordering::greater },
        std::tuple{ "2001:1890:1112:1::20"sv, "[2001:0:0eab:dead::a0:abcd:4e]"sv, std::strong_ordering::greater },
        std::tuple{ "2001:1890:1112:1::20"sv, "2001:1890:1112:1::20"sv, std::strong_ordering::equal },
        std::tuple{ "2001:1890:1112:1::20"sv, "[2001:1890:1112:1::20]"sv, std::strong_ordering::equal },
    };

    for (auto const& [sv1, sv2, res] : IpPairs) {
        auto const ip1 = *tr_address::from_string(sv1);
        auto const ip2 = *tr_address::from_string(sv2);

        EXPECT_EQ(ip1 <=> ip2, res) << sv1 << ' ' << sv2;
        EXPECT_EQ(ip1 < ip2, res < 0) << sv1 << ' ' << sv2;
        EXPECT_EQ(ip1 <= ip2, res <= 0) << sv1 << ' ' << sv2;
        EXPECT_EQ(ip1 > ip2, res > 0) << sv1 << ' ' << sv2;
        EXPECT_EQ(ip1 >= ip2, res >= 0) << sv1 << ' ' << sv2;
        EXPECT_EQ(ip1 == ip2, res == 0) << sv1 << ' ' << sv2;
        EXPECT_EQ(ip1 != ip2, res != 0) << sv1 << ' ' << sv2;
    }
}

TEST_F(NetTest, IPv4MappedAddress)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, std::string_view>>({
        { "::ffff:1.0.0.0"sv, "1.0.0.0"sv },
        { "::ffff:10.0.0.0"sv, "10.0.0.0"sv },
        { "::ffff:10.255.0.0"sv, "10.255.0.0"sv },
        { "::ffff:10.255.0.255"sv, "10.255.0.255"sv },
        { "::ffff:100.64.0.0"sv, "100.64.0.0"sv },
        { "::ffff:100.128.0.0"sv, "100.128.0.0"sv },
        { "::ffff:126.0.0.0"sv, "126.0.0.0"sv },
        { "::ffff:127.0.0.0"sv, "127.0.0.0"sv },
        { "::ffff:169.253.255.255"sv, "169.253.255.255"sv },
        { "::ffff:169.254.0.0"sv, "169.254.0.0"sv },
        { "::ffff:169.254.255.255"sv, "169.254.255.255"sv },
        { "::ffff:169.255.0.0"sv, "169.255.0.0"sv },
        { "::ffff:223.0.0.0"sv, "223.0.0.0"sv },
        { "::ffff:224.0.0.0"sv, "224.0.0.0"sv },
    });

    for (auto const& [mapped_sv, native_sv] : Tests) {
        auto const mapped = tr_address::from_string(mapped_sv);
        ASSERT_TRUE(mapped);

        auto const native = mapped->from_ipv4_mapped();
        ASSERT_TRUE(native);

        EXPECT_EQ(native_sv, native->display_name());
    }
}

TEST_F(NetTest, isValidForPeers)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "1.2.3.4:6881"sv, true },
        { "[2001:db8::1]:6881"sv, true },
        { "0.0.0.0:6881"sv, false }, // "this network"
        { "0.1.2.3:6881"sv, false }, // "this network"
        { "[::]:6881"sv, false }, // unspecified
        { "224.0.0.1:6881"sv, false }, // multicast
        { "239.255.255.255:6881"sv, false }, // multicast
        { "[ff02::1]:6881"sv, false }, // multicast
        { "[fe80::1]:6881"sv, false }, // link-local
        { "[::ffff:1.2.3.4]:6881"sv, false }, // ipv4-mapped
        { "[::ffff:127.0.0.1]:6881"sv, false }, // ipv4-mapped
        { "127.0.0.1:6881"sv, false }, // loopback, see LoopbackTests
        { "[::1]:6881"sv, false }, // loopback, see LoopbackTests
    });

    for (auto const& [presentation, expected] : Tests) {
        auto const socket_address = tr_socket_address::from_string(presentation);
        ASSERT_TRUE(socket_address.has_value()) << presentation;
        EXPECT_EQ(expected, socket_address->is_valid_for_peers(TR_PEER_FROM_TRACKER)) << presentation;
    }

    // a peer address without a port is useless
    {
        auto const address = tr_address::from_string("1.2.3.4"sv);
        ASSERT_TRUE(address.has_value());
        EXPECT_FALSE(tr_socket_address(*address, tr_port{}).is_valid_for_peers(TR_PEER_FROM_TRACKER));
    }

    // loopback peers are only accepted from sources that can legitimately name them
    static auto constexpr LoopbackTests = std::to_array<std::pair<tr_peer_from, bool>>({
        { TR_PEER_FROM_INCOMING, true },
        { TR_PEER_FROM_LPD, true },
        { TR_PEER_FROM_RESUME, true },
        { TR_PEER_FROM_TRACKER, false },
        { TR_PEER_FROM_DHT, false },
        { TR_PEER_FROM_PEX, false },
        { TR_PEER_FROM_LTEP, false },
        { TR_PEER_FROM_HOLEPUNCH, false },
    });

    for (auto const& presentation : { "127.0.0.1:6881"sv, "[::1]:6881"sv }) {
        auto const socket_address = tr_socket_address::from_string(presentation);
        ASSERT_TRUE(socket_address.has_value()) << presentation;

        for (auto const& [from, expected] : LoopbackTests) {
            EXPECT_EQ(expected, socket_address->is_valid_for_peers(from)) << presentation << " from " << from;
        }
    }
}

TEST_F(NetTest, bindInterfaceIsDefault)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { ""sv, true },
        { "  "sv, true },
        { "utun4"sv, false },
        { " utun4 "sv, false },
        { "blocked"sv, false },
    });

    for (auto const& [name, expected] : Tests) {
        EXPECT_EQ(expected, tr_net_interface_is_default(name)) << '"' << name << '"';
    }
}

TEST_F(NetTest, bindInterfaceIsBlocked)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "blocked"sv, true },
        { " blocked "sv, true },
        { ""sv, false },
        { "utun4"sv, false },
    });

    for (auto const& [name, expected] : Tests) {
        EXPECT_EQ(expected, tr_net_interface_is_blocked(name)) << '"' << name << '"';
    }
}

TEST_F(NetTest, effectiveBindInterface)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, std::string_view>>({
        { ""sv, ""sv },
        { "  "sv, ""sv },
        { " utun4 "sv, "utun4"sv },
        { "blocked"sv, "blocked"sv },
    });

    for (auto const& [name, expected] : Tests) {
        EXPECT_EQ(expected, tr_net_effective_bind_interface(name)) << '"' << name << '"';
    }
}

TEST_F(NetTest, interfaceHasIpv4)
{
    if (!TrNetCanBindInterface) {
        GTEST_SKIP() << "this platform lists no interfaces to bind to";
    }

    EXPECT_TRUE(tr_net_interface_has_ipv4(LoopbackInterface));
    EXPECT_FALSE(tr_net_interface_has_ipv4("tr-no-such-interface"sv));
    EXPECT_FALSE(tr_net_interface_has_ipv4(""sv));
}

TEST_F(NetTest, networkManagerStateNames)
{
    using Manager = tr_net_manager;
    using State = tr_net_nm_state;

    // NetworkManager counts only for what it brought up from its own profiles
    EXPECT_EQ(Manager::NetworkManager, tr_net_interface_manager("enp5s0"sv, State::Configured));
    EXPECT_EQ(Manager::Other, tr_net_interface_manager("enp5s0"sv, State::External));
    EXPECT_EQ(Manager::Other, tr_net_interface_manager("enp5s0"sv, State::Unknown));

    // Docker's and libvirt's bridges, which NetworkManager only follows
    EXPECT_EQ(Manager::Docker, tr_net_interface_manager("docker0"sv, State::External));
    EXPECT_EQ(Manager::Docker, tr_net_interface_manager("br-1a24b37ec1e0"sv, State::External));
    EXPECT_EQ(Manager::Docker, tr_net_interface_manager("br-1a24b37ec1e0"sv, State::Unknown));
    EXPECT_EQ(Manager::Libvirt, tr_net_interface_manager("virbr0"sv, State::External));
    EXPECT_EQ(Manager::Libvirt, tr_net_interface_manager("virbr12"sv, State::Unknown));

    // a bridge with a name of its own, or one that only looks alike
    EXPECT_EQ(Manager::Other, tr_net_interface_manager("br-trupnp"sv, State::External));
    EXPECT_EQ(Manager::Other, tr_net_interface_manager("br-1A24B37EC1E0"sv, State::External));
    EXPECT_EQ(Manager::Other, tr_net_interface_manager("br-1a24b37ec1e"sv, State::External));
    EXPECT_EQ(Manager::Other, tr_net_interface_manager("br-"sv, State::External));
    EXPECT_EQ(Manager::Other, tr_net_interface_manager("virbr"sv, State::External));
    EXPECT_EQ(Manager::Other, tr_net_interface_manager("virbr0-nic"sv, State::External));

    // the session_get values
    EXPECT_EQ("networkmanager"sv, tr_net_manager_name(Manager::NetworkManager));
    EXPECT_EQ("docker"sv, tr_net_manager_name(Manager::Docker));
    EXPECT_EQ("libvirt"sv, tr_net_manager_name(Manager::Libvirt));
    EXPECT_EQ("other"sv, tr_net_manager_name(Manager::Other));
}

// The first answer already has what NetworkManager reports, so a settings UI's
// first look shows its interfaces as its. Run alone, as ctest runs each test,
// this is the process's first ask. Without NetworkManager, both answers are empty.
TEST_F(NetTest, networkManagerStatesAreThereFromTheFirstAnswer)
{
    auto const first = tr_net_networkmanager_states();

    // long enough for a background query to finish, and short of the answer's max age
    std::this_thread::sleep_for(std::chrono::seconds{ 2 });
    EXPECT_EQ(first, tr_net_networkmanager_states());
}

TEST_F(NetTest, addressTags)
{
    using Origin = tr_net_address_origin;
    auto const tags = [](std::string_view const address, Origin const origin = Origin::Unknown) {
        auto const addr = tr_address::from_string(address);
        EXPECT_TRUE(addr) << address;
        return tr_net_address_tags({ .address = addr.value_or(tr_address{}), .origin = origin });
    };
    using Tags = std::vector<std::string_view>;

    // the scope comes from the address, the origin from the OS
    EXPECT_EQ((Tags{ "gua"sv, "slaac-privacy"sv }), tags("2a01:799:3a1::1"sv, Origin::SlaacPrivacy));
    EXPECT_EQ((Tags{ "gua"sv, "slaac-stable"sv }), tags("2a02:1:2::abcd"sv, Origin::SlaacStable));
    EXPECT_EQ((Tags{ "ula"sv, "dhcp"sv }), tags("fd12:3456::2"sv, Origin::Dhcp));
    EXPECT_EQ((Tags{ "link-local"sv }), tags("fe80::1"sv));
    EXPECT_EQ((Tags{ "nat64"sv }), tags("64:ff9b::c000:201"sv));
    EXPECT_EQ((Tags{ "nat64"sv }), tags("64:ff9b:1::1"sv));

    // ranges carved out of 2000::/3 aren't global unicast
    EXPECT_EQ((Tags{ "documentation"sv }), tags("2001:db8:1:2::ffff"sv));
    EXPECT_EQ((Tags{ "documentation"sv }), tags("3fff:fff::1"sv));
    EXPECT_EQ((Tags{ "gua"sv }), tags("3fff:1000::1"sv)); // just past 3fff::/20
    EXPECT_EQ((Tags{ "teredo"sv }), tags("2001:0:4136:e378::1"sv));
    EXPECT_EQ((Tags{ "6to4"sv }), tags("2002:c000:201::1"sv));
    EXPECT_EQ((Tags{ "gua"sv }), tags("2001:470::1"sv));

    // a NAT64 /96 must be followed by zeros up to the embedded IPv4 address
    EXPECT_EQ(Tags{}, tags("64:ff9b:0:1::1"sv));

    EXPECT_EQ((Tags{ "site-local"sv }), tags("fec0::1"sv));
    EXPECT_EQ((Tags{ "loopback"sv }), tags("::1"sv));

    // IPv4 addresses have no tags at all
    EXPECT_EQ(Tags{}, tags("192.168.1.5"sv, Origin::Dhcp));
}

TEST_F(NetTest, isBindAddress)
{
    // empty, even padded, means any address
    EXPECT_TRUE(tr_net_is_bind_address(""sv, TR_AF_INET));
    EXPECT_TRUE(tr_net_is_bind_address("  "sv, TR_AF_INET6));

    EXPECT_TRUE(tr_net_is_bind_address(" 192.168.1.5 "sv, TR_AF_INET));
    EXPECT_TRUE(tr_net_is_bind_address("fd00::2"sv, TR_AF_INET6));

    // the other family, a port, brackets, or no address at all
    EXPECT_FALSE(tr_net_is_bind_address("fd00::2"sv, TR_AF_INET));
    EXPECT_FALSE(tr_net_is_bind_address("192.168.1.5"sv, TR_AF_INET6));
    EXPECT_FALSE(tr_net_is_bind_address("192.168.1.5:51413"sv, TR_AF_INET));
    EXPECT_FALSE(tr_net_is_bind_address("[fd00::2]:80"sv, TR_AF_INET6));
    EXPECT_FALSE(tr_net_is_bind_address("[fd00::2]"sv, TR_AF_INET6));
    EXPECT_FALSE(tr_net_is_bind_address("192.168.1.256"sv, TR_AF_INET));
    EXPECT_FALSE(tr_net_is_bind_address("wg0"sv, TR_AF_INET));
}

TEST_F(NetTest, interfaceIndex)
{
    EXPECT_EQ(0U, tr_net_interface_index(""sv));
    EXPECT_EQ(0U, tr_net_interface_index("blocked"sv));
    EXPECT_EQ(0U, tr_net_interface_index("tr-no-such-interface"sv));

#ifndef _WIN32
    EXPECT_NE(0U, tr_net_interface_index(fmt::format(" {} ", LoopbackInterface)));
#endif
}

TEST_F(NetTest, socketIsBoundToTheNamedInterface)
{
    if (!TrNetCanBindInterface) {
        GTEST_SKIP() << "this platform can't bind sockets to an interface by name";
    }

    if (!tr::test::canReadBoundInterface()) {
        GTEST_SKIP() << "the kernel can't report what a socket is bound to";
    }

    for (auto const type : { TR_AF_INET, TR_AF_INET6 }) {
        auto const sock = socket(tr_ip_protocol_to_af(type), SOCK_DGRAM, 0);
        if (!is_valid_socket(sock)) {
            continue; // no IPv6 on this host
        }

        EXPECT_TRUE(tr_netSetSocketInterface(sock, type, LoopbackInterface)) << tr_ip_protocol_to_sv(type);
        EXPECT_EQ(tr_net_interface_index(LoopbackInterface), tr::test::boundInterfaceIndex(sock, type))
            << tr_ip_protocol_to_sv(type);

        tr_net_close_socket(sock);
    }
}

TEST_F(NetTest, interfaceStatus)
{
    using State = tr_net_bind_status::State;

    EXPECT_EQ(State::Default, tr_net_interface_status(""sv).state);
    EXPECT_EQ(State::Default, tr_net_interface_status("  "sv).state);
    EXPECT_EQ(State::Blocked, tr_net_interface_status("blocked"sv).state);

    if (!TrNetCanBindInterface) {
        EXPECT_EQ(State::Unsupported, tr_net_interface_status(LoopbackInterface).state);
        return;
    }

    EXPECT_EQ(State::Missing, tr_net_interface_status("tr-no-such-interface"sv).state);

    // the loopback interface exists, and binding to it succeeds
    auto const sock = socket(PF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(is_valid_socket(sock));
    EXPECT_TRUE(tr_netSetSocketInterface(sock, TR_AF_INET, LoopbackInterface));
    tr_net_close_socket(sock);

    auto const status = tr_net_interface_status(LoopbackInterface);
    EXPECT_EQ(State::Ok, status.state);
    EXPECT_TRUE(std::empty(status.error));
}

TEST_F(NetTest, interfaceStatusIsPerInterface)
{
    using State = tr_net_bind_status::State;

    if (!TrNetCanBindInterface) {
        GTEST_SKIP() << "this platform can't bind sockets to an interface by name";
    }

    auto const other = tr::test::otherInterface();
    if (!other) {
        GTEST_SKIP() << "needs a network interface besides loopback";
    }

    // an invalid socket makes the OS refuse a bind to an interface that exists
    auto const refuse_bind = [](std::string_view const name) {
        EXPECT_FALSE(tr_netSetSocketInterface(TR_BAD_SOCKET, TR_AF_INET, name, true)) << name;
    };
    auto const bind = [](std::string_view const name) {
        auto const sock = socket(PF_INET, SOCK_DGRAM, 0);
        EXPECT_TRUE(is_valid_socket(sock));
        auto const ok = tr_netSetSocketInterface(sock, TR_AF_INET, name, true);
        tr_net_close_socket(sock);
        return ok;
    };

    // a refusal on one interface doesn't hide an earlier refusal on another
    refuse_bind(LoopbackInterface);
    refuse_bind(*other);
    EXPECT_EQ(State::BindFailed, tr_net_interface_status(LoopbackInterface).state);
    EXPECT_EQ(State::BindFailed, tr_net_interface_status(*other).state);

    // nor does a successful bind on one interface clear another's refusal
    EXPECT_TRUE(bind(LoopbackInterface));
    EXPECT_EQ(State::Ok, tr_net_interface_status(LoopbackInterface).state);
    EXPECT_EQ(State::BindFailed, tr_net_interface_status(*other).state);

    // binding to the other interface may need privileges; only its success clears its refusal
    if (bind(*other)) {
        EXPECT_EQ(State::Ok, tr_net_interface_status(*other).state);
    }

    // the refusals are process-wide, so later tests mustn't inherit them
    tr_net_forget_bind_refusal(*other);
    EXPECT_NE(State::BindFailed, tr_net_interface_status(*other).state);
}

TEST_F(NetTest, missingInterfaceWarnsOncePerOutage)
{
    if (!TrNetCanBindInterface) {
        GTEST_SKIP() << "this platform can't bind sockets to an interface by name";
    }

    static auto constexpr Missing = "tr-no-such-interface"sv;

    // Binds a fresh socket to `name` and returns how many warnings that logged.
    auto const bind_and_count_warnings = [](std::string_view const name) {
        tr_logClearQueue();
        auto const sock = socket(PF_INET, SOCK_DGRAM, 0);
        EXPECT_TRUE(is_valid_socket(sock));
        (void)tr_netSetSocketInterface(sock, TR_AF_INET, name);
        tr_net_close_socket(sock);
        auto const messages = tr_logGetQueue();
        return std::ranges::count_if(messages, [](auto const& msg) { return msg.level == TR_LOG_WARN; });
    };

    auto const old_level = tr_logGetLevel();
    tr_logSetLevel(TR_LOG_WARN);
    tr_logSetQueueEnabled(true);

    // a bind that succeeds ends any outage an earlier test left behind
    EXPECT_EQ(0, bind_and_count_warnings(LoopbackInterface));

    EXPECT_EQ(1, bind_and_count_warnings(Missing));
    EXPECT_EQ(0, bind_and_count_warnings(Missing));

    // once a socket binds again, the next outage warns again
    EXPECT_EQ(0, bind_and_count_warnings(LoopbackInterface));
    EXPECT_EQ(1, bind_and_count_warnings(Missing));

    // as it does after a socket on the default route
    EXPECT_EQ(0, bind_and_count_warnings(""sv));
    EXPECT_EQ(1, bind_and_count_warnings(Missing));

    tr_logSetQueueEnabled(false);
    tr_logClearQueue();
    tr_logSetLevel(old_level);
}
