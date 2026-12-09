// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <vector>

#include <QAbstractItemView>
#include <QApplication>
#include <QItemSelectionModel>
#include <QSignalSpy>
#include <QString>
#include <QTest>

#include <libtransmission/types.h>

#include <libtransmission-app/app.h>

#include "FileTreeModel.h"
#include "file-tree-fixtures.h"
#include "FileTreeView.h"
#include "qt-test-fixtures.h"

#include "../libtransmission-app/torrent-get-helpers.h"

namespace
{

// A shown view of `make_files()`, as the details dialog sets it up
struct Shown {
    Shown()
    {
        view.setSelectionMode(QAbstractItemView::ExtendedSelection);
        view.update(make_files());
        view.expandAll();
        view.resize(800, 400);
        view.show();

        auto const& model = *view.model();
        auto const bravo = child(model, {}, QStringLiteral("bravo"));
        auto const docs = child(model, bravo, QStringLiteral("docs"));
        readme = child(model, docs, QStringLiteral("readme.txt"));
        notes = child(model, docs, QStringLiteral("notes.txt"));
        video = child(model, bravo, QStringLiteral("video.bin"));
    }

    void select(QModelIndexList const& rows)
    {
        view.selectionModel()->clearSelection();
        for (auto const& row : rows) {
            view.selectionModel()->select(row, QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
    }

    void click(QModelIndex const& row, int const column, Qt::KeyboardModifiers const modifiers = {})
    {
        auto const center = view.visualRect(row.siblingAtColumn(column)).center();
        QTest::mouseClick(view.viewport(), Qt::LeftButton, modifiers, center);
    }

    [[nodiscard]] bool isSelected(QModelIndex const& row) const
    {
        return view.selectionModel()->isRowSelected(row.row(), row.parent());
    }

    FileTreeView view;
    QModelIndex readme;
    QModelIndex notes;
    QModelIndex video;
};

class FileTreeViewTest : public QObject
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();

        registerFileTreeMetaTypes();
    }

    static void aClickOnASelectedRowEditsTheSelection()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));
        auto wanted = QSignalSpy{ &shown.view, &FileTreeView::wantedChanged };
        auto priority = QSignalSpy{ &shown.view, &FileTreeView::priorityChanged };

        shown.select({ shown.readme, shown.video });
        shown.click(shown.readme, FileTreeModel::COL_WANTED);
        QCOMPARE(wanted.count(), 1);
        QCOMPARE(wanted.at(0).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 0U, 2U }));
        QCOMPARE(wanted.at(0).at(1).toBool(), false);

        // the selection stays, so the next click edits it again
        QVERIFY(shown.isSelected(shown.readme));
        QVERIFY(shown.isSelected(shown.video));
        shown.click(shown.video, FileTreeModel::COL_PRIORITY);
        QCOMPARE(priority.count(), 1);
        QCOMPARE(priority.at(0).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 0U, 2U }));
        QCOMPARE(priority.at(0).at(1).value<tr_priority_t>(), TR_PRI_HIGH);
    }

    static void aClickOutsideTheSelectionEditsItsRow()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));
        auto wanted = QSignalSpy{ &shown.view, &FileTreeView::wantedChanged };

        shown.select({ shown.readme, shown.video });
        shown.click(shown.notes, FileTreeModel::COL_WANTED);
        QCOMPARE(wanted.count(), 1);
        QCOMPARE(wanted.at(0).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 1U }));
        QVERIFY(shown.isSelected(shown.notes));
        QVERIFY(!shown.isSelected(shown.readme));
    }

    static void aShiftOrCtrlClickOnlySelects()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));
        auto wanted = QSignalSpy{ &shown.view, &FileTreeView::wantedChanged };

        shown.select({ shown.readme });
        shown.click(shown.video, FileTreeModel::COL_WANTED, Qt::ControlModifier);
        shown.click(shown.notes, FileTreeModel::COL_WANTED, Qt::ShiftModifier);
        QCOMPARE(wanted.count(), 0);
        QVERIFY(shown.isSelected(shown.video));
        QVERIFY(shown.isSelected(shown.notes));
        QVERIFY(shown.isSelected(shown.readme));

        // the press decides, even when Ctrl comes up before the button
        auto const center = shown.view.visualRect(shown.readme.siblingAtColumn(FileTreeModel::COL_WANTED)).center();
        QTest::mousePress(shown.view.viewport(), Qt::LeftButton, Qt::ControlModifier, center);
        QTest::mouseRelease(shown.view.viewport(), Qt::LeftButton, Qt::NoModifier, center);
        QCOMPARE(wanted.count(), 0);
        QVERIFY(!shown.isSelected(shown.readme));
    }

    static void spaceClicksTheCurrentRow()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));
        auto wanted = QSignalSpy{ &shown.view, &FileTreeView::wantedChanged };
        auto priority = QSignalSpy{ &shown.view, &FileTreeView::priorityChanged };

        // the current row's next value, for each selected row, whatever its own value
        shown.click(shown.video, FileTreeModel::COL_WANTED);
        QCOMPARE(wanted.count(), 1);
        shown.select({ shown.readme, shown.video });
        shown.view.selectionModel()->setCurrentIndex(shown.readme, QItemSelectionModel::NoUpdate);

        QTest::keyClick(&shown.view, Qt::Key_Space);
        QCOMPARE(wanted.count(), 2);
        QCOMPARE(wanted.at(1).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 0U }));
        QCOMPARE(wanted.at(1).at(1).toBool(), false);

        QTest::keyClick(&shown.view, Qt::Key_Space, Qt::ShiftModifier);
        QCOMPARE(priority.count(), 1);
        QCOMPARE(priority.at(0).at(0).value<std::vector<tr_file_index_t>>(), (std::vector<tr_file_index_t>{ 0U, 2U }));
        QCOMPARE(priority.at(0).at(1).value<tr_priority_t>(), TR_PRI_HIGH);
    }
};

} // namespace

int main(int argc, char** argv)
{
    tr::app::init();
    auto const app = QApplication{ argc, argv };
    auto test = FileTreeViewTest{};
    return QTest::qExec(&test, argc, argv);
}

#include "file-tree-view-test.moc"
