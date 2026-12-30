// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <ctime> // time_t
#include <initializer_list>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include <QApplication>
#include <QComboBox>
#include <QLineEdit>
#include <QString>
#include <QTest>

#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_torrent_id_t
#include <libtransmission/variant.h>

#include <libtransmission-app/app.h>
#include <libtransmission-app/display-modes.h>
#include <libtransmission-app/torrent-list.h>

#include "FilterBar.h"
#include "FilterBarComboBox.h"
#include <libtransmission-app/prefs.h>
#include "qt-test-fixtures.h"

#include "../libtransmission-app/torrent-get-helpers.h"

using tr::app::ShowMode;
using tr::app::ShowModeCount;

namespace
{

// a `torrent_get` response's arguments: torrent 1 has a tracker on the first sitename, torrent 2 on the second, ...
[[nodiscard]] tr_variant::Map torrentsOn(std::initializer_list<std::string_view> const sitenames)
{
    auto torrents = tr_variant::Vector{};
    auto id = tr_torrent_id_t{};
    for (auto const sitename : sitenames) {
        auto const announce = fmt::format("https://tracker.{:s}/announce", sitename);
        torrents.emplace_back(
            make_row(++id, kv(TR_KEY_name, sitename), kv(TR_KEY_trackers, make_list(make_tracker(announce, sitename)))));
    }

    return make_args(std::move(torrents));
}

// The activity combo and the show-mode pref mirror each other:
// picking a row sets the pref, and a pref change selects its row.
// The tracker combo lists the torrents' sites and follows the tracker pref.
class FilterBarTest : public QObject
{
    Q_OBJECT

    // The labels are the untranslated source strings; no translator is loaded here.
    static auto constexpr Rows = std::array<std::pair<char const*, ShowMode>, ShowModeCount>{ {
        { "All", ShowMode::ShowAll },
        { "Active", ShowMode::ShowActive },
        { "Downloading", ShowMode::ShowDownloading },
        { "Seeding", ShowMode::ShowSeeding },
        { "Paused", ShowMode::ShowPaused },
        { "Seeding complete", ShowMode::ShowFinished },
        { "Verifying", ShowMode::ShowVerifying },
        { "Error", ShowMode::ShowError },
    } };

    struct Client {
        tr::app::Prefs prefs;
        tr::app::TorrentList torrents{ prefs };
        FilterBar bar{ prefs, torrents };
        time_t now = 1;

        // a complete response: torrents it omits are removed
        void list(std::initializer_list<std::string_view> const sitenames)
        {
            torrents.update(torrentsOn(sitenames), tr::app::TorrentList::Coverage::Complete, now++);
        }
    };

    // The tracker combo has no "Active" row.
    [[nodiscard]] static QComboBox* findCombo(FilterBar const& bar, bool const activity)
    {
        for (auto* const combo : bar.findChildren<QComboBox*>()) {
            if ((combo->findText(QStringLiteral("Active")) != -1) == activity) {
                return combo;
            }
        }

        return nullptr;
    }

    [[nodiscard]] static QComboBox* activityCombo(FilterBar const& bar)
    {
        return findCombo(bar, true);
    }

    [[nodiscard]] static QComboBox* trackerCombo(FilterBar const& bar)
    {
        return findCombo(bar, false);
    }

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    // in GTK's and macOS's order: "All", a separator, then the others
    static void listsTheShowModesInOrder()
    {
        auto client = Client{};
        auto* const combo = activityCombo(client.bar);
        QVERIFY(combo != nullptr);
        QCOMPARE(combo->count(), static_cast<int>(std::size(Rows)) + 1);

        auto row = 0;
        for (auto const& [label, mode] : Rows) {
            QCOMPARE(combo->itemText(row), QString::fromUtf8(label));
            row += row == 0 ? 2 : 1;
        }
    }

    // Picking a row feeds back through the pref's change signal,
    // so a mismatched lookup there selects some other row.
    static void keepsThePickedActivity()
    {
        auto client = Client{};
        auto* const combo = activityCombo(client.bar);
        QVERIFY(combo != nullptr);

        for (auto const& [label, mode] : Rows) {
            auto const row = combo->findText(QString::fromUtf8(label));
            QVERIFY2(row != -1, label);

            combo->setCurrentIndex(row);

            QVERIFY2(combo->currentIndex() == row, label);
            QVERIFY2(client.prefs.get<ShowMode>(TR_KEY_show_mode) == mode, label);
        }
    }

    static void selectsTheRowOfTheShowModePref()
    {
        auto client = Client{};
        auto* const combo = activityCombo(client.bar);
        QVERIFY(combo != nullptr);

        for (auto const& [label, mode] : Rows) {
            client.prefs.set(TR_KEY_show_mode, mode);

            QVERIFY2(combo->currentText() == QString::fromUtf8(label), label);
        }
    }

    static void listsTheSitesWithTheirCounts()
    {
        auto client = Client{};
        auto* const combo = trackerCombo(client.bar);
        QVERIFY(combo != nullptr);

        client.list({ "b.example", "a.example", "b.example" });

        // "All", the separator, then the sites by name
        QCOMPARE(combo->count(), 4);
        QCOMPARE(combo->itemText(0), QStringLiteral("All"));
        QCOMPARE(combo->itemText(2), QStringLiteral("A.example"));
        QCOMPARE(combo->itemText(3), QStringLiteral("B.example"));
        QCOMPARE(combo->itemData(0, FilterBarComboBox::CountStringRole).toString(), QStringLiteral("3"));
        QCOMPARE(combo->itemData(2, FilterBarComboBox::CountStringRole).toString(), QStringLiteral("1"));
        QCOMPARE(combo->itemData(3, FilterBarComboBox::CountStringRole).toString(), QStringLiteral("2"));
    }

    static void selectsTheTrackerPrefSiteOnceItIsListed()
    {
        auto client = Client{};
        auto* const combo = trackerCombo(client.bar);
        QVERIFY(combo != nullptr);

        // the torrents haven't loaded yet
        client.prefs.set(TR_KEY_filter_trackers, QStringLiteral("b.example"));
        QCOMPARE(combo->currentText(), QStringLiteral("All"));

        client.list({ "a.example", "b.example" });
        QCOMPARE(combo->currentText(), QStringLiteral("B.example"));
        QCOMPARE(client.prefs.get<QString>(TR_KEY_filter_trackers), QStringLiteral("b.example"));
    }

    static void setsTheTrackerPrefToThePickedSite()
    {
        auto client = Client{};
        auto* const combo = trackerCombo(client.bar);
        QVERIFY(combo != nullptr);
        client.list({ "a.example", "b.example" });

        combo->setCurrentIndex(combo->findText(QStringLiteral("B.example")));
        QCOMPARE(client.prefs.get<QString>(TR_KEY_filter_trackers), QStringLiteral("b.example"));

        combo->setCurrentIndex(0);
        QVERIFY(client.prefs.get<QString>(TR_KEY_filter_trackers).isEmpty());
    }

    // The combo box picks a neighbor for a removed current row; the filter must not follow it.
    static void showsAllWhenTheFilteredSiteGoes()
    {
        auto client = Client{};
        auto* const combo = trackerCombo(client.bar);
        QVERIFY(combo != nullptr);
        client.list({ "a.example", "b.example", "c.example" });
        combo->setCurrentIndex(combo->findText(QStringLiteral("B.example")));

        client.list({ "a.example", "c.example" });
        QCOMPARE(combo->currentText(), QStringLiteral("All"));
        QVERIFY(client.prefs.get<QString>(TR_KEY_filter_trackers).isEmpty());
    }

    // e.g. while connecting to a remote session
    static void keepsTheTrackerPrefWhileNoTorrentsAreListed()
    {
        auto client = Client{};
        auto* const combo = trackerCombo(client.bar);
        QVERIFY(combo != nullptr);
        client.list({ "a.example", "b.example" });
        combo->setCurrentIndex(combo->findText(QStringLiteral("B.example")));

        client.torrents.clear();
        QCOMPARE(combo->currentText(), QStringLiteral("All"));
        QCOMPARE(client.prefs.get<QString>(TR_KEY_filter_trackers), QStringLiteral("b.example"));

        client.list({ "a.example", "b.example" });
        QCOMPARE(combo->currentText(), QStringLiteral("B.example"));
    }

    static void setsTheTextPrefWhenTheUserPauses()
    {
        auto client = Client{};
        auto& edit = child<QLineEdit>(client.bar);

        // `tr::app::TorrentFilter` trims the text when it reads it
        edit.setText(QStringLiteral("  alpha "));
        QVERIFY(client.prefs.get<QString>(TR_KEY_filter_text).isEmpty());
        QTRY_COMPARE(client.prefs.get<QString>(TR_KEY_filter_text), QStringLiteral("  alpha "));
    }

    static void clearingTheTextSetsThePrefAtOnce()
    {
        auto client = Client{};
        auto& edit = child<QLineEdit>(client.bar);

        client.prefs.set(TR_KEY_filter_text, QStringLiteral("alpha"));
        edit.setText(QStringLiteral("alpha"));
        edit.clear();
        QVERIFY(client.prefs.get<QString>(TR_KEY_filter_text).isEmpty());
    }

    // as a double-click on the torrent list's "Showing" header does
    static void clearResetsEveryFilter()
    {
        auto client = Client{};
        client.list({ "a.example", "b.example" });
        auto* const edit = client.bar.findChild<QLineEdit*>();
        QVERIFY(edit != nullptr);

        client.prefs.set(TR_KEY_show_mode, ShowMode::ShowPaused);
        client.prefs.set(TR_KEY_filter_trackers, QStringLiteral("b.example"));
        edit->setText(QStringLiteral("alpha"));

        client.bar.clear();

        QCOMPARE(client.prefs.get<ShowMode>(TR_KEY_show_mode), ShowMode::ShowAll);
        QVERIFY(client.prefs.get<QString>(TR_KEY_filter_trackers).isEmpty());
        QVERIFY(client.prefs.get<QString>(TR_KEY_filter_text).isEmpty());
        QCOMPARE(activityCombo(client.bar)->currentText(), QStringLiteral("All"));
        QCOMPARE(trackerCombo(client.bar)->currentText(), QStringLiteral("All"));
        QVERIFY(edit->text().isEmpty());
    }
};

} // namespace

int main(int argc, char** argv)
{
    tr::app::init();
    auto const app = QApplication{ argc, argv };
    auto test = FilterBarTest{};
    return QTest::qExec(&test, argc, argv);
}

#include "filter-bar-test.moc"
