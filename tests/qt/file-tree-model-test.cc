// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint>
#include <iterator> // std::empty()
#include <string_view>
#include <vector>

#include <QAbstractItemModelTester>
#include <QApplication>
#include <QSignalSpy>
#include <QString>
#include <QTest>

#include <libtransmission/transmission.h>
#include <libtransmission/types.h>

#include <libtransmission-app/app.h>
#include <libtransmission-app/torrent.h>

#include "FileTreeModel.h"
#include "qt-test-fixtures.h"

Q_DECLARE_METATYPE(std::vector<tr_file_index_t>)
Q_DECLARE_METATYPE(tr_priority_t)

using namespace std::literals;

using tr::app::TorrentFile;

namespace
{

[[nodiscard]] TorrentFile make_file(std::string_view const name, uint64_t const size, uint64_t const have = 0U)
{
    auto file = TorrentFile{};
    file.name = name;
    file.size = size;
    file.have = have;
    return file;
}

// bravo/docs/readme.txt, bravo/docs/notes.txt, bravo/video.bin
[[nodiscard]] std::vector<TorrentFile> make_files()
{
    return {
        make_file("bravo/docs/readme.txt"sv, 100U, 100U),
        make_file("bravo/docs/notes.txt"sv, 200U, 50U),
        make_file("bravo/video.bin"sv, 1000U),
    };
}

// the row named `name` below `parent`
[[nodiscard]] QModelIndex child(QAbstractItemModel const& model, QModelIndex const& parent, QString const& name)
{
    for (int row = 0, n = model.rowCount(parent); row < n; ++row) {
        if (auto const index = model.index(row, FileTreeModel::COL_NAME, parent); index.data().toString() == name) {
            return index;
        }
    }

    return {};
}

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

        // so that a QSignalSpy can hold the edit signals' arguments
        qRegisterMetaType<std::vector<tr_file_index_t>>();
        qRegisterMetaType<tr_priority_t>();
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
        files.push_back(make_file("bravo/extra.txt"sv, 1U));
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

        // a row and one below it toggle as the row above
        model.twiddleWanted(QModelIndexList{ docs, notes });
        QCOMPARE(wanted.count(), 1);
        QCOMPARE(wanted.at(0).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 0U, 1U }));
        QCOMPARE(wanted.at(0).at(1).toBool(), false);
        QCOMPARE(bravo.siblingAtColumn(FileTreeModel::COL_WANTED).data().toInt(), static_cast<int>(Qt::PartiallyChecked));

        // normal steps to high
        model.twiddlePriority(QModelIndexList{ bravo });
        QCOMPARE(priority.count(), 1);
        QCOMPARE(priority.at(0).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 0U, 1U, 2U }));
        QCOMPARE(priority.at(0).at(1).value<tr_priority_t>(), TR_PRI_HIGH);
        QCOMPARE(model.tree().files()[2].priority, TR_PRI_HIGH);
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
