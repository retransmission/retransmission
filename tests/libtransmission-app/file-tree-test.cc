// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/types.h>
#include <libtransmission/values.h>

#include "libtransmission-app/file-tree.h"
#include "libtransmission-app/open-path.h"
#include "libtransmission-app/torrent.h"

#include "torrent-get-helpers.h"

using namespace std::literals;
using tr::app::FileTree;
using tr::app::PathKind;
using tr::app::TorrentFile;
using Id = FileTree::Id;

namespace
{

// the row named `name` below `parent`
[[nodiscard]] Id child(FileTree const& tree, Id const parent, std::string_view const name)
{
    for (auto const id : tree.node(parent).children) {
        if (tree.node(id).name == name) {
            return id;
        }
    }

    ADD_FAILURE() << "no row " << name;
    return FileTree::Root;
}

// the alternative of `tree.update()`'s result that holds a `T`, if it does
template<typename T>
[[nodiscard]] std::optional<T> update(FileTree& tree, std::span<TorrentFile const> const files, bool const hold)
{
    auto result = tree.update(files, hold);
    if (auto* const that = std::get_if<T>(&result); that != nullptr) {
        return std::move(*that);
    }

    return {};
}

} // namespace

TEST(FileTreeTest, buildsFoldersFromNames)
{
    auto const tree = FileTree{ make_files() };

    ASSERT_EQ(1U, std::size(tree.node(FileTree::Root).children));
    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);
    auto const readme = child(tree, docs, "readme.txt"sv);
    auto const notes = child(tree, docs, "notes.txt"sv);
    auto const video = child(tree, bravo, "video.bin"sv);

    EXPECT_EQ(6U, tree.size());
    EXPECT_FALSE(tree.has_row(FileTree::Root));
    EXPECT_TRUE(tree.has_row(video));
    EXPECT_FALSE(tree.has_row(6U));
    EXPECT_TRUE(tree.node(bravo).is_folder());
    EXPECT_TRUE(tree.node(docs).is_folder());
    EXPECT_EQ(0U, tree.node(readme).file);
    EXPECT_EQ(1U, tree.node(notes).file);
    EXPECT_EQ(2U, tree.node(video).file);

    // each row knows its parent and its position there
    EXPECT_EQ(docs, tree.node(notes).parent);
    EXPECT_EQ(1U, tree.node(notes).row);
    EXPECT_EQ(1U, tree.node(video).row);
    EXPECT_EQ(FileTree::Root, tree.node(bravo).parent);
}

TEST(FileTreeTest, emptyTreeHasOnlyRoot)
{
    auto const tree = FileTree{};
    EXPECT_EQ(1U, tree.size());
    EXPECT_TRUE(std::empty(tree.node(FileTree::Root).children));
    EXPECT_TRUE(std::empty(tree.files()));
}

TEST(FileTreeTest, skipsNamelessFiles)
{
    // the session can send a torrent's file sizes before their names
    auto const nameless = FileTree{ { make_torrent_file(""sv, 10U), make_torrent_file(""sv, 20U) } };
    EXPECT_EQ(1U, nameless.size());
    EXPECT_EQ(2U, std::size(nameless.files()));

    auto const mixed = FileTree{ { make_torrent_file(""sv, 10U), make_torrent_file("one.txt"sv, 20U) } };
    ASSERT_EQ(2U, mixed.size());
    EXPECT_EQ(1U, mixed.node(child(mixed, FileTree::Root, "one.txt"sv)).file);
}

TEST(FileTreeTest, keepsAFileApartFromAFolderOfTheSameName)
{
    auto const tree = FileTree{ { make_torrent_file("a"sv, 1U), make_torrent_file("a/b"sv, 2U) } };

    auto const& top = tree.node(FileTree::Root).children;
    ASSERT_EQ(2U, std::size(top));
    EXPECT_FALSE(tree.node(top[0]).is_folder());
    EXPECT_TRUE(tree.node(top[1]).is_folder());
    EXPECT_EQ("a/b"sv, tree.path(tree.node(top[1]).children.front()));
}

TEST(FileTreeTest, foldersSumTheirWantedFiles)
{
    auto files = make_files();
    files[1].wanted = false;
    auto const tree = FileTree{ std::move(files) };

    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);
    auto const notes = child(tree, docs, "notes.txt"sv);

    // an unwanted file still shows its own size and progress
    EXPECT_EQ(200U, tree.node(notes).size);
    EXPECT_EQ(50U, tree.node(notes).have);
    EXPECT_EQ(std::optional{ false }, tree.node(notes).wanted);

    // its folders leave it out
    EXPECT_EQ(100U, tree.node(docs).size);
    EXPECT_EQ(100U, tree.node(docs).have);
    ASSERT_TRUE(tree.node(docs).progress());
    EXPECT_TRUE(tree.node(docs).progress()->is_complete());
    EXPECT_EQ(1100U, tree.node(bravo).size);
    EXPECT_EQ(100U, tree.node(bravo).have);
}

TEST(FileTreeTest, aFolderWithNoWantedFilesHasNoProgress)
{
    auto files = make_files();
    files[0].wanted = false;
    files[1].wanted = false;
    files.push_back(make_torrent_file("bravo/empty/a.txt"sv, 0U));
    auto tree = FileTree{ std::move(files) };

    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);
    auto const notes = child(tree, docs, "notes.txt"sv);
    auto const empty = child(tree, bravo, "empty"sv);

    EXPECT_EQ(std::nullopt, tree.node(docs).progress());

    // an unwanted file keeps its own
    EXPECT_EQ((tr::Values::Percent{ 50U, 200U }), tree.node(notes).progress());

    // a folder with some wanted files counts those
    EXPECT_EQ((tr::Values::Percent{ 0U, 1000U }), tree.node(bravo).progress());

    // a folder of wanted empty files is complete
    ASSERT_TRUE(tree.node(empty).progress());
    EXPECT_TRUE(tree.node(empty).progress()->is_complete());

    // the user's edits count
    std::ignore = tree.set_wanted(std::vector<tr_file_index_t>{ 3U }, false);
    EXPECT_EQ(std::nullopt, tree.node(empty).progress());
    std::ignore = tree.set_wanted(std::vector<tr_file_index_t>{ 1U }, true);
    EXPECT_EQ((tr::Values::Percent{ 50U, 200U }), tree.node(docs).progress());
}

TEST(FileTreeTest, foldersShowMixedChoices)
{
    auto files = make_files();
    files[0].priority = TR_PRI_HIGH;
    files[1].priority = TR_PRI_HIGH;
    files[2].wanted = false;
    auto const tree = FileTree{ std::move(files) };

    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);

    EXPECT_EQ(std::optional{ true }, tree.node(docs).wanted);
    EXPECT_EQ(std::optional{ TR_PRI_HIGH }, tree.node(docs).priority);
    EXPECT_EQ(std::nullopt, tree.node(bravo).wanted);
    EXPECT_EQ(std::nullopt, tree.node(bravo).priority);

    // any rows, as a folder of them
    auto const video = child(tree, bravo, "video.bin"sv);
    EXPECT_EQ(std::optional{ true }, tree.wanted_of(std::vector{ docs }));
    EXPECT_EQ(std::optional{ false }, tree.wanted_of(std::vector{ video }));
    EXPECT_EQ(std::nullopt, tree.wanted_of(std::vector{ docs, video }));
    EXPECT_EQ(std::nullopt, tree.wanted_of({}));
}

TEST(FileTreeTest, pathJoinsTheNamesFromTheTop)
{
    auto const tree = FileTree{ make_files() };
    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);

    EXPECT_EQ("bravo"sv, tree.path(bravo));
    EXPECT_EQ("bravo/docs"sv, tree.path(docs));
    EXPECT_EQ("bravo/docs/notes.txt"sv, tree.path(child(tree, docs, "notes.txt"sv)));
    EXPECT_EQ(""sv, tree.path(FileTree::Root));
}

TEST(FileTreeTest, pathKindFollowsCompletion)
{
    auto const tree = FileTree{ make_files() };
    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);

    EXPECT_EQ(PathKind::Folder, tree.path_kind(docs));
    EXPECT_EQ(PathKind::CompleteFile, tree.path_kind(child(tree, docs, "readme.txt"sv)));
    EXPECT_EQ(PathKind::File, tree.path_kind(child(tree, docs, "notes.txt"sv)));
}

TEST(FileTreeTest, filesUnderListsEachFileOnce)
{
    auto const tree = FileTree{ make_files() };
    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);
    auto const notes = child(tree, docs, "notes.txt"sv);

    auto const expected_docs = std::vector<tr_file_index_t>{ 0U, 1U };
    EXPECT_EQ(expected_docs, tree.files_under(std::vector{ docs }));
    EXPECT_EQ(expected_docs, tree.files_under(std::vector{ notes, docs }));

    auto const expected_all = std::vector<tr_file_index_t>{ 0U, 1U, 2U };
    EXPECT_EQ(expected_all, tree.files_under(std::vector{ FileTree::Root }));
    EXPECT_TRUE(std::empty(tree.files_under({})));
}

TEST(FileTreeTest, updateReportsTheRowsThatChanged)
{
    auto tree = FileTree{ make_files() };
    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);
    auto const notes = child(tree, docs, "notes.txt"sv);

    auto files = make_files();
    auto changes = update<FileTree::Changes>(tree, files, false);
    ASSERT_TRUE(changes);
    EXPECT_TRUE(std::empty(*changes));

    files[1].have = 150U;
    changes = update<FileTree::Changes>(tree, files, false);
    ASSERT_TRUE(changes);
    EXPECT_TRUE(std::empty(changes->names));
    EXPECT_EQ((std::vector{ bravo, docs, notes }), changes->values);
    EXPECT_EQ(150U, tree.node(notes).have);
    EXPECT_EQ(250U, tree.node(docs).have);
}

TEST(FileTreeTest, updateRelabelsRenamedRows)
{
    auto tree = FileTree{ make_files() };
    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);
    auto const notes = child(tree, docs, "notes.txt"sv);

    // a file renamed
    auto files = make_files();
    files[1].name = "bravo/docs/zeta.txt";
    auto changes = update<FileTree::Changes>(tree, files, false);
    ASSERT_TRUE(changes);
    EXPECT_EQ(std::vector{ notes }, changes->names);
    EXPECT_TRUE(std::empty(changes->values));
    EXPECT_EQ("zeta.txt"sv, tree.node(notes).name);
    EXPECT_EQ("bravo/docs/zeta.txt"sv, tree.files()[1].name);

    // a folder renamed: each file below it has a new name
    files[0].name = "bravo/papers/readme.txt";
    files[1].name = "bravo/papers/zeta.txt";
    changes = update<FileTree::Changes>(tree, files, false);
    ASSERT_TRUE(changes);
    EXPECT_EQ(std::vector{ docs }, changes->names);
    EXPECT_EQ("bravo/papers/zeta.txt"sv, tree.path(notes));
}

TEST(FileTreeTest, updateHandsBackATreeForOtherRows)
{
    auto tree = FileTree{ make_files() };

    // the tree that `files` needs, which leaves `tree` as it was
    auto const fresh = [&tree](std::vector<TorrentFile> const& files) {
        return update<FileTree>(tree, files, false);
    };

    auto deeper = make_files();
    deeper[2].name = "bravo/media/video.bin";
    auto const deeper_tree = fresh(deeper);
    ASSERT_TRUE(deeper_tree);
    EXPECT_EQ("bravo/media/video.bin"sv, deeper_tree->files()[2].name);
    EXPECT_EQ(2U, std::size(deeper_tree->node(child(*deeper_tree, FileTree::Root, "bravo"sv)).children));

    auto split = make_files();
    split[1].name = "bravo/papers/notes.txt";
    EXPECT_TRUE(fresh(split));

    auto more = make_files();
    more.push_back(make_torrent_file("bravo/extra.txt"sv, 1U));
    auto const more_tree = fresh(more);
    ASSERT_TRUE(more_tree);
    EXPECT_EQ(4U, std::size(more_tree->files()));

    auto unnamed = make_files();
    for (auto& file : unnamed) {
        file.name.clear();
    }
    auto const unnamed_tree = fresh(unnamed);
    ASSERT_TRUE(unnamed_tree);
    EXPECT_EQ(1U, unnamed_tree->size());

    // nothing changed
    auto const expected = make_files();
    EXPECT_TRUE(std::ranges::equal(expected, tree.files(), {}, &TorrentFile::name, &TorrentFile::name));
    EXPECT_EQ(
        "bravo/docs/notes.txt"sv,
        tree.path(child(tree, child(tree, child(tree, 0U, "bravo"sv), "docs"sv), "notes.txt"sv)));
}

TEST(FileTreeTest, updateCanHoldTheUsersChoices)
{
    auto tree = FileTree{ make_files() };
    auto const video = child(tree, child(tree, FileTree::Root, "bravo"sv), "video.bin"sv);
    auto const choice = std::vector<tr_file_index_t>{ 2U };
    std::ignore = tree.set_wanted(choice, false);
    std::ignore = tree.set_priority(choice, TR_PRI_LOW);

    // a fetch sent before the edit carries the old choices
    auto files = make_files();
    files[2].have = 10U;
    ASSERT_TRUE(update<FileTree::Changes>(tree, files, true));
    EXPECT_EQ(std::optional{ false }, tree.node(video).wanted);
    EXPECT_EQ(std::optional{ TR_PRI_LOW }, tree.node(video).priority);
    EXPECT_EQ(10U, tree.node(video).have);

    ASSERT_TRUE(update<FileTree::Changes>(tree, files, false));
    EXPECT_EQ(std::optional{ true }, tree.node(video).wanted);
    EXPECT_EQ(std::optional{ TR_PRI_NORMAL }, tree.node(video).priority);
}

TEST(FileTreeTest, editsChangeTheFilesAndTheirFolders)
{
    auto tree = FileTree{ make_files() };
    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);
    auto const readme = child(tree, docs, "readme.txt"sv);
    auto const notes = child(tree, docs, "notes.txt"sv);

    auto const docs_files = tree.files_under(std::vector{ docs });
    auto edit = tree.set_wanted(docs_files, false);
    EXPECT_EQ(docs_files, edit.files);
    EXPECT_EQ((std::vector{ bravo, docs, readme, notes }), edit.rows);
    EXPECT_FALSE(tree.files()[0].wanted);
    EXPECT_FALSE(tree.files()[1].wanted);
    EXPECT_EQ(std::optional{ false }, tree.node(docs).wanted);
    EXPECT_EQ(std::nullopt, tree.node(bravo).wanted);
    EXPECT_EQ(1000U, tree.node(bravo).size);

    edit = tree.set_priority(std::vector<tr_file_index_t>{ 1U }, TR_PRI_HIGH);
    EXPECT_EQ((std::vector<tr_file_index_t>{ 1U }), edit.files);
    EXPECT_EQ((std::vector{ bravo, docs, notes }), edit.rows);
    EXPECT_EQ(TR_PRI_HIGH, tree.files()[1].priority);
    EXPECT_EQ(std::nullopt, tree.node(docs).priority);

    // only the files that take the new value
    edit = tree.set_wanted(std::vector<tr_file_index_t>{ 0U, 1U, 2U }, false);
    EXPECT_EQ((std::vector<tr_file_index_t>{ 2U }), edit.files);

    // nothing to change, or a file the torrent doesn't have
    edit = tree.set_priority(std::vector<tr_file_index_t>{ 1U, 99U }, TR_PRI_HIGH);
    EXPECT_TRUE(std::empty(edit.files));
    EXPECT_TRUE(std::empty(edit.rows));
}

TEST(FileTreeTest, aClickOnASelectedRowEditsTheSelection)
{
    auto files = make_files();
    files[2].wanted = false;
    files[2].priority = TR_PRI_HIGH;
    auto const tree = FileTree{ std::move(files) };

    auto const bravo = child(tree, FileTree::Root, "bravo"sv);
    auto const docs = child(tree, bravo, "docs"sv);
    auto const readme = child(tree, docs, "readme.txt"sv);
    auto const video = child(tree, bravo, "video.bin"sv);
    auto const selection = std::vector{ readme, video };

    // the clicked row's next value, for every selected row
    auto const click = tree.click(readme, selection);
    EXPECT_EQ((std::vector<tr_file_index_t>{ 0U, 2U }), click.files);
    EXPECT_FALSE(click.wanted);
    EXPECT_EQ(TR_PRI_HIGH, click.priority);
    EXPECT_EQ(TR_PRI_LOW, tree.click(video, selection).priority);

    // a selected folder takes its files along
    auto const folder = tree.click(docs, std::vector{ docs, video });
    EXPECT_EQ((std::vector<tr_file_index_t>{ 0U, 1U, 2U }), folder.files);
    EXPECT_FALSE(folder.wanted);

    // a row outside the selection edits only itself
    auto const outside = tree.click(video, std::vector{ readme });
    EXPECT_EQ((std::vector<tr_file_index_t>{ 2U }), outside.files);
    EXPECT_TRUE(outside.wanted);

    // a mixed folder becomes wanted, at normal priority
    auto const mixed = tree.click(bravo, std::vector{ bravo });
    EXPECT_TRUE(mixed.wanted);
    EXPECT_EQ(TR_PRI_NORMAL, mixed.priority);

    // no row, no files
    EXPECT_TRUE(std::empty(tree.click(FileTree::Root, std::vector{ FileTree::Root }).files));
    EXPECT_TRUE(std::empty(tree.click(99U, std::vector<Id>{ 99U }).files));
}

TEST(FileTreeTest, togglesAndCycles)
{
    EXPECT_FALSE(FileTree::toggled_wanted(true));
    EXPECT_TRUE(FileTree::toggled_wanted(false));
    EXPECT_TRUE(FileTree::toggled_wanted(std::nullopt));

    EXPECT_EQ(TR_PRI_HIGH, FileTree::next_priority(TR_PRI_NORMAL));
    EXPECT_EQ(TR_PRI_LOW, FileTree::next_priority(TR_PRI_HIGH));
    EXPECT_EQ(TR_PRI_NORMAL, FileTree::next_priority(TR_PRI_LOW));
    EXPECT_EQ(TR_PRI_NORMAL, FileTree::next_priority(std::nullopt));
}

TEST(FileTreeTest, ranksSortMixedRows)
{
    EXPECT_LT(FileTree::wanted_rank(false), FileTree::wanted_rank(std::nullopt));
    EXPECT_LT(FileTree::wanted_rank(std::nullopt), FileTree::wanted_rank(true));

    EXPECT_LT(FileTree::priority_rank(TR_PRI_LOW), FileTree::priority_rank(TR_PRI_NORMAL));
    EXPECT_LT(FileTree::priority_rank(TR_PRI_NORMAL), FileTree::priority_rank(TR_PRI_HIGH));
    EXPECT_LT(FileTree::priority_rank(TR_PRI_HIGH), FileTree::priority_rank(std::nullopt));

    using tr::Values::Percent;
    EXPECT_LT(FileTree::progress_rank(std::nullopt), FileTree::progress_rank(Percent{ 0U, 10U }));
    EXPECT_EQ(0, FileTree::progress_rank(Percent{ 0U, 10U }));
    EXPECT_EQ(5'000, FileTree::progress_rank(Percent{ 1U, 2U }));
    EXPECT_EQ(9'999, FileTree::progress_rank(Percent{ 99'999U, 100'000U }));
    EXPECT_EQ(10'000, FileTree::progress_rank(Percent{ 10U, 10U }));
}
