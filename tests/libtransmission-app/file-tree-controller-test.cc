// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cstddef> // size_t
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>
#include <libtransmission/transmission.h>
#include <libtransmission/types.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/file-tree-controller.h"
#include "libtransmission-app/file-tree.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-details.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

#include "mock-rpc-session-test.h"
#include "test-fixtures.h"
#include "torrent-get-helpers.h"

namespace
{

using namespace std::literals;
using tr::app::DetailsPart;
using tr::app::FileTree;
using tr::app::FileTreeController;
using tr::app::Session;
using tr::app::TorrentDetails;
using tr::app::TorrentFile;
using tr::app::TorrentList;
using Ids = TorrentList::Ids;

// the row named `name` below `parent`
[[nodiscard]] FileTree::Id child(FileTree const& tree, FileTree::Id const parent, std::string_view const name)
{
    for (auto const id : tree.node(parent).children) {
        if (tree.node(id).name == name) {
            return id;
        }
    }

    ADD_FAILURE() << "no row " << name;
    return FileTree::Root;
}

// what a controller's signals fired, in order
struct Fired {
    explicit Fired(FileTreeController& files)
        : about_to_reset{ files.about_to_reset.connect_scoped([this, &files] {
            events.emplace_back("about_to_reset");
            size_before_reset = files.tree().size();
        }) }
        , reset{ files.reset.connect_scoped([this] { events.emplace_back("reset"); }) }
        , changed{ files.changed.connect_scoped([this](FileTree::Changes const& changes) {
            events.emplace_back("changed");
            last_changes = changes;
        }) }
    {
    }

    std::vector<std::string> events;
    std::optional<size_t> size_before_reset;
    FileTree::Changes last_changes;

    sigslot::scoped_connection about_to_reset;
    sigslot::scoped_connection reset;
    sigslot::scoped_connection changed;
};

class AppFileTreeControllerTest : public MockRpcSessionTest
{
protected:
    void SetUp() override
    {
        connect();
    }

    // applies `rows`, as a fetch for some torrents would
    void update_list(tr_variant::Vector rows)
    {
        session_.torrents().update(make_args(std::move(rows)), TorrentList::Coverage::Partial);
    }

    // torrent 1, named, with two files
    void list_alpha()
    {
        update_list(make_list(make_row(
            1,
            kv(TR_KEY_name, "alpha"sv),
            kv(TR_KEY_files, make_list(make_file_row("alpha/one"sv, 10), make_file_row("alpha/two"sv, 20))))));
    }
};

TEST_F(AppFileTreeControllerTest, followsTheOneShownTorrent)
{
    update_list(make_list(
        make_row(1, kv(TR_KEY_files, make_list(make_file_row("alpha/one"sv, 1), make_file_row("alpha/two"sv, 2)))),
        make_row(2, kv(TR_KEY_files, make_list(make_file_row("bravo/one"sv, 3), make_file_row("bravo/two"sv, 4))))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    auto& files = details.files();
    auto fired = Fired{ files };
    EXPECT_EQ(1U, files.tree().size());

    details.set_ids({ 1 });
    EXPECT_EQ((std::vector<std::string>{ "about_to_reset", "reset" }), fired.events);
    EXPECT_EQ(std::optional<size_t>{ 1U }, fired.size_before_reset) << "the old tree, until the reset";
    EXPECT_EQ("alpha/two"sv, files.tree().path(child(files.tree(), child(files.tree(), FileTree::Root, "alpha"sv), "two"sv)));

    // Another torrent's files with the same layout need a new tree too: its rows are not these
    details.set_ids({ 2 });
    EXPECT_EQ((std::vector<std::string>{ "about_to_reset", "reset", "about_to_reset", "reset" }), fired.events);
    EXPECT_EQ("bravo/one"sv, files.files()[0].name);
    EXPECT_EQ(3U, files.files()[0].size);

    // none while several are shown
    details.set_ids({ 1, 2 });
    EXPECT_EQ(6U, std::size(fired.events));
    EXPECT_EQ(1U, files.tree().size());
    EXPECT_TRUE(std::empty(files.files()));
}

// Rebuilding the rows of many files is slow, so a hidden view waits.
TEST_F(AppFileTreeControllerTest, followsOnlyWhileItsPartIsShown)
{
    update_list(make_list(make_row(1, kv(TR_KEY_files, make_list(make_file_row("alpha"sv, 10))))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    auto& files = details.files();
    details.set_ids({ 1 });
    EXPECT_TRUE(std::empty(files.files()));

    details.show_part(DetailsPart::Files);
    ASSERT_EQ(1U, std::size(files.files()));

    details.show_part(DetailsPart::Info);
    update_list(make_list(make_row(1, kv(TR_KEY_files, make_list(make_file_row("alpha"sv, 10, 5))))));
    EXPECT_EQ(0U, files.files()[0].have);
    details.show_part(DetailsPart::Files);
    EXPECT_EQ(5U, files.files()[0].have);
}

// the next session numbers its torrents anew, so a stop shows no files
TEST_F(AppFileTreeControllerTest, aSessionStopShowsNoFiles)
{
    update_list(make_list(
        make_row(1, kv(TR_KEY_files, make_list(make_file_row("alpha/one"sv, 10), make_file_row("alpha/two"sv, 20))))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    details.set_ids({ 1 });
    auto& files = details.files();
    ASSERT_EQ(2U, std::size(files.files()));

    session_.stop();
    EXPECT_TRUE(loop_.pump_until([&files] { return std::empty(files.files()); }));
}

TEST_F(AppFileTreeControllerTest, aFetchChangesTheRowsInPlace)
{
    update_list(make_list(
        make_row(1, kv(TR_KEY_files, make_list(make_file_row("alpha/one"sv, 10), make_file_row("alpha/two"sv, 20))))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    details.set_ids({ 1 });
    auto& files = details.files();
    auto const& tree = files.tree();
    auto const alpha = child(tree, FileTree::Root, "alpha"sv);
    auto const two = child(tree, alpha, "two"sv);
    auto fired = Fired{ files };

    update_list(make_list(
        make_row(1, kv(TR_KEY_files, make_list(make_file_row("alpha/one"sv, 10), make_file_row("alpha/zwei"sv, 20, 5))))));
    EXPECT_EQ(std::vector<std::string>{ "changed" }, fired.events);
    EXPECT_EQ(std::vector{ two }, fired.last_changes.names);
    EXPECT_EQ((std::vector{ alpha, two }), fired.last_changes.values);
    EXPECT_EQ("zwei"sv, tree.node(two).name);
    EXPECT_EQ(5U, tree.node(alpha).have);

    // a poll fetches; it changes nothing until the fetch lands
    ASSERT_EQ(1U, std::size(timer_maker_.timers()));
    timer_maker_.timers().front()->fire();
    EXPECT_EQ(1U, std::size(fired.events));
}

TEST_F(AppFileTreeControllerTest, aFetchThatNeedsOtherRowsBuildsANewTree)
{
    // a magnet link: no files until its metadata arrives
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    details.set_ids({ 1 });
    auto& files = details.files();
    EXPECT_EQ(1U, files.tree().size());
    auto fired = Fired{ files };

    update_list(make_list(
        make_row(1, kv(TR_KEY_files, make_list(make_file_row("alpha/one"sv, 10), make_file_row("alpha/two"sv, 20))))));
    EXPECT_EQ((std::vector<std::string>{ "about_to_reset", "reset" }), fired.events);
    EXPECT_EQ(4U, files.tree().size());
}

TEST_F(AppFileTreeControllerTest, editsGoToTheSessionAndHoldUntilItAnswers)
{
    list_alpha();

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    auto& files = details.files();
    auto const& tree = files.tree();
    auto const alpha = child(tree, FileTree::Root, "alpha"sv);
    auto const two = child(tree, alpha, "two"sv);
    auto fired = Fired{ files };

    auto sets_done = size_t{};
    auto const done_tag = session_.torrent_set_done.connect_scoped(
        [&sets_done](Session::Tag const /*set*/, Session::SetResult const& /*result*/) { ++sets_done; });

    // shown at once
    auto const selection = std::vector{ two };
    files.wanted_click(two, selection);
    EXPECT_EQ(std::vector<std::string>{ "changed" }, fired.events);
    EXPECT_EQ((std::vector{ alpha, two }), fired.last_changes.values);
    EXPECT_EQ(std::optional{ false }, tree.node(two).wanted);
    EXPECT_TRUE(details.edits_pending(DetailsPart::Files));

    // a fetch sent before the edit carries the old choice, so the row keeps the user's
    update_list(make_list(
        make_row(1, kv(TR_KEY_files, make_list(make_file_row("alpha/one"sv, 10), make_file_row("alpha/two"sv, 20, 7))))));
    EXPECT_EQ(std::optional{ false }, tree.node(two).wanted);
    EXPECT_EQ(7U, tree.node(two).have);

    // the edit, then its re-fetch
    auto const requests = take_requests(2U);
    ASSERT_EQ(2U, std::size(requests));
    EXPECT_EQ("torrent_set"sv, requests.front().method);
    EXPECT_EQ((Ids{ 1 }), requests.front().ids);
    EXPECT_EQ(
        (std::vector<tr_file_index_t>{ 1U }),
        tr::serializer::to_value<std::vector<tr_file_index_t>>(requests.front().params, TR_KEY_files_unwanted));

    // Answered, the rows show the session's files: this one's re-fetch left them as they were.
    ASSERT_TRUE(loop_.pump_until([&sets_done] { return sets_done == 1U; }));
    EXPECT_FALSE(details.edits_pending(DetailsPart::Files));
    EXPECT_EQ(std::optional{ true }, tree.node(two).wanted);
}

// Only the shown torrent's file edits hold its files' values: not an edit to the Options tab,
// nor a file edit to the torrent shown before.
TEST_F(AppFileTreeControllerTest, onlyTheShownTorrentsFileEditsHoldItsValues)
{
    update_list(make_list(
        make_row(1, kv(TR_KEY_files, make_list(make_file_row("alpha/one"sv, 10), make_file_row("alpha/two"sv, 20)))),
        make_row(2, kv(TR_KEY_files, make_list(make_file_row("bravo/one"sv, 10), make_file_row("bravo/two"sv, 20))))));

    // the session changes a file's wanted on its own
    auto const unwanted_second = [](std::string_view const first, std::string_view const second) {
        auto file = make_file_row(second, 20);
        file.try_emplace(TR_KEY_wanted, false);
        return make_list(make_file_row(first, 10), std::move(file));
    };

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    details.set_ids({ 1 });
    server_.answer_nothing(); // every edit stays pending
    auto& files = details.files();

    details.set_torrents(TR_KEY_peer_limit, 7);
    ASSERT_TRUE(details.edits_pending(DetailsPart::Options));
    EXPECT_FALSE(details.edits_pending(DetailsPart::Files));
    update_list(make_list(make_row(1, kv(TR_KEY_files, unwanted_second("alpha/one"sv, "alpha/two"sv)))));
    EXPECT_FALSE(files.files()[1].wanted);

    auto const& tree = files.tree();
    files.set_wanted(std::vector{ child(tree, child(tree, FileTree::Root, "alpha"sv), "one"sv) }, false);
    EXPECT_TRUE(details.edits_pending(DetailsPart::Files));

    details.set_ids({ 2 });
    EXPECT_FALSE(details.edits_pending(DetailsPart::Files));
    update_list(make_list(make_row(2, kv(TR_KEY_files, unwanted_second("bravo/one"sv, "bravo/two"sv)))));
    EXPECT_EQ("bravo/two"sv, files.files()[1].name);
    EXPECT_FALSE(files.files()[1].wanted);
}

TEST_F(AppFileTreeControllerTest, priorityAndMenuEditsSendTheFilesBelowTheRows)
{
    update_list(make_list(make_row(
        1,
        kv(TR_KEY_name, "alpha"sv),
        kv(TR_KEY_files,
           make_list(
               make_file_row("bravo/docs/readme.txt"sv, 1),
               make_file_row("bravo/docs/notes.txt"sv, 2),
               make_file_row("bravo/video.bin"sv, 3))))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    auto& files = details.files();
    auto const& tree = files.tree();
    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = std::vector{ child(tree, bravo, "docs"sv) };
    auto const video = std::vector{ child(tree, bravo, "video.bin"sv) };

    files.priority_click(docs.front(), docs);
    files.set_priority(docs, TR_PRI_LOW);
    files.want_only(docs);

    // flipping both wanted and unwanted files fires `changed` once
    auto n_changed = 0;
    auto const tag = files.changed.connect_scoped([&n_changed](FileTree::Changes const&) { ++n_changed; });
    files.want_only(video);
    EXPECT_EQ(1, n_changed);

    // Each edit, then one re-fetch. The edits go out side by side, so they may arrive in any order.
    static auto constexpr WantVideo = R"({"files_wanted":[2],"ids":[1]})"sv;
    static auto constexpr UnwantDocs = R"({"files_unwanted":[0,1],"ids":[1]})"sv;
    auto sent = std::vector<std::string>{};
    for (auto& req : take_requests(6U)) {
        if (req.method == "torrent_set"sv) {
            sent.push_back(tr_variant_serde::json().compact().to_string(tr_variant{ std::move(req.params) }));
        }
    }
    auto const expected = std::multiset<std::string>{
        R"({"ids":[1],"priority_high":[0,1]})",
        R"({"ids":[1],"priority_low":[0,1]})",
        R"({"files_unwanted":[2],"ids":[1]})", // the docs were wanted already
        std::string{ WantVideo },
        std::string{ UnwantDocs },
    };
    EXPECT_EQ(expected, std::multiset<std::string>(std::begin(sent), std::end(sent)));

    // these two take turns, so that the torrent never wants nothing
    EXPECT_LT(std::ranges::find(sent, WantVideo), std::ranges::find(sent, UnwantDocs));
}

// a session that refuses the wanted files is not asked to drop the others
TEST_F(AppFileTreeControllerTest, wantOnlyStopsAtARefusal)
{
    auto const file = [](std::string_view const name, bool const wanted) {
        auto row = make_file_row(name, 1);
        row.try_emplace(TR_KEY_wanted, wanted);
        return row;
    };
    update_list(make_list(
        make_row(1, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_files, make_list(file("alpha"sv, true), file("bravo"sv, false))))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    auto& files = details.files();
    ASSERT_FALSE(files.files()[1].wanted);

    server_.set_body_override(R"({"jsonrpc":"2.0","id":1,"error":{"code":-32602,"message":"nope"}})");
    files.want_only(std::vector{ child(files.tree(), FileTree::Root, "bravo"sv) });
    EXPECT_TRUE(details.edits_pending(DetailsPart::Files));
    ASSERT_TRUE(loop_.pump_until([&details] { return !details.edits_pending(DetailsPart::Files); }));

    auto const requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_TRUE(requests.front().params.contains(TR_KEY_files_wanted));
    EXPECT_FALSE(requests.front().params.contains(TR_KEY_files_unwanted));
    EXPECT_TRUE(no_requests());

    // the rows show what the session still has
    EXPECT_TRUE(files.files()[0].wanted);
    EXPECT_FALSE(files.files()[1].wanted);
}

TEST_F(AppFileTreeControllerTest, renameSendsTheRowsPath)
{
    list_alpha();

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    auto& files = details.files();
    EXPECT_TRUE(files.can_rename());

    // the rename, then its re-fetch
    files.rename(child(files.tree(), FileTree::Root, "alpha"sv), "omega");
    auto const requests = take_requests(2U);
    ASSERT_EQ(2U, std::size(requests));
    EXPECT_EQ("torrent_rename_path"sv, requests.front().method);
    EXPECT_EQ((Ids{ 1 }), requests.front().ids);
    EXPECT_EQ(std::optional{ "alpha"s }, tr::serializer::to_value<std::string>(requests.front().params, TR_KEY_path));
    EXPECT_EQ(std::optional{ "omega"s }, tr::serializer::to_value<std::string>(requests.front().params, TR_KEY_name));

    // nothing for a row the tree doesn't show
    files.rename(FileTree::Root, "x");
    files.rename(99U, "x");
    EXPECT_TRUE(no_requests());
}

// a view can outlive its controller, and lets go of it then
TEST(AppFileTreeControllerPreviewTest, destroyedFiresFromTheDestructor)
{
    auto files = std::make_unique<FileTreeController>();
    auto fired = 0;
    auto const tag = files->destroyed.connect_scoped([&fired] { ++fired; });

    files.reset();
    EXPECT_EQ(1, fired);
}

TEST(AppFileTreeControllerPreviewTest, keepsTheUsersEditsForTheAdd)
{
    auto files = FileTreeController{};
    auto fired = Fired{ files };
    EXPECT_FALSE(files.can_rename());
    EXPECT_FALSE(files.shows_progress());

    files.set_preview(make_files());
    EXPECT_EQ((std::vector<std::string>{ "about_to_reset", "reset" }), fired.events);
    EXPECT_FALSE(files.can_open());

    auto const& tree = files.tree();
    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = std::vector{ child(tree, bravo, "docs"sv) };
    auto const video = child(tree, bravo, "video.bin"sv);
    EXPECT_EQ(std::nullopt, files.open_path(video));

    files.want_only(docs);
    EXPECT_EQ(
        (std::vector{ true, true, false }),
        (std::vector{ files.files()[0].wanted, files.files()[1].wanted, files.files()[2].wanted }));

    files.set_priority(docs, TR_PRI_HIGH);
    EXPECT_EQ(TR_PRI_HIGH, files.files()[1].priority);
    EXPECT_EQ(TR_PRI_NORMAL, files.files()[2].priority);

    // a new preview starts over
    files.set_preview(make_files());
    EXPECT_TRUE(std::ranges::all_of(files.files(), &TorrentFile::wanted));
}

} // namespace
