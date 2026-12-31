// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint>
#include <iterator>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <QAbstractItemModelTester>
#include <QApplication>
#include <QCollator>
#include <QItemSelectionModel>
#include <QLocale>
#include <QString>
#include <QStringList>
#include <QTest>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>
#include <libtransmission/variant.h>

#include <libtransmission-app/app.h>
#include <libtransmission-app/display-modes.h>
#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/torrent.h>

#include <libtransmission-app/prefs.h>
#include "TorrentFilter.h"
#include "TorrentModel.h"
#include "qt-test-fixtures.h"

using namespace std::literals;

using tr::app::ShowMode;
using tr::app::SortMode;

using Coverage = tr::app::TorrentList::Coverage;

namespace
{

// an object-format `torrent_get` row
[[nodiscard]] tr_variant::Map make_row(
    tr_torrent_id_t const id,
    std::string_view const name,
    int64_t const rate_download = 0,
    tr_torrent_activity const status = TR_STATUS_STOPPED)
{
    auto row = tr_variant::Map{ 4U };
    row.try_emplace(TR_KEY_id, id);
    row.try_emplace(TR_KEY_name, name);
    row.try_emplace(TR_KEY_rate_download, rate_download);
    row.try_emplace(TR_KEY_status, static_cast<int64_t>(status));
    return row;
}

template<typename... Rows>
[[nodiscard]] tr_variant::Map make_args(Rows&&... rows)
{
    auto torrents = tr_variant::Vector{};
    (torrents.emplace_back(std::forward<Rows>(rows)), ...);

    auto args = tr_variant::Map{ 2U };
    args.try_emplace(TR_KEY_torrents, std::move(torrents));
    return args;
}

[[nodiscard]] QStringList names_of(QAbstractItemModel const& model)
{
    auto names = QStringList{};
    for (int row = 0, n = model.rowCount(); row < n; ++row) {
        names << model.index(row, 0).data(Qt::DisplayRole).toString();
    }
    return names;
}

[[nodiscard]] tr_torrent_id_t id_of(QModelIndex const& index)
{
    return index.data(TorrentModel::TorrentRole).value<tr::app::Torrent const*>()->id();
}

using Ids = std::vector<tr_torrent_id_t>;

[[nodiscard]] Ids ids_of(QAbstractItemModel const& model)
{
    auto ids = Ids{};
    for (int row = 0, n = model.rowCount(); row < n; ++row) {
        ids.push_back(id_of(model.index(row, 0)));
    }
    return ids;
}

using Spans = std::vector<std::pair<int, int>>;

// The list, the model over it, and the sort/filter proxy over that,
// with Qt's own model tester checking both models' signals.
struct Client {
    tr::app::Prefs prefs;
    tr::app::TorrentList list{ prefs };
    TorrentModel model{ list };
    TorrentFilter filter{ prefs };
    QAbstractItemModelTester model_tester{ &model, QAbstractItemModelTester::FailureReportingMode::QtTest };
    QAbstractItemModelTester filter_tester{ &filter, QAbstractItemModelTester::FailureReportingMode::QtTest };

    Client()
    {
        filter.setSourceModel(&model);
    }
};

class TorrentModelTest : public QObject
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    static void showsTheListInIdOrder()
    {
        auto client = Client{};
        QCOMPARE(client.model.rowCount(), 0);

        client.list.update(
            make_args(make_row(5, "echo"sv), make_row(1, "alpha"sv), make_row(3, "charlie"sv)),
            Coverage::Complete);

        QCOMPARE(client.model.rowCount(), 3);
        QCOMPARE(client.model.rowCount(client.model.index(0, 0)), 0);
        QCOMPARE(
            names_of(client.model),
            (QStringList{ QStringLiteral("alpha"), QStringLiteral("charlie"), QStringLiteral("echo") }));
        QCOMPARE(id_of(client.model.index(1, 0)), 3);
        QCOMPARE(
            client.model.index(1, 0).data(TorrentModel::TorrentRole).value<tr::app::Torrent const*>(),
            client.list.find(3));
    }

    static void refiltersWhenAFilterPrefChanges()
    {
        auto client = Client{};
        client.list.update(make_args(make_row(1, "Éclair"sv), make_row(3, "charlie"sv)), Coverage::Complete);
        QCOMPARE(client.filter.rowCount(), 2);

        client.prefs.set(TR_KEY_filter_text, QStringLiteral("éCLAIR"));
        QTRY_COMPARE(client.filter.rowCount(), 1);
        QCOMPARE(names_of(client.filter), QStringList{ QStringLiteral("Éclair") });

        client.prefs.set(TR_KEY_filter_text, QString{});
        QTRY_COMPARE(client.filter.rowCount(), 2);

        client.prefs.set(TR_KEY_show_mode, ShowMode::ShowPaused);
        client.prefs.set(TR_KEY_filter_trackers, QStringLiteral("example"));
        QTRY_COMPARE(client.filter.rowCount(), 0);
    }

    static void insertsIntoTheGapsAndReportsOneRange()
    {
        auto client = Client{};
        client.list.update(
            make_args(make_row(1, "alpha"sv), make_row(3, "charlie"sv), make_row(5, "echo"sv)),
            Coverage::Complete);

        auto spans = Spans{};
        QObject::connect(
            &client.model,
            &QAbstractItemModel::dataChanged,
            [&spans](QModelIndex const& top_left, QModelIndex const& bottom_right) {
                spans.emplace_back(top_left.row(), bottom_right.row());
            });

        // two new rows and one changed one
        client.list.update(
            make_args(make_row(2, "bravo"sv), make_row(6, "foxtrot"sv), make_row(1, "alpha"sv, 100)),
            Coverage::Partial);
        QCOMPARE(
            names_of(client.model),
            (QStringList{ QStringLiteral("alpha"),
                          QStringLiteral("bravo"),
                          QStringLiteral("charlie"),
                          QStringLiteral("echo"),
                          QStringLiteral("foxtrot") }));
        QVERIFY(spans == (Spans{ { 0, 4 } })); // from the changed row to the last new one

        spans.clear();
        client.list.update(
            make_args(make_row(1, "alpha"sv, 200), make_row(2, "bravo"sv, 200), make_row(6, "foxtrot"sv, 200)),
            Coverage::Partial);
        QVERIFY(spans == (Spans{ { 0, 4 } }));
    }

    static void placesARowThatEntersTheFilterAsAnotherMoves()
    {
        auto client = Client{};
        client.prefs.set(TR_KEY_show_mode, ShowMode::ShowDownloading);
        client.prefs.set(TR_KEY_sort_mode, SortMode::SortByActivity);
        client.list.update(
            make_args(
                make_row(1, "a"sv, 50, TR_STATUS_DOWNLOAD),
                make_row(2, "b"sv, 30, TR_STATUS_DOWNLOAD),
                make_row(3, "c"sv, 40, TR_STATUS_DOWNLOAD),
                make_row(4, "d"sv, 0, TR_STATUS_STOPPED)),
            Coverage::Complete);
        QVERIFY(ids_of(client.filter) == (Ids{ 1, 3, 2 }));

        client.list.update(
            make_args(make_row(3, "c"sv, 60, TR_STATUS_DOWNLOAD), make_row(4, "d"sv, 55, TR_STATUS_DOWNLOAD)),
            Coverage::Partial);
        QVERIFY(ids_of(client.filter) == (Ids{ 3, 4, 1, 2 }));
    }

    static void aRowThatEntersTheFilterIsNotSelected()
    {
        // With over 1000 rows, all selected, Qt's selection model tracks a layout change by row count alone.
        static auto constexpr Count = tr_torrent_id_t{ 1100 };

        auto client = Client{};
        client.prefs.set(TR_KEY_show_mode, ShowMode::ShowDownloading);
        auto rows = tr_variant::Vector{};
        for (auto id = tr_torrent_id_t{ 1 }; id <= Count; ++id) {
            rows.emplace_back(make_row(id, fmt::format("{:04d}", id), 0, id == Count ? TR_STATUS_STOPPED : TR_STATUS_DOWNLOAD));
        }
        auto args = tr_variant::Map{ 1U };
        args.try_emplace(TR_KEY_torrents, std::move(rows));
        client.list.update(args, Coverage::Complete);
        QCOMPARE(client.filter.rowCount(), Count - 1);

        auto selection = QItemSelectionModel{ &client.filter };
        selection.select(
            QItemSelection{ client.filter.index(0, 0), client.filter.index(Count - 2, 0) },
            QItemSelectionModel::Select);
        selection.setCurrentIndex(client.filter.index(500, 0), QItemSelectionModel::NoUpdate);

        // the current row leaves as another enters, so the count stays the same
        client.list.update(
            make_args(make_row(501, "0501"sv, 0, TR_STATUS_STOPPED), make_row(Count, "1100"sv, 0, TR_STATUS_DOWNLOAD)),
            Coverage::Partial);
        QCOMPARE(client.filter.rowCount(), Count - 1);
        QCOMPARE(id_of(client.filter.index(Count - 2, 0)), Count);
        QVERIFY(!selection.isSelected(client.filter.index(Count - 2, 0)));
        QCOMPARE(selection.selectedIndexes().size(), Count - 2);
        QVERIFY(selection.currentIndex().isValid()); // now a neighbor
    }

    static void placesANewRowAfterTheSameUpdateMovedAnother()
    {
        // sort by a live field, which the proxy reads through TorrentRole
        auto prefs = tr::app::Prefs{};
        prefs.set(TR_KEY_sort_mode, SortMode::SortByActivity);
        auto list = tr::app::TorrentList{ prefs };
        auto model = TorrentModel{ list };
        auto filter = TorrentFilter{ prefs };
        filter.setSourceModel(&model);

        list.update(
            make_args(
                make_row(1, "a"sv, 10),
                make_row(2, "b"sv, 20),
                make_row(3, "c"sv, 30),
                make_row(4, "d"sv, 40),
                make_row(5, "e"sv, 50)),
            Coverage::Complete);
        QCOMPARE(
            names_of(filter),
            (QStringList{ QStringLiteral("e"),
                          QStringLiteral("d"),
                          QStringLiteral("c"),
                          QStringLiteral("b"),
                          QStringLiteral("a") }));

        // "c" jumps to the front as "n" arrives: the proxy first places "n" by
        // searching past the slot "c" still holds, so it must place it again
        list.update(make_args(make_row(3, "c"sv, 100), make_row(6, "n"sv, 45)), Coverage::Partial);
        QCOMPARE(
            names_of(filter),
            (QStringList{ QStringLiteral("c"),
                          QStringLiteral("e"),
                          QStringLiteral("n"),
                          QStringLiteral("d"),
                          QStringLiteral("b"),
                          QStringLiteral("a") }));
    }

    static void sortsRowsThatOneUpdateMovesPastEachOther()
    {
        auto prefs = tr::app::Prefs{};
        prefs.set(TR_KEY_sort_mode, SortMode::SortByActivity);
        auto list = tr::app::TorrentList{ prefs };
        auto model = TorrentModel{ list };
        auto filter = TorrentFilter{ prefs };
        filter.setSourceModel(&model);

        list.update(
            make_args(make_row(1, "a"sv, 20), make_row(2, "b"sv, 10), make_row(3, "c"sv, 30), make_row(4, "d"sv, 40)),
            Coverage::Complete);
        QVERIFY(ids_of(filter) == (Ids{ 4, 3, 1, 2 }));

        list.update(make_args(make_row(1, "a"sv, 45), make_row(3, "c"sv, 55)), Coverage::Partial);
        QVERIFY(ids_of(filter) == (Ids{ 3, 1, 4, 2 }));
    }

    static void sortsNamesAsTheLocaleCollatesThemThenByHash()
    {
        auto const locale = QLocale{ QLocale::English, QLocale::UnitedStates };
        if (QCollator{ locale }.compare(QStringLiteral("Éclair"), QStringLiteral("zulu")) >= 0) {
            QSKIP("this Qt collates by code point");
        }

        // the proxy's collator takes the default locale when constructed
        auto const old_locale = QLocale{};
        QLocale::setDefault(locale);
        auto client = Client{};
        QLocale::setDefault(old_locale);

        auto const with_hash = [](tr_variant::Map row, std::string_view const hash) {
            row.try_emplace(TR_KEY_hash_string, hash);
            return row;
        };
        auto constexpr Low = "0000000000000000000000000000000000000001"sv;
        auto constexpr High = "0000000000000000000000000000000000000002"sv;
        client.list.update(
            make_args(
                make_row(1, "zulu"sv),
                make_row(2, "Éclair"sv),
                with_hash(make_row(3, "same"sv), High),
                with_hash(make_row(4, "same"sv), Low),
                with_hash(make_row(5, "alpha"sv), High),
                with_hash(make_row(6, "Alpha"sv), Low)),
            Coverage::Complete);

        // case is ignored, so the hash decides between "alpha" and "Alpha"
        QVERIFY(ids_of(client.filter) == (Ids{ 6, 5, 2, 4, 3, 1 }));

        client.prefs.set(TR_KEY_sort_reversed, true);
        QVERIFY(ids_of(client.filter) == (Ids{ 1, 3, 4, 2, 5, 6 }));
    }

    static void showsARenamedTorrentUnderItsNewName()
    {
        auto client = Client{};
        client.list.update(make_args(make_row(1, "alpha"sv)), Coverage::Complete);
        QCOMPARE(client.model.index(0, 0).data(Qt::DisplayRole).toString(), QStringLiteral("alpha"));

        client.list.update(make_args(make_row(1, "zulu"sv)), Coverage::Partial);
        QCOMPARE(client.model.index(0, 0).data(Qt::DisplayRole).toString(), QStringLiteral("zulu"));
        QCOMPARE(client.filter.index(0, 0).data(Qt::DisplayRole).toString(), QStringLiteral("zulu"));
    }

    static void keepsTheProxySortedThroughARenameAndAnInsert()
    {
        auto client = Client{};
        client.list.update(
            make_args(make_row(1, "alpha"sv), make_row(2, "bravo"sv), make_row(3, "charlie"sv)),
            Coverage::Complete);
        QCOMPARE(
            names_of(client.filter),
            (QStringList{ QStringLiteral("alpha"), QStringLiteral("bravo"), QStringLiteral("charlie") }));

        // the proxy places the new row by the name the same update just gave the old one
        client.list.update(make_args(make_row(1, "zulu"sv), make_row(4, "delta"sv)), Coverage::Partial);
        QCOMPARE(
            names_of(client.filter),
            (QStringList{ QStringLiteral("bravo"),
                          QStringLiteral("charlie"),
                          QStringLiteral("delta"),
                          QStringLiteral("zulu") }));
    }

    static void keepsTheSelectionAcrossARemoval()
    {
        auto client = Client{};
        client.list.update(
            make_args(make_row(1, "alpha"sv), make_row(2, "bravo"sv), make_row(3, "charlie"sv), make_row(4, "delta"sv)),
            Coverage::Complete);

        auto selection = QItemSelectionModel{ &client.filter };
        for (int row = 0; row < client.filter.rowCount(); ++row) {
            if (auto const index = client.filter.index(row, 0); id_of(index) != 1) {
                selection.select(index, QItemSelectionModel::Select | QItemSelectionModel::Rows);
            }
        }
        QCOMPARE(selection.selectedRows().size(), 3);

        // a complete list that omits 2, with `removed` naming 3
        auto args = make_args(make_row(1, "alpha"sv), make_row(4, "delta"sv));
        auto removed = tr_variant::Vector{};
        removed.emplace_back(3);
        args.try_emplace(TR_KEY_removed, std::move(removed));
        client.list.update(args, Coverage::Complete);

        QCOMPARE(names_of(client.filter), (QStringList{ QStringLiteral("alpha"), QStringLiteral("delta") }));
        QCOMPARE(selection.selectedRows().size(), 1);
        QCOMPARE(id_of(selection.selectedRows().front()), 4);
    }

    static void clearRemovesEveryRow()
    {
        auto client = Client{};
        client.list.update(make_args(make_row(1, "alpha"sv), make_row(2, "bravo"sv)), Coverage::Complete);

        auto selection = QItemSelectionModel{ &client.filter };
        selection.setCurrentIndex(client.filter.index(0, 0), QItemSelectionModel::SelectCurrent | QItemSelectionModel::Rows);

        client.list.clear();
        QCOMPARE(client.model.rowCount(), 0);
        QCOMPARE(client.filter.rowCount(), 0);
        QVERIFY(selection.selectedRows().isEmpty());
        QVERIFY(!selection.currentIndex().isValid());

        client.list.clear(); // nothing left to do

        client.list.update(make_args(make_row(3, "charlie"sv)), Coverage::Complete);
        QCOMPARE(names_of(client.filter), QStringList{ QStringLiteral("charlie") });
    }

    static void rejectsIndexesOutsideTheList()
    {
        auto client = Client{};
        QVERIFY(!client.model.data(QModelIndex{}, Qt::DisplayRole).isValid());
        QVERIFY(!client.model.index(0, 0).isValid());
    }
};

} // namespace

int main(int argc, char** argv)
{
    tr::app::init();
    auto const app = QApplication{ argc, argv };
    auto test = TorrentModelTest{};
    return QTest::qExec(&test, argc, argv);
}

#include "torrent-model-test.moc"
