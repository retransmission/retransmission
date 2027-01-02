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
#include <QString>
#include <QTest>
#include <QTextDocument> // Qt::mightBeRichText()
#include <QTextDocumentFragment>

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

    static void aToolTipShowsANameAsItIs()
    {
        Client client;
        auto& model = client.model;
        client.files.set_preview(
            std::vector{ make_torrent_file("<b>bold & plain.txt"sv, 1U), make_torrent_file("a & b.txt"sv, 1U) });

        for (auto const& name : { QStringLiteral("<b>bold & plain.txt"), QStringLiteral("a & b.txt") }) {
            auto const index = child(model, {}, name);
            QVERIFY(index.isValid());

            auto const tip = index.data(Qt::ToolTipRole).toString();
            // QToolTip shows its text as HTML when it might be rich text
            QCOMPARE(Qt::mightBeRichText(tip) ? QTextDocumentFragment::fromHtml(tip).toPlainText() : tip, name);
        }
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
