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

#include <libtransmission-app/display-modes.h>
#include <libtransmission-app/filter-counts.h>
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/torrent-list.h>

#include "Application.h"
#include "FilterBarComboBox.h"
#include "FilterBarComboBoxDelegate.h"
#include "IconCache.h"
#include "NativeIcon.h"
#include "Utils.h"

using tr::app::FilterCounts;
using tr::app::ShowMode;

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

    for (auto const show_mode : FilterCounts::ModeRows) {
        if (!show_mode) {
            model->appendRow(new QStandardItem{});
            FilterBarComboBoxDelegate::setSeparator(model, model->index(model->rowCount() - 1, 0));
            continue;
        }

        auto const [text, icon] = label(*show_mode);
        model->appendRow(icon ? new QStandardItem{ icons::icon(*icon), text } : new QStandardItem{ text });
    }

    c->setModel(model);
    return c;
}

/***
****
***/

namespace
{

void setCount(QStandardItem* const item, int const count)
{
    item->setData(count, FilterBarComboBox::CountRole);
    item->setData(QStringLiteral("%L1").arg(count), FilterBarComboBox::CountStringRole);
}

// none without an `Application`, as in a test
[[nodiscard]] QPixmap findFavicon(std::string_view const sitename)
{
    return trApp != nullptr ? trApp->favicon_cache().find(sitename) : QPixmap{};
}

} // namespace

void FilterBar::refreshModeCounts()
{
    auto const& counts = counts_.mode_counts();

    for (size_t row = 0; row < std::size(FilterCounts::ModeRows); ++row) {
        if (auto const mode = FilterCounts::ModeRows[row]) {
            setCount(activity_model_->item(static_cast<int>(row)), counts[static_cast<size_t>(*mode)]);
        }
    }

    setCount(tracker_model_->item(FilterCounts::AllRow), counts[static_cast<size_t>(ShowMode::ShowAll)]);
}

void FilterBar::insertSite(size_t const row)
{
    auto const& site = counts_.sites()[row];

    auto* const item = new QStandardItem{ Utils::qstringFromUtf8(site.display_name()) };
    item->setData(findFavicon(site.sitename.sv()), Qt::DecorationRole);
    setCount(item, site.count);
    tracker_model_->insertRow(FilterCounts::tracker_row(row), item);
}

void FilterBar::refreshSiteCount(size_t const row)
{
    setCount(tracker_model_->item(FilterCounts::tracker_row(row)), counts_.sites()[row].count);
}

void FilterBar::removeSite(size_t const row)
{
    tracker_model_->removeRow(FilterCounts::tracker_row(row));
}

void FilterBar::refreshFavicon(std::string_view const sitename)
{
    if (auto const row = counts_.site_row(sitename); row) {
        tracker_model_->item(FilterCounts::tracker_row(*row))->setData(findFavicon(sitename), Qt::DecorationRole);
    }
}

void FilterBar::selectSite()
{
    tracker_combo_->setCurrentIndex(counts_.selected_tracker_row());
}

void FilterBar::selectMode()
{
    activity_combo_->setCurrentIndex(counts_.selected_mode_row());
}

void FilterBar::refreshText()
{
    line_edit_->setText(Utils::qstringFromUtf8(counts_.text()));
}

FilterBarComboBox* FilterBar::createTrackerCombo(QStandardItemModel* const model)
{
    auto* c = new FilterBarComboBox{ this };
    auto* delegate = new FilterBarComboBoxDelegate{ this, c };
    c->setItemDelegate(delegate);

    model->appendRow(new QStandardItem{ tr("All") });

    model->appendRow(new QStandardItem{}); // separator
    FilterBarComboBoxDelegate::setSeparator(model, model->index(model->rowCount() - 1, 0));

    c->setModel(model);
    return c;
}

/***
****
***/

FilterBar::FilterBar(tr::app::Prefs& prefs, tr::app::TorrentList& torrents, QWidget* parent)
    : QWidget{ parent }
    , counts_{ torrents, prefs, timer_maker_ }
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
    connect(line_edit_, &QLineEdit::textChanged, this, [this](QString const& text) { counts_.set_text(text.toStdString()); });
    connect(activity_combo_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int const row) {
        counts_.select_mode_row(row);
    });
    connect(tracker_combo_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int const row) {
        counts_.select_tracker_row(row);
    });

    if (trApp != nullptr) {
        favicon_connection_ = trApp->favicon_cache().site_answered.connect_scoped(&FilterBar::refreshFavicon, this);
    }

    counts_connections_ = {
        counts_.mode_counts_changed.connect_scoped(&FilterBar::refreshModeCounts, this),
        counts_.site_inserted.connect_scoped(&FilterBar::insertSite, this),
        counts_.site_changed.connect_scoped(&FilterBar::refreshSiteCount, this),
        counts_.site_removed.connect_scoped(&FilterBar::removeSite, this),
        counts_.selected_site_changed.connect_scoped(&FilterBar::selectSite, this),
        counts_.selected_mode_changed.connect_scoped(&FilterBar::selectMode, this),
        counts_.text_changed.connect_scoped(&FilterBar::refreshText, this),
    };

    // initialize our state
    refreshModeCounts();
    for (size_t row = 0, n = std::size(counts_.sites()); row < n; ++row) {
        insertSite(row);
    }
    selectSite();
    selectMode();
}

/***
****
***/

void FilterBar::clear()
{
    counts_.clear_filters();
}
