// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <iterator> // std::empty()
#include <optional>
#include <string_view>
#include <vector>

#include <QAbstractItemModelTester>
#include <QApplication>
#include <QSignalSpy>
#include <QString>
#include <QTest>

#include <libtransmission/transmission.h>
#include <libtransmission/types.h>
#include <libtransmission/values.h>

#include <libtransmission-app/app.h>
#include <libtransmission-app/file-tree.h>
#include <libtransmission-app/torrent.h>

#include "FileTreeModel.h"
#include "file-tree-fixtures.h"
#include "qt-test-fixtures.h"

#include "../libtransmission-app/torrent-get-helpers.h"

using namespace std::literals;

using tr::app::FileTree;
using tr::Values::Percent;

namespace
{

// The model, with Qt's own model tester checking its signals
struct Client {
    FileTreeModel model;
    QAbstractItemModelTester tester{ &model, QAbstractItemModelTester::FailureReportingMode::QtTest };
};

class FileTreeModelTest : public QObject
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();

        registerFileTreeMetaTypes();
    }

    static void showsTheTree()
    {
        Client client;
        auto& model = client.model;
        model.update(make_files(), false);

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

    static void updatesRowsInPlace()
    {
        Client client;
        auto& model = client.model;
        model.update(make_files(), false);

        auto const docs = QPersistentModelIndex{
            child(model, child(model, {}, QStringLiteral("bravo")), QStringLiteral("docs"))
        };
        auto const reset = QSignalSpy{ &model, &QAbstractItemModel::modelReset };
        auto const changed = QSignalSpy{ &model, &QAbstractItemModel::dataChanged };

        // a rename relabels the row it names
        auto files = make_files();
        files[0].name = "bravo/papers/readme.txt";
        files[1].name = "bravo/papers/notes.txt";
        model.update(files, false);
        QCOMPARE(reset.count(), 0);
        QCOMPARE(changed.count(), 1);
        QVERIFY(docs.isValid());
        QCOMPARE(docs.data().toString(), QStringLiteral("papers"));

        // other rows need a new tree
        files.push_back(make_torrent_file("bravo/extra.txt"sv, 1U));
        model.update(files, false);
        QCOMPARE(reset.count(), 1);
        QCOMPARE(model.rowCount(child(model, {}, QStringLiteral("bravo"))), 3);
    }

    static void editsSendTheFilesBelowTheRows()
    {
        Client client;
        auto& model = client.model;
        model.update(make_files(), false);

        auto const bravo = child(model, {}, QStringLiteral("bravo"));
        auto const docs = child(model, bravo, QStringLiteral("docs"));
        auto const notes = child(model, docs, QStringLiteral("notes.txt"));
        auto wanted = QSignalSpy{ &model, &FileTreeModel::wantedChanged };
        auto priority = QSignalSpy{ &model, &FileTreeModel::priorityChanged };

        // a click on a selected row gives its next value to the whole selection
        model.clickWanted(docs, QModelIndexList{ docs, notes });
        QCOMPARE(wanted.count(), 1);
        QCOMPARE(wanted.at(0).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 0U, 1U }));
        QCOMPARE(wanted.at(0).at(1).toBool(), false);
        QCOMPARE(bravo.siblingAtColumn(FileTreeModel::COL_WANTED).data().toInt(), static_cast<int>(Qt::PartiallyChecked));

        // normal steps to high
        model.clickPriority(bravo, QModelIndexList{ bravo });
        QCOMPARE(priority.count(), 1);
        QCOMPARE(priority.at(0).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 0U, 1U, 2U }));
        QCOMPARE(priority.at(0).at(1).value<tr_priority_t>(), TR_PRI_HIGH);
        QCOMPARE(model.tree().files()[2].priority, TR_PRI_HIGH);

        // a click outside the selection edits only its row
        model.clickWanted(notes, QModelIndexList{ bravo });
        QCOMPARE(wanted.count(), 2);
        QCOMPARE(wanted.at(1).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 1U }));
        QCOMPARE(wanted.at(1).at(1).toBool(), true);

        // no row, no edit
        model.clickWanted({}, QModelIndexList{ bravo });
        QCOMPARE(wanted.count(), 2);
    }

    static void aFolderWithNoWantedFilesShowsNoProgress()
    {
        Client client;
        auto& model = client.model;
        auto files = make_files();
        files[0].wanted = false;
        files[1].wanted = false;
        model.update(files, false);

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

    static void editRequestsARenameOfThePath()
    {
        Client client;
        auto& model = client.model;
        model.update(make_files(), false);

        auto const docs = child(model, child(model, {}, QStringLiteral("bravo")), QStringLiteral("docs"));
        auto edited = QSignalSpy{ &model, &FileTreeModel::pathEdited };
        QVERIFY(!model.setData(docs, QStringLiteral("papers")));
        QCOMPARE(edited.count(), 1);
        QCOMPARE(edited.at(0).at(0).toString(), QStringLiteral("bravo/docs"));
        QCOMPARE(edited.at(0).at(1).toString(), QStringLiteral("papers"));
    }

    static void clearEmptiesTheModel()
    {
        Client client;
        client.model.update(make_files(), false);
        client.model.clear();
        QCOMPARE(client.model.rowCount(), 0);
        QVERIFY(std::empty(client.model.tree().files()));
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
