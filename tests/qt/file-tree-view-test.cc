// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <vector>

#include <QAbstractItemView>
#include <QApplication>
#include <QItemSelectionModel>
#include <QMouseEvent>
#include <QPointF>
#include <QString>
#include <QTest>
#include <QWidget>

#include <libtransmission/types.h>

#include <libtransmission-app/app.h>
#include <libtransmission-app/file-tree-controller.h>
#include <libtransmission-app/torrent.h>

#include "FileTreeModel.h"
#include "file-tree-fixtures.h"
#include "FileTreeView.h"
#include "qt-test-fixtures.h"

#include "../libtransmission-app/torrent-get-helpers.h"

namespace
{

using tr::app::TorrentFile;

// A shown view of `make_files()`, as the details dialog sets it up
struct Shown {
    Shown()
    {
        view.setSelectionMode(QAbstractItemView::ExtendedSelection);
        view.setFiles(files);
        files.set_preview(make_files());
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

    // each file's `field`, in file order
    template<typename T>
    [[nodiscard]] std::vector<T> each(T TorrentFile::* const field) const
    {
        auto result = std::vector<T>{};
        for (auto const& file : files.files()) {
            result.push_back(file.*field);
        }
        return result;
    }

    tr::app::FileTreeController files;
    FileTreeView view;
    QModelIndex readme;
    QModelIndex notes;
    QModelIndex video;
};

// `QTest::mouseMove()` reports no button held, so this sends the move itself
void dragMouse(QWidget& widget, QPoint const& from, QPoint const& to)
{
    QTest::mousePress(&widget, Qt::LeftButton, Qt::NoModifier, from);
    auto move = QMouseEvent{ QEvent::MouseMove, QPointF{ to },  QPointF{ widget.mapToGlobal(to) },
                             Qt::NoButton,      Qt::LeftButton, Qt::NoModifier };
    QApplication::sendEvent(&widget, &move);
    QTest::mouseRelease(&widget, Qt::LeftButton, Qt::NoModifier, to);
}

class FileTreeViewTest : public QObject
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    static void aClickOnASelectedRowEditsTheSelection()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));

        shown.select({ shown.readme, shown.video });
        shown.click(shown.readme, FileTreeModel::COL_WANTED);
        QCOMPARE(shown.each(&TorrentFile::wanted), (std::vector{ false, true, false }));

        // the selection stays, so the next click edits it again
        QVERIFY(shown.isSelected(shown.readme));
        QVERIFY(shown.isSelected(shown.video));
        shown.click(shown.video, FileTreeModel::COL_PRIORITY);
        QCOMPARE(shown.each(&TorrentFile::priority), (std::vector{ TR_PRI_HIGH, TR_PRI_NORMAL, TR_PRI_HIGH }));
    }

    static void aClickThatMovesWithinItsCellEditsTheSelection()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));

        shown.select({ shown.readme, shown.video });
        auto const center = shown.view.visualRect(shown.readme.siblingAtColumn(FileTreeModel::COL_WANTED)).center();
        dragMouse(*shown.view.viewport(), center, center + QPoint{ 1, 1 });
        QCOMPARE(shown.each(&TorrentFile::wanted), (std::vector{ false, true, false }));
        QVERIFY(shown.isSelected(shown.video));
    }

    static void aDragFromTheSelectionToAnotherRowSelects()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));

        shown.select({ shown.readme, shown.video });
        auto const from = shown.view.visualRect(shown.readme.siblingAtColumn(FileTreeModel::COL_WANTED)).center();
        auto const to = shown.view.visualRect(shown.notes.siblingAtColumn(FileTreeModel::COL_WANTED)).center();
        dragMouse(*shown.view.viewport(), from, to);
        QVERIFY(shown.isSelected(shown.notes));
        QVERIFY(!shown.isSelected(shown.video));
    }

    static void aClickOutsideTheSelectionEditsItsRow()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));

        shown.select({ shown.readme, shown.video });
        shown.click(shown.notes, FileTreeModel::COL_WANTED);
        QCOMPARE(shown.each(&TorrentFile::wanted), (std::vector{ true, false, true }));
        QVERIFY(shown.isSelected(shown.notes));
        QVERIFY(!shown.isSelected(shown.readme));
    }

    static void aShiftOrCtrlClickOnlySelects()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));
        auto const all_wanted = std::vector{ true, true, true };

        shown.select({ shown.readme });
        shown.click(shown.video, FileTreeModel::COL_WANTED, Qt::ControlModifier);
        shown.click(shown.notes, FileTreeModel::COL_WANTED, Qt::ShiftModifier);
        QCOMPARE(shown.each(&TorrentFile::wanted), all_wanted);
        QVERIFY(shown.isSelected(shown.video));
        QVERIFY(shown.isSelected(shown.notes));
        QVERIFY(shown.isSelected(shown.readme));

        // the press decides, even when Ctrl comes up before the button
        auto const center = shown.view.visualRect(shown.readme.siblingAtColumn(FileTreeModel::COL_WANTED)).center();
        QTest::mousePress(shown.view.viewport(), Qt::LeftButton, Qt::ControlModifier, center);
        QTest::mouseRelease(shown.view.viewport(), Qt::LeftButton, Qt::NoModifier, center);
        QCOMPARE(shown.each(&TorrentFile::wanted), all_wanted);
        QVERIFY(!shown.isSelected(shown.readme));
    }

    static void spaceClicksTheCurrentRow()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));

        // the current row's next value, for each selected row, whatever its own value
        shown.click(shown.video, FileTreeModel::COL_WANTED);
        QCOMPARE(shown.each(&TorrentFile::wanted), (std::vector{ true, true, false }));
        shown.select({ shown.readme, shown.video });
        shown.view.selectionModel()->setCurrentIndex(shown.readme, QItemSelectionModel::NoUpdate);

        QTest::keyClick(&shown.view, Qt::Key_Space);
        QCOMPARE(shown.each(&TorrentFile::wanted), (std::vector{ false, true, false }));

        QTest::keyClick(&shown.view, Qt::Key_Space, Qt::ShiftModifier);
        QCOMPARE(shown.each(&TorrentFile::priority), (std::vector{ TR_PRI_HIGH, TR_PRI_NORMAL, TR_PRI_HIGH }));
    }

    static void renamesTheSelectedRowRatherThanTheCurrentOne()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));
        shown.view.setEditTriggers(QAbstractItemView::EditKeyPressed);

        shown.click(shown.readme, FileTreeModel::COL_NAME);
        shown.click(shown.video, FileTreeModel::COL_NAME, Qt::ControlModifier);
        shown.click(shown.video, FileTreeModel::COL_NAME, Qt::ControlModifier);
        QVERIFY(shown.isSelected(shown.readme));
        QCOMPARE(shown.view.currentIndex().siblingAtColumn(FileTreeModel::COL_NAME), shown.video);

#ifdef Q_OS_MACOS
        auto constexpr EditKey = Qt::Key_Return;
#else
        auto constexpr EditKey = Qt::Key_F2;
#endif
        QTest::keyClick(&shown.view, EditKey);
        QCOMPARE(shown.view.currentIndex(), shown.readme);
    }

    static void theNameColumnGetsTheWidthTheOthersLeave()
    {
        auto shown = Shown{};
        QVERIFY(QTest::qWaitForWindowExposed(&shown.view));

        for (auto const width : { 800, 1000 }) {
            shown.view.resize(width, 400);

            // a preview hides the progress column, so that one takes no room
            auto others = 0;
            for (auto const column : { FileTreeModel::COL_SIZE, FileTreeModel::COL_WANTED, FileTreeModel::COL_PRIORITY }) {
                others += shown.view.columnWidth(column);
            }
            QTRY_COMPARE(shown.view.columnWidth(FileTreeModel::COL_NAME), shown.view.viewport()->width() - others);
        }
    }

    static void aPreviewHidesProgressAcrossResets()
    {
        auto shown = Shown{};
        QVERIFY(shown.view.isColumnHidden(FileTreeModel::COL_PROGRESS));

        shown.files.set_preview(make_files());
        QVERIFY(shown.view.isColumnHidden(FileTreeModel::COL_PROGRESS));
        QVERIFY(shown.view.isExpanded(shown.view.model()->index(0, 0)));

        // a new tree's rows sort by name: notes.txt, the second file, comes first
        auto const& model = *shown.view.model();
        auto const docs = child(model, child(model, {}, QStringLiteral("bravo")), QStringLiteral("docs"));
        QCOMPARE(model.index(0, FileTreeModel::COL_NAME, docs).data().toString(), QStringLiteral("notes.txt"));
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
