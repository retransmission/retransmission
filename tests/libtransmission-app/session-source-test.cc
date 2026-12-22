// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session-source.h"

#include "test-fixtures.h"

namespace
{

using namespace std::literals;
using tr::app::SessionSource;
using Problem = SessionSource::Problem;

using SessionSourceTest = TransmissionTest;

[[nodiscard]] SessionSource remote_source()
{
    return SessionSource{
        .remote = true,
        .host = "example.com",
        .port = 9091,
        .https = false,
        .url_base_path = "/transmission/",
        .requires_authentication = true,
        .username = "alice",
        .password = "secret",
    };
}

TEST_F(SessionSourceTest, roundTripsThroughPrefs)
{
    auto prefs = tr::app::Prefs{};
    auto source = remote_source();
    source.https = true;
    source.save(prefs);

    EXPECT_TRUE(prefs.get<bool>(TR_KEY_remote_session_enabled));
    EXPECT_EQ("example.com"sv, prefs.get<std::string>(TR_KEY_remote_session_host));
    EXPECT_EQ(9091, prefs.get<int>(TR_KEY_remote_session_port));
    EXPECT_TRUE(prefs.get<bool>(TR_KEY_remote_session_https));
    EXPECT_EQ("/transmission/"sv, prefs.get<std::string>(TR_KEY_remote_session_url_base_path));
    EXPECT_TRUE(prefs.get<bool>(TR_KEY_remote_session_requires_authentication));
    EXPECT_EQ("alice"sv, prefs.get<std::string>(TR_KEY_remote_session_username));
    EXPECT_EQ("secret"sv, prefs.get<std::string>(TR_KEY_remote_session_password));

    auto const loaded = SessionSource::from_prefs(prefs);
    EXPECT_TRUE(loaded.remote);
    EXPECT_EQ(source.host, loaded.host);
    EXPECT_EQ(source.port, loaded.port);
    EXPECT_TRUE(loaded.https);
    EXPECT_EQ(source.url_base_path, loaded.url_base_path);
    EXPECT_TRUE(loaded.requires_authentication);
    EXPECT_EQ(source.username, loaded.username);
    EXPECT_EQ(source.password, loaded.password);
}

TEST_F(SessionSourceTest, savesItsNormalizedFields)
{
    auto prefs = tr::app::Prefs{};
    auto source = remote_source();
    source.host = " example.com\t";
    source.url_base_path = "custom";
    source.save(prefs);

    EXPECT_EQ("example.com"sv, prefs.get<std::string>(TR_KEY_remote_session_host));
    EXPECT_EQ("/custom/"sv, prefs.get<std::string>(TR_KEY_remote_session_url_base_path));
}

TEST_F(SessionSourceTest, normalizesTheBasePathToTheDaemonsForm)
{
    static auto constexpr Tests = std::array{
        std::pair{ "/transmission/"sv, "/transmission/"sv },
        std::pair{ "/transmission"sv, "/transmission/"sv },
        std::pair{ "transmission/"sv, "/transmission/"sv },
        std::pair{ "a/b"sv, "/a/b/"sv },
        std::pair{ " /transmission/ "sv, "/transmission/"sv },
        std::pair{ ""sv, "/"sv },
        std::pair{ "/"sv, "/"sv },
    };

    for (auto const& [path, expected] : Tests) {
        auto source = remote_source();
        source.url_base_path = path;
        EXPECT_EQ(expected, source.normalized().url_base_path) << path;
    }
}

TEST_F(SessionSourceTest, findsTheFirstProblem)
{
    struct LocalTest {
        std::string_view host;
        int port;
        bool requires_authentication;
        std::string_view username;
        std::optional<Problem> expected;
    };

    static auto constexpr Tests = std::to_array<LocalTest>({
        { .host = "example.com"sv,
          .port = 9091,
          .requires_authentication = true,
          .username = "alice"sv,
          .expected = std::nullopt },
        { .host = " example.com "sv,
          .port = 9091,
          .requires_authentication = true,
          .username = "alice"sv,
          .expected = std::nullopt },
        { .host = "192.168.1.2"sv, .port = 1, .requires_authentication = false, .username = ""sv, .expected = std::nullopt },
        { .host = "::1"sv, .port = 65535, .requires_authentication = false, .username = ""sv, .expected = std::nullopt },
        { .host = "[fe80::1%eth0]"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = std::nullopt },
        { .host = "[::1]"sv, .port = 9091, .requires_authentication = false, .username = ""sv, .expected = std::nullopt },
        { .host = "::ffff:192.168.1.2"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = std::nullopt },
        { .host = "my_nas.local"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = std::nullopt },
        { .host = "bücher.example"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = std::nullopt },
        { .host = ""sv, .port = 9091, .requires_authentication = false, .username = ""sv, .expected = Problem::NoHost },
        { .host = "  "sv, .port = 9091, .requires_authentication = false, .username = ""sv, .expected = Problem::NoHost },
        { .host = "http://example.com"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = Problem::BadHost },
        { .host = "example.com/transmission"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = Problem::BadHost },
        { .host = "my nas"sv, .port = 9091, .requires_authentication = false, .username = ""sv, .expected = Problem::BadHost },
        { .host = "alice@example.com"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = Problem::BadHost },
        { .host = "example.com:9091"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = Problem::BadHost },
        { .host = "192.168.1.2:9091"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = Problem::BadHost },
        { .host = "[example.com]"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = Problem::BadHost },
        { .host = "[::1"sv, .port = 9091, .requires_authentication = false, .username = ""sv, .expected = Problem::BadHost },
        { .host = "example%com"sv,
          .port = 9091,
          .requires_authentication = false,
          .username = ""sv,
          .expected = Problem::BadHost },
        { .host = "example.com"sv,
          .port = 0,
          .requires_authentication = false,
          .username = ""sv,
          .expected = Problem::BadPort },
        { .host = "example.com"sv,
          .port = 65536,
          .requires_authentication = false,
          .username = ""sv,
          .expected = Problem::BadPort },
        { .host = "example.com"sv,
          .port = 9091,
          .requires_authentication = true,
          .username = ""sv,
          .expected = Problem::NoUsername },
        { .host = ""sv, .port = 0, .requires_authentication = true, .username = ""sv, .expected = Problem::NoHost },
    });

    for (auto const& test : Tests) {
        auto source = remote_source();
        source.host = test.host;
        source.port = test.port;
        source.requires_authentication = test.requires_authentication;
        source.username = test.username;
        EXPECT_EQ(test.expected, source.problem()) << test.host << ':' << test.port;
    }
}

// The remote fields are kept for the next time the user picks a remote session.
TEST_F(SessionSourceTest, anEmbeddedSourceHasNoProblem)
{
    auto source = SessionSource{};
    EXPECT_EQ(std::nullopt, source.problem());

    source.port = -1;
    source.requires_authentication = true;
    EXPECT_EQ(std::nullopt, source.problem());
}

TEST_F(SessionSourceTest, enablesTheFieldsItUses)
{
    auto source = remote_source();
    EXPECT_TRUE(source.has_remote_fields());
    EXPECT_TRUE(source.has_credentials());

    source.requires_authentication = false;
    EXPECT_TRUE(source.has_remote_fields());
    EXPECT_FALSE(source.has_credentials());

    source.requires_authentication = true;
    source.remote = false;
    EXPECT_FALSE(source.has_remote_fields());
    EXPECT_FALSE(source.has_credentials());
}

TEST_F(SessionSourceTest, startsTheSameSessionWhenOnlyUnusedFieldsDiffer)
{
    auto const base = remote_source();

    auto embedded = SessionSource{};
    auto other_embedded = base;
    other_embedded.remote = false;
    EXPECT_TRUE(embedded.starts_same_session_as(other_embedded));
    EXPECT_FALSE(embedded.starts_same_session_as(base));

    auto unnormalized = base;
    unnormalized.host = " example.com ";
    unnormalized.url_base_path = "transmission";
    EXPECT_TRUE(unnormalized.starts_same_session_as(base));

    auto no_auth = base;
    no_auth.requires_authentication = false;
    auto no_auth_other_credentials = no_auth;
    no_auth_other_credentials.username = "bob";
    no_auth_other_credentials.password = "hunter2";
    EXPECT_TRUE(no_auth.starts_same_session_as(no_auth_other_credentials));
    EXPECT_FALSE(no_auth.starts_same_session_as(base));
}

TEST_F(SessionSourceTest, startsAnotherSessionWhenAUsedFieldDiffers)
{
    auto const base = remote_source();
    auto const differ = [&base](auto&& change) {
        auto source = base;
        change(source);
        return !source.starts_same_session_as(base) && !base.starts_same_session_as(source);
    };

    EXPECT_TRUE(differ([](SessionSource& s) { s.host = "example.org"; }));
    EXPECT_TRUE(differ([](SessionSource& s) { s.port = 9092; }));
    EXPECT_TRUE(differ([](SessionSource& s) { s.https = true; }));
    EXPECT_TRUE(differ([](SessionSource& s) { s.url_base_path = "/other/"; }));
    EXPECT_TRUE(differ([](SessionSource& s) { s.username = "bob"; }));
    EXPECT_TRUE(differ([](SessionSource& s) { s.password = "hunter2"; }));
}

} // namespace
