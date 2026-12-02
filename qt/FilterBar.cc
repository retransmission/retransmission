// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "FilterBar.h"

#include <cstddef> // size_t
#include <iterator> // std::size()
#include <optional>
#include <string_view>
#include <utility> // std::pair

#include <QtGui/QPixmap>
#include <QtGui/QStandardItemModel>

#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>

#include <libtransmission/quark.h>

#include <libtransmission-app/display-modes.h>
#include <libtransmission-app/filter-counts.h>
#include <libtransmission-app/torrent-list.h>

#include "Application.h"
#include "FilterBarComboBox.h"
#include "FilterBarComboBoxDelegate.h"
#include "IconCache.h"
#include "NativeIcon.h"
#include "Prefs.h"
#include "UserMetaType.h"
#include "Utils.h"

// NOLINTNEXTLINE(performance-enum-size)
enum { ACTIVITY_ROLE = FilterBarComboBox::UserRole };

/***
****
***/

FilterBarComboBox* FilterBar::createActivityCombo(QStandardItemModel* const model)
{
    auto* c = new FilterBarComboBox{ this };
    auto* delegate = new FilterBarComboBoxDelegate{ this, c };
    c->setItemDelegate(delegate);

    auto const label = [](ShowMode const show_mode) -> std::pair<QString, std::optional<icons::Type>> {
        switch (show_mode) {
        case ShowMode::ShowAll:
            return { tr("All"), std::nullopt };
        case ShowMode::ShowActive:
            return { tr("Active"), icons::Type::TorrentStateActive };
        case ShowMode::ShowDownloading:
            return { tr("Downloading"), icons::Type::TorrentStateDownloading };
        case ShowMode::ShowSeeding:
            return { tr("Seeding"), icons::Type::TorrentStateSeeding };
        case ShowMode::ShowPaused:
            return { tr("Paused"), icons::Type::TorrentStatePaused };
        case ShowMode::ShowFinished:
            return { tr("Seeding complete"), icons::Type::TorrentStateFinished };
        case ShowMode::ShowVerifying:
            return { tr("Verifying"), icons::Type::TorrentStateVerifying };
        case ShowMode::ShowError:
            return { tr("Error"), icons::Type::TorrentStateError };
        }
        return {};
    };

    for (auto const show_mode : tr::app::ShowModes) {
        auto const [text, icon] = label(show_mode);
        auto* const row = icon ? new QStandardItem{ icons::icon(*icon), text } : new QStandardItem{ text };
        row->setData(QVariant::fromValue(show_mode), ACTIVITY_ROLE);
        model->appendRow(row);

        if (show_mode == ShowMode::ShowAll) {
            model->appendRow(new QStandardItem{}); // separator
            FilterBarComboBoxDelegate::setSeparator(model, model->index(model->rowCount() - 1, 0));
        }
    }

    c->setModel(model);
    return c;
}

/***
****
***/

namespace
{

// the tracker combo box's rows: "All", a separator, then a row per site
// NOLINTNEXTLINE(performance-enum-size)
enum { ROW_TOTALS = 0, ROW_SEPARATOR, ROW_FIRST_TRACKER };

void setCount(QStandardItem* const item, int const count)
{
    item->setData(count, FilterBarComboBox::CountRole);
    item->setData(QStringLiteral("%L1").arg(count), FilterBarComboBox::CountStringRole);
}

// none without an `Application`, as in a test
[[nodiscard]] QPixmap findFavicon(std::string_view const sitename)
{
    return trApp != nullptr ? trApp->find_favicon(sitename) : QPixmap{};
}

[[nodiscard]] constexpr int siteRow(size_t const row) noexcept
{
    return ROW_FIRST_TRACKER + static_cast<int>(row);
}

} // namespace

void FilterBar::refreshModeCounts()
{
    auto const& counts = counts_.mode_counts();

    for (int row = 0, n = activity_model_->rowCount(); row < n; ++row) {
        auto* const item = activity_model_->item(row);
        if (auto const mode = item->data(ACTIVITY_ROLE); mode.isValid()) {
            setCount(item, counts[static_cast<size_t>(mode.value<ShowMode>())]);
        }
    }

    setCount(tracker_model_->item(ROW_TOTALS), counts[static_cast<size_t>(ShowMode::ShowAll)]);
}

void FilterBar::insertSite(size_t const row)
{
    auto const& site = counts_.sites()[row];

    auto* const item = new QStandardItem{ Utils::qstringFromUtf8(site.display_name()) };
    item->setData(findFavicon(site.sitename.sv()), Qt::DecorationRole);
    setCount(item, site.count);
    tracker_model_->insertRow(siteRow(row), item);
}

void FilterBar::refreshSiteCount(size_t const row)
{
    setCount(tracker_model_->item(siteRow(row)), counts_.sites()[row].count);
}

void FilterBar::removeSite(size_t const row)
{
    tracker_model_->removeRow(siteRow(row));
}

void FilterBar::refreshFavicons()
{
    auto const& sites = counts_.sites();
    for (size_t row = 0, n = std::size(sites); row < n; ++row) {
        tracker_model_->item(siteRow(row))->setData(findFavicon(sites[row].sitename.sv()), Qt::DecorationRole);
    }
}

void FilterBar::selectSite()
{
    auto const row = counts_.selected_site();

    // Shows "All" for a site that isn't listed yet; the filter keeps it until it is.
    tracker_combo_->setCurrentIndex(row ? siteRow(*row) : ROW_TOTALS);
}

FilterBarComboBox* FilterBar::createTrackerCombo(QStandardItemModel* const model)
{
    auto* c = new FilterBarComboBox{ this };
    auto* delegate = new FilterBarComboBoxDelegate{ this, c };
    c->setItemDelegate(delegate);

    model->appendRow(new QStandardItem{ tr("All") });

    model->appendRow(new QStandardItem{}); // separator
    FilterBarComboBoxDelegate::setSeparator(model, model->index(ROW_SEPARATOR, 0));

    c->setModel(model);
    return c;
}

/***
****
***/

FilterBar::FilterBar(Prefs& prefs, tr::app::TorrentList& torrents, QWidget* parent)
    : QWidget{ parent }
    , prefs_{ prefs }
    , counts_{ torrents, prefs }
    , count_label_{ new QLabel{ tr("&Show:"), this } }
{
    auto* h = new QHBoxLayout{ this };
    h->setContentsMargins(3, 3, 3, 3);

    h->addWidget(count_label_);
    h->addWidget(activity_combo_);
    count_label_->setBuddy(activity_combo_);
    h->addWidget(tracker_combo_);
    h->addStretch();
    h->addWidget(line_edit_, 1);

    line_edit_->setClearButtonEnabled(true);
    line_edit_->setPlaceholderText(tr("Search…"));
    line_edit_->setMaximumWidth(250);
    connect(line_edit_, &QLineEdit::textChanged, this, &FilterBar::onTextChanged);

    // listen for changes from the other players
    connect(&prefs_, qOverload<tr_quark>(&Prefs::changed), this, &FilterBar::refreshPref);
    connect(activity_combo_, qOverload<int>(&QComboBox::currentIndexChanged), this, &FilterBar::onActivityIndexChanged);
    connect(tracker_combo_, qOverload<int>(&QComboBox::currentIndexChanged), this, &FilterBar::onTrackerIndexChanged);
    connect(&text_timer_, &QTimer::timeout, this, &FilterBar::applyText);

    // `Application` reports once per tracker whose favicon it loads, so a new list brings a burst of reports
    favicons_timer_.setSingleShot(true);
    connect(trApp, &Application::faviconsChanged, this, [this] {
        if (!favicons_timer_.isActive()) {
            favicons_timer_.start();
        }
    });
    connect(&favicons_timer_, &QTimer::timeout, this, &FilterBar::refreshFavicons);

    counts_connections_ = {
        counts_.mode_counts_changed.connect_scoped(&FilterBar::refreshModeCounts, this),
        counts_.site_inserted.connect_scoped(&FilterBar::insertSite, this),
        counts_.site_changed.connect_scoped(&FilterBar::refreshSiteCount, this),
        counts_.site_removed.connect_scoped(&FilterBar::removeSite, this),
        counts_.selected_site_changed.connect_scoped(&FilterBar::selectSite, this),
    };

    // initialize our state
    refreshModeCounts();
    for (size_t row = 0, n = std::size(counts_.sites()); row < n; ++row) {
        insertSite(row);
    }
    selectSite();
    refreshPref(TR_KEY_show_mode);
}

/***
****
***/

void FilterBar::clear()
{
    activity_combo_->setCurrentIndex(0);
    tracker_combo_->setCurrentIndex(0);
    line_edit_->clear();
}

/***
****
***/

void FilterBar::refreshPref(tr_quark const key)
{
    // `counts_` follows the tracker pref
    if (key != TR_KEY_show_mode) {
        return;
    }

    auto const show_mode = prefs_.get<ShowMode>(key);
    // match()'s default flags compare the values as strings,
    // and Qt 5 cannot stringify a ShowMode.
    QModelIndexList indices = activity_model_->match(
        activity_model_->index(0, 0),
        ACTIVITY_ROLE,
        QVariant::fromValue(show_mode),
        1,
        Qt::MatchExactly);
    activity_combo_->setCurrentIndex(indices.isEmpty() ? 0 : indices.first().row());
}

void FilterBar::onTextChanged(QString const& str)
{
    // the user probably hit the 'clear' button
    if (str.trimmed().isEmpty()) {
        text_timer_.stop();
        applyText();
        return;
    }

    // the user is probably still typing
    if (!text_timer_.isActive()) {
        text_timer_.setSingleShot(true);
        text_timer_.start(500);
    }
}

void FilterBar::applyText()
{
    prefs_.set(TR_KEY_filter_text, line_edit_->text().trimmed());
}

void FilterBar::onTrackerIndexChanged(int const i)
{
    counts_.select_site(i >= ROW_FIRST_TRACKER ? std::optional{ static_cast<size_t>(i - ROW_FIRST_TRACKER) } : std::nullopt);
}

void FilterBar::onActivityIndexChanged(int const i)
{
    prefs_.set(TR_KEY_show_mode, activity_combo_->itemData(i, ACTIVITY_ROLE).value<ShowMode>());
}
