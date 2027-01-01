// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include <QAbstractItemModelTester>
#include <QApplication>
#include <QSignalSpy>
#include <QSortFilterProxyModel>
#include <QString>
#include <QStringList>
#include <QTest>

#include <libtransmission/values.h>

#include <libtransmission-app/app.h>
#include <libtransmission-app/file-tree-controller.h>
#include <libtransmission-app/file-tree.h>

#include "FileTreeModel.h"
#include "file-tree-fixtures.h"
#include "qt-test-fixtures.h"

#include "../libtransmission-app/torrent-get-helpers.h"

using namespace std::literals;

using tr::app::FileTree;
using tr::Values::Percent;

namespace
{

// The model of a preview's files, with Qt's own model tester checking its signals
struct Client {
    tr::app::FileTreeController files;
    FileTreeModel model{ files };
    QAbstractItemModelTester tester{ &model, QAbstractItemModelTester::FailureReportingMode::QtTest };
};

class FileTreeModelTest : public QObject
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    static void showsTheTree()
    {
        Client client;
        auto& model = client.model;
        client.files.set_preview(make_files());

        QCOMPARE(model.rowCount(), 1);
        auto const bravo = child(model, {}, QStringLiteral("bravo"));
        auto const docs = child(model, bravo, QStringLiteral("docs"));
        auto const notes = child(model, docs, QStringLiteral("notes.txt"));
        QVERIFY(notes.isValid());
        QCOMPARE(model.parent(notes), docs);
        QCOMPARE(model.rowCount(docs), 2);

        // a folder sums its wanted files
        QCOMPARE(docs.siblingAtColumn(FileTreeModel::COL_SIZE).data(FileTreeModel::SortRole).toULongLong(), quint64{ 300U });
        QCOMPARE(bravo.siblingAtColumn(FileTreeModel::COL_WANTED).data().toInt(), static_cast<int>(Qt::Checked));
    }

    static void editsChangeRowsInPlace()
    {
        Client client;
        auto& model = client.model;
        client.files.set_preview(make_files());

        auto const bravo = QPersistentModelIndex{ child(model, {}, QStringLiteral("bravo")) };
        auto const docs = QPersistentModelIndex{ child(model, bravo, QStringLiteral("docs")) };
        auto const reset = QSignalSpy{ &model, &QAbstractItemModel::modelReset };
        auto const changed = QSignalSpy{ &model, &QAbstractItemModel::dataChanged };

        auto const rows = std::vector{ FileTreeModel::idOf(docs) };
        client.files.set_wanted(rows, false);
        QCOMPARE(reset.count(), 0);
        QCOMPARE(changed.count(), 3); // bravo, docs, and the two files below docs as one span
        QVERIFY(docs.isValid());
        auto const bravo_wanted = QModelIndex{ bravo }.siblingAtColumn(FileTreeModel::COL_WANTED);
        QCOMPARE(bravo_wanted.data().toInt(), static_cast<int>(Qt::PartiallyChecked));

        // a new preview replaces every row
        auto files = make_files();
        files.push_back(make_torrent_file("bravo/extra.txt"sv, 1U));
        client.files.set_preview(files);
        QCOMPARE(reset.count(), 1);
        QVERIFY(!docs.isValid());
        QCOMPARE(model.rowCount(child(model, {}, QStringLiteral("bravo"))), 3);
    }

    static void aFolderWithNoWantedFilesShowsNoProgress()
    {
        Client client;
        auto& model = client.model;
        auto files = make_files();
        files[0].wanted = false;
        files[1].wanted = false;
        client.files.set_preview(files);

        auto const bravo = child(model, {}, QStringLiteral("bravo"));
        auto const docs = child(model, bravo, QStringLiteral("docs"));
        auto const notes = child(model, docs, QStringLiteral("notes.txt"));

        auto const docs_progress = docs.siblingAtColumn(FileTreeModel::COL_PROGRESS);
        QVERIFY(!docs_progress.data().isValid());
        QVERIFY(!docs_progress.data(FileTreeModel::ProgressRole).isValid());
        QCOMPARE(docs_progress.data(FileTreeModel::SortRole).toInt(), FileTree::progress_rank(std::nullopt));

        // an unwanted file shows its own
        auto const notes_progress = notes.siblingAtColumn(FileTreeModel::COL_PROGRESS);
        QVERIFY(notes_progress.data(FileTreeModel::ProgressRole).isValid());
        QCOMPARE(notes_progress.data(FileTreeModel::SortRole).toInt(), FileTree::progress_rank(Percent{ 50U, 200U }));
    }

    static void aModelOutlivingItsControllerIsEmpty()
    {
        auto files = std::make_unique<tr::app::FileTreeController>();
        auto model = FileTreeModel{ *files };
        auto const tester = QAbstractItemModelTester{ &model, QAbstractItemModelTester::FailureReportingMode::QtTest };
        files->set_preview(make_files());
        auto const bravo = child(model, {}, QStringLiteral("bravo"));
        QVERIFY(bravo.isValid());

        files.reset();
        QCOMPARE(model.rowCount(), 0);

        // e.g. a rename editor's commit while its dialog closes
        QVERIFY(!model.setData(bravo, QStringLiteral("charlie")));
    }

    static void aPreviewsNamesAreNotEditable()
    {
        Client client;
        auto& model = client.model;
        client.files.set_preview(make_files());

        auto const docs = child(model, child(model, {}, QStringLiteral("bravo")), QStringLiteral("docs"));
        QVERIFY(!model.flags(docs).testFlag(Qt::ItemIsEditable));
        QVERIFY(model.flags(docs.siblingAtColumn(FileTreeModel::COL_WANTED)).testFlag(Qt::ItemIsUserCheckable));
    }

    static void oneEditMovesRowsPastTheirSiblingsInASortingProxy()
    {
        Client client;
        auto files = std::vector<tr::app::TorrentFile>{
            make_torrent_file("dir/a"sv, 100U),
            make_torrent_file("dir/b"sv, 100U),
            make_torrent_file("dir/c"sv, 100U),
        };
        files[0].priority = TR_PRI_HIGH;
        client.files.set_preview(files);

        auto proxy = QSortFilterProxyModel{};
        proxy.setSortRole(FileTreeModel::SortRole);
        proxy.setSourceModel(&client.model);
        proxy.sort(FileTreeModel::COL_PRIORITY);
        auto const names = [&proxy] {
            auto const dir = proxy.index(0, 0);
            auto ret = QStringList{};
            for (int row = 0; row < proxy.rowCount(dir); ++row) {
                ret << proxy.index(row, FileTreeModel::COL_NAME, dir).data().toString();
            }
            return ret.join(QString{});
        };
        QCOMPARE(names(), QStringLiteral("bca"));

        auto const dir = child(client.model, {}, QStringLiteral("dir"));
        auto const id = [&](QString const& name) {
            return FileTreeModel::idOf(child(client.model, dir, name));
        };
        client.files.set_priority(std::vector{ id(QStringLiteral("a")), id(QStringLiteral("c")) }, TR_PRI_LOW);
        QVERIFY(names().endsWith(QStringLiteral("b")));
    }
};

} // namespace

int main(int argc, char** argv)
{
    tr::app::init();
    auto const app = QApplication{ argc, argv };
    auto test = FileTreeModelTest{};
    return QTest::qExec(&test, argc, argv);
}

#include "file-tree-model-test.moc"
