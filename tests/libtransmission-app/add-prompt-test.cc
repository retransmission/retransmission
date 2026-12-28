// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/file-utils.h> // tr_file_read(), tr_file_save()
#include <libtransmission/file.h>

#include "libtransmission-app/add-data.h"
#include "libtransmission-app/add-prompt.h"
#include "libtransmission-app/file-tree.h"
#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-keys.h"
#include "libtransmission-app/torrent.h"

#include "mock-rpc-server.h"
#include "session-fixtures.h"

using namespace std::literals;
using namespace tr::app;
using SourceField = AddPrompt::SourceField;
using Type = AddData::Type;

namespace
{

auto constexpr Alice = "alice_in_wonderland_librivox_archive.torrent"sv;
auto constexpr Arch = "archlinux-2025.05.01-x86_64.iso.torrent"sv;
auto constexpr Debian = "debian-11.2.0-amd64-DVD-1.iso.torrent"sv;
auto constexpr MagnetLink = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=Example"sv;

class AppAddPromptTest : public EmbeddedRpcSessionTest<>
{
protected:
    // copies a test asset into the sandbox, for a test that looks at what becomes of the file
    [[nodiscard]] std::string copy_asset(std::string_view const asset, std::string_view const name = {}) const
    {
        auto path = fmt::format("{:s}/{:s}", sandbox_dir(), std::empty(name) ? asset : name);
        EXPECT_TRUE(tr_sys_path_copy(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, asset), path));
        return path;
    }

    [[nodiscard]] static std::string asset_contents(std::string_view const asset)
    {
        auto contents = std::vector<char>{};
        EXPECT_TRUE(tr_file_read(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, asset), contents));
        return std::string{ std::data(contents), std::size(contents) };
    }

    // adds `asset` and waits until the list has it
    void add_and_list(std::string_view const asset)
    {
        auto const n_listed = session_.torrents().size() + 1U;
        session_.add_torrent(AddData{ copy_asset(asset) });
        ASSERT_TRUE(loop_.pump_until([this, n_listed] { return session_.torrents().size() == n_listed; }));
    }

    // counts `prompt`'s `changed`, recording what it held each time
    struct Watcher {
        explicit Watcher(AddPrompt& prompt)
            : connection{ prompt.changed.connect_scoped([this, &prompt] { types.push_back(prompt.add().type); }) }
        {
        }

        std::vector<Type> types;
        sigslot::scoped_connection connection;
    };

    std::vector<Session::AddReport> reports_;

private:
    sigslot::scoped_connection report_connection_ = session_.torrent_add_report.connect_scoped(
        [this](Session::AddReport const& report) { reports_.push_back(report); });
};

TEST_F(AppAddPromptTest, aFileOpensInAFilePicker)
{
    auto add = AddData{ copy_asset(Arch) };
    add.trash_source = true;
    auto const prompt = AddPrompt{ session_, add };

    EXPECT_EQ(SourceField::File, prompt.source_field());
    EXPECT_EQ(add.source, prompt.source_text());
    EXPECT_EQ(Type::File, prompt.add().type);
    EXPECT_TRUE(prompt.add().trash_source);
    EXPECT_TRUE(prompt.can_trash_source());
    EXPECT_TRUE(prompt.can_accept());
}

TEST_F(AppAddPromptTest, anythingElseOpensInATextFieldThatNamesIt)
{
    auto const magnet = AddPrompt{ session_, AddData{ MagnetLink } };
    EXPECT_EQ(SourceField::Text, magnet.source_field());
    EXPECT_EQ("Example"sv, magnet.source_text());
    EXPECT_FALSE(magnet.can_trash_source());
    EXPECT_TRUE(magnet.can_accept());

    auto const nothing = AddPrompt{ session_, AddData{} };
    EXPECT_EQ(SourceField::Text, nothing.source_field());
    EXPECT_TRUE(std::empty(nothing.source_text()));
    EXPECT_FALSE(nothing.can_accept());
}

TEST_F(AppAddPromptTest, namingAnotherFileReadiesIt)
{
    auto prompt = AddPrompt{ session_, AddData{ copy_asset(Arch) } };
    auto const watcher = Watcher{ prompt };

    auto const other = copy_asset(Debian);
    prompt.set_source(other);

    EXPECT_EQ(std::vector{ Type::File }, watcher.types);
    EXPECT_EQ(other, prompt.add().source);
    EXPECT_EQ(other, prompt.source_text());
    EXPECT_FALSE(std::empty(prompt.add().files()));
}

// re-readying it would reset the user's file choices
TEST_F(AppAddPromptTest, namingTheSameSourceAgainChangesNothing)
{
    auto const source = copy_asset(Arch);
    auto prompt = AddPrompt{ session_, AddData{ source } };
    auto const watcher = Watcher{ prompt };

    prompt.set_source(source);
    prompt.set_source(fmt::format(" {:s}\n", source));
    prompt.set_source(fmt::format("{:s}/./{:s}", sandbox_dir(), Arch));

    EXPECT_TRUE(std::empty(watcher.types));
}

// a field the user leaves alone has the name as the link spells it
TEST_F(AppAddPromptTest, aNameMayStartOrEndWithSpaces)
{
    auto prompt = AddPrompt{ session_, AddData{ fmt::format("{:s}%20", MagnetLink) } };
    auto const watcher = Watcher{ prompt };
    EXPECT_EQ("Example "sv, prompt.source_text());

    prompt.set_source("Example "sv);

    EXPECT_TRUE(std::empty(watcher.types));
    EXPECT_EQ(Type::Magnet, prompt.add().type);
}

TEST_F(AppAddPromptTest, aListedTorrentIsDroppedAndReported)
{
    add_and_list(Arch);

    auto prompt = AddPrompt{ session_, AddData{} };
    auto const watcher = Watcher{ prompt };
    prompt.set_source(copy_asset(Arch, "again.torrent"sv));

    EXPECT_EQ(std::vector{ Type::None }, watcher.types);
    EXPECT_TRUE(std::empty(prompt.source_text()));
    EXPECT_FALSE(prompt.can_accept());
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    EXPECT_EQ(1U, std::size(reports_.front().duplicates));
}

TEST_F(AppAddPromptTest, textThatNamesNothingIsDroppedAndReported)
{
    static auto constexpr Ed2kLink = "magnet:?xt=urn:ed2k:31d6cfe0d16ae931b73c59d7e0c089c0"sv;

    auto prompt = AddPrompt{ session_, AddData{ MagnetLink } };
    auto const watcher = Watcher{ prompt };

    prompt.set_source("not a torrent"sv);
    prompt.set_source(Ed2kLink);

    EXPECT_EQ((std::vector{ Type::None, Type::None }), watcher.types);
    EXPECT_TRUE(std::empty(prompt.source_text()));
    EXPECT_FALSE(prompt.can_accept());

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    auto const& failed = reports_.front().failed;
    ASSERT_EQ(2U, std::size(failed));
    EXPECT_EQ(Ed2kLink, failed[0].name);
    EXPECT_EQ(RequestError{ .kind = RequestError::Kind::NotBitTorrent }, failed[0].error);
    EXPECT_EQ("not a torrent"sv, failed[1].name);
    EXPECT_EQ(RequestError{ .kind = RequestError::Kind::NotATorrent }, failed[1].error);
}

TEST_F(AppAddPromptTest, aClearedSourceLeavesNothingToAccept)
{
    auto prompt = AddPrompt{ session_, AddData{ MagnetLink } };
    auto const watcher = Watcher{ prompt };

    prompt.set_source(""sv);
    EXPECT_EQ(std::vector{ Type::None }, watcher.types);
    EXPECT_FALSE(prompt.can_accept());
    EXPECT_FALSE(prompt.accept({}, false));

    loop_.drain();
    EXPECT_TRUE(std::empty(reports_));
    EXPECT_TRUE(std::empty(session_.torrents()));
}

// e.g. a dialog accepted by a mnemonic while its text field has focus
TEST_F(AppAddPromptTest, acceptNamesTypedTextFirst)
{
    auto prompt = AddPrompt{ session_, AddData{} };

    prompt.edit_source(" \t"sv);
    EXPECT_FALSE(prompt.can_accept());

    prompt.edit_source(copy_asset(Arch));
    EXPECT_TRUE(prompt.can_accept());
    EXPECT_TRUE(prompt.accept({}, false));
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));
}

// A download link may work only once.
TEST_F(AppAddPromptTest, acceptLeavesATypedUrlToTheSession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get(asset_contents(Arch));

    auto prompt = AddPrompt{ session_, AddData{} };
    prompt.edit_source(fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port()));
    EXPECT_TRUE(prompt.accept({}, false));
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));
    EXPECT_EQ(1U, std::size(server.request_bodies()));
}

// e.g. the user leaves the field to copy the rest of a link, or to cancel
TEST_F(AppAddPromptTest, typedTextThatCantBeAddedWaitsForAccept)
{
    add_and_list(Arch);

    for (auto const& text : { "magnet:?xt=urn:btih:0123"s, sandbox_dir(), copy_asset(Arch, "again.torrent"sv) }) {
        auto prompt = AddPrompt{ session_, AddData{} };
        auto const watcher = Watcher{ prompt };

        prompt.edit_source(text);
        prompt.set_source(text);
        loop_.drain();
        EXPECT_TRUE(std::empty(watcher.types)) << text;
        EXPECT_TRUE(std::empty(reports_)) << text;
        EXPECT_FALSE(prompt.should_clear_source_field()) << text;
        EXPECT_TRUE(prompt.can_accept()) << text;

        EXPECT_FALSE(prompt.accept({}, false)) << text;
        EXPECT_TRUE(prompt.should_clear_source_field()) << text;
        ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); })) << text;
        reports_.clear();
    }
}

TEST_F(AppAddPromptTest, typingOverASourceAndClearingItLeavesNothingToAccept)
{
    auto prompt = AddPrompt{ session_, AddData{ MagnetLink } };

    prompt.edit_source(""sv);
    EXPECT_FALSE(prompt.can_accept());
    EXPECT_FALSE(prompt.accept({}, false));
    EXPECT_EQ(Type::None, prompt.add().type);
}

TEST_F(AppAddPromptTest, aUrlShowsAtOnceAndAgainOnceFetched)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get(asset_contents(Arch));
    auto const url = fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());

    auto prompt = AddPrompt{ session_, AddData{} };
    auto const watcher = Watcher{ prompt };
    prompt.set_source(url);

    EXPECT_EQ(std::vector{ Type::Url }, watcher.types);
    EXPECT_TRUE(prompt.can_accept());

    ASSERT_TRUE(loop_.pump_until([&watcher] { return std::size(watcher.types) == 2U; }));
    EXPECT_EQ(Type::Metainfo, watcher.types.back());
    EXPECT_EQ(url, prompt.source_text());
    EXPECT_FALSE(std::empty(prompt.add().files()));
}

TEST_F(AppAddPromptTest, aDroppedSourceClearsTheFieldUnlessTheUserIsTyping)
{
    add_and_list(Arch);

    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get(asset_contents(Arch));
    auto const url = fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());

    for (auto const typing : { false, true }) {
        auto prompt = AddPrompt{ session_, AddData{} };
        auto const watcher = Watcher{ prompt };
        prompt.set_source(url);
        EXPECT_FALSE(prompt.should_clear_source_field());

        if (typing) {
            prompt.edit_source("magnet:"sv);
        }

        ASSERT_TRUE(loop_.pump_until([&watcher] { return std::size(watcher.types) == 2U; }));
        EXPECT_EQ(Type::None, watcher.types.back());
        EXPECT_EQ(!typing, prompt.should_clear_source_field());
        EXPECT_EQ(typing, prompt.can_accept());
    }
}

TEST_F(AppAddPromptTest, acceptSendsTheAddWithTheUsersChoices)
{
    auto const source = copy_asset(Arch);
    auto prompt = AddPrompt{ session_, AddData{ source } };

    auto options = AddOptions{};
    options.download_dir = fmt::format("{:s}/dl", sandbox_dir());
    EXPECT_TRUE(prompt.accept(options, true));
    EXPECT_FALSE(prompt.can_accept());

    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));
    EXPECT_EQ(options.download_dir, session_.torrents()[0].download_dir());
    EXPECT_TRUE(loop_.pump_until([&source] { return !tr_sys_path_exists(source); }));
}

TEST_F(AppAddPromptTest, filesShowTheSourcesFilesAndTheAddTakesTheirChoices)
{
    auto prompt = AddPrompt{ session_, AddData{ copy_asset(Arch) } };
    EXPECT_EQ(1U, std::size(prompt.files().files()));

    prompt.set_source(copy_asset(Alice));
    auto& files = prompt.files();
    auto const n_files = std::size(files.files());
    ASSERT_LT(1U, n_files);

    // the user wants only the first file
    auto const& tree = files.tree();
    auto row = FileTree::Root;
    for (auto id = FileTree::Id{ FileTree::Root + 1U }; id < tree.size(); ++id) {
        if (tree.node(id).file == 0U) {
            row = id;
        }
    }
    ASSERT_NE(FileTree::Root, row);
    files.want_only(std::vector{ row });

    EXPECT_TRUE(prompt.accept({}, false));
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));

    auto const id = session_.torrents()[0].id();
    session_.refresh_torrents({ id }, TorrentKeySet::DetailAll);
    ASSERT_TRUE(loop_.pump_until([this, n_files] { return std::size(session_.torrents()[0].files()) == n_files; }));
    auto const& added = session_.torrents()[0].files();
    for (size_t i = 0; i < n_files; ++i) {
        EXPECT_EQ(i == 0U, added[i].wanted) << i;
    }
}

TEST_F(AppAddPromptTest, anEndedPromptIgnoresItsUser)
{
    auto prompt = AddPrompt{ session_, AddData{ MagnetLink } };
    auto const watcher = Watcher{ prompt };

    prompt.end();
    prompt.edit_source(copy_asset(Arch));
    prompt.set_source(copy_asset(Debian));

    EXPECT_TRUE(std::empty(watcher.types));
    EXPECT_FALSE(prompt.can_accept());
    EXPECT_FALSE(prompt.accept({}, false));
    loop_.drain();
    EXPECT_TRUE(std::empty(session_.torrents()));
}

// e.g. a user who cancels while the URL is fetched: the fetch must not report a duplicate
TEST_F(AppAddPromptTest, aFetchThatLandsAfterTheEndDoesNothing)
{
    add_and_list(Arch);

    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get(asset_contents(Arch));

    auto prompt = AddPrompt{ session_, AddData{} };
    auto const watcher = Watcher{ prompt };
    prompt.set_source(fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port()));
    prompt.end();

    ASSERT_TRUE(loop_.pump_until([&server] { return !std::empty(server.request_bodies()); }));
    loop_.drain(std::chrono::milliseconds{ 200 });
    EXPECT_EQ(std::vector{ Type::Url }, watcher.types);
    EXPECT_TRUE(std::empty(reports_));
}

TEST_F(AppAddPromptTest, aStoppedSessionEndsThePrompt)
{
    auto prompt = AddPrompt{ session_, AddData{ MagnetLink } };
    auto ends = 0;
    auto const tag = prompt.ended.connect_scoped([&ends] { ++ends; });

    session_.stop();

    EXPECT_EQ(1, ends);
    EXPECT_FALSE(prompt.can_accept());
    EXPECT_FALSE(prompt.accept({}, false));
}

} // namespace
