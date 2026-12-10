// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint> // int64_t
#include <ctime>
#include <memory>

#include <QComboBox>
#include <QObject>
#include <QString>
#include <QTemporaryDir>
#include <QTest>
#include <QWidget>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>

#include <libtransmission-app/torrent-list.h>

#include "DetailsDialog.h"
#include <libtransmission-app/prefs.h>
#include "Toolkit.h"
#include <libtransmission-app/session.h>

#include "../libtransmission-app/torrent-get-helpers.h"

namespace
{
class DetailsDialogTest : public QObject
{
    Q_OBJECT

private slots:
    void theOptionsTabTakesNoEditsWhileItShowsNoTorrent();
    void pickingARatioLimitShowsItsSpinAtOnce();

private:
    // a session that is never started, whose list holds torrent 1
    struct Client {
        explicit Client(QString const& config_dir)
            : prefs{ config_dir.toStdString() }
            , session{ config_dir.toStdString(), prefs, toolkit }
        {
            session.torrents().update(
                make_args(make_list(make_row(1, kv(TR_KEY_seed_ratio_mode, int64_t{ TR_RATIOLIMIT_GLOBAL })))),
                tr::app::TorrentList::Coverage::Partial,
                std::time(nullptr));
        }

        tr::app::Prefs prefs;
        QtToolkit toolkit;
        tr::app::Session session;
    };
};

// e.g. once the main window's selection is empty
void DetailsDialogTest::theOptionsTabTakesNoEditsWhileItShowsNoTorrent()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto const client = std::make_unique<Client>(dir.path());
    auto dialog = DetailsDialog{ client->session, client->prefs };
    auto const* const tab = dialog.findChild<QWidget*>(QStringLiteral("optionsTab"));
    QVERIFY(tab != nullptr);
    if (tab == nullptr) {
        return;
    }

    dialog.setIds({ 1 });
    QVERIFY(tab->isEnabled());

    dialog.setIds({});
    QVERIFY(!tab->isEnabled());
}

// before the session answers the edit, which refreshes the tab
void DetailsDialogTest::pickingARatioLimitShowsItsSpinAtOnce()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto const client = std::make_unique<Client>(dir.path());
    auto dialog = DetailsDialog{ client->session, client->prefs };
    auto* const combo = dialog.findChild<QComboBox*>(QStringLiteral("ratioCombo"));
    auto const* const spin = dialog.findChild<QWidget*>(QStringLiteral("ratioSpin"));
    QVERIFY(combo != nullptr);
    QVERIFY(spin != nullptr);
    if (combo == nullptr || spin == nullptr) {
        return;
    }

    dialog.setIds({ 1 });
    QVERIFY(spin->isHidden());

    combo->setCurrentIndex(combo->findData(TR_RATIOLIMIT_SINGLE));
    QVERIFY(!spin->isHidden());

    combo->setCurrentIndex(combo->findData(TR_RATIOLIMIT_UNLIMITED));
    QVERIFY(spin->isHidden());
}

} // namespace

QTEST_MAIN(DetailsDialogTest)

#include "details-dialog-test.moc"
