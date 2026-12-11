// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <cstddef> // size_t
#include <string_view>

#include <sigslot/signal.hpp>

#include <QtCore/QTimer>

#include <QtGui/QStandardItemModel>

#include <QtWidgets/QLineEdit>
#include <QtWidgets/QWidget>

#include <libtransmission/quark.h>

#include <libtransmission-app/filter-counts.h>

#include "Prefs.h"

class QLabel;
class QString;

class FilterBarComboBox;

namespace tr::app
{
class TorrentList;
} // namespace tr::app

class FilterBar : public QWidget
{
    Q_OBJECT

public:
    FilterBar(Prefs& prefs, tr::app::TorrentList& torrents, QWidget* parent = nullptr);
    ~FilterBar() override = default;
    FilterBar(FilterBar&&) = delete;
    FilterBar(FilterBar const&) = delete;
    FilterBar& operator=(FilterBar&&) = delete;
    FilterBar& operator=(FilterBar const&) = delete;

public slots:
    void clear();

private:
    [[nodiscard]] FilterBarComboBox* createTrackerCombo(QStandardItemModel* model);
    [[nodiscard]] FilterBarComboBox* createActivityCombo(QStandardItemModel* model);

    // these mirror `counts_` in the combo boxes
    void refreshModeCounts();
    void insertSite(size_t row);
    void refreshSiteCount(size_t row);
    void removeSite(size_t row);
    void refreshFavicon(std::string_view sitename);
    void selectSite();

    Prefs& prefs_;
    tr::app::FilterCounts counts_;

    QStandardItemModel* const activity_model_ = new QStandardItemModel{ this };
    QStandardItemModel* const tracker_model_ = new QStandardItemModel{ this };

    QLabel* const count_label_ = {};
    FilterBarComboBox* const activity_combo_ = createActivityCombo(activity_model_);
    FilterBarComboBox* const tracker_combo_ = createTrackerCombo(tracker_model_);
    QLineEdit* const line_edit_ = new QLineEdit{ this };

    QTimer text_timer_;

    std::array<sigslot::scoped_connection, 5U> counts_connections_;
    sigslot::scoped_connection favicon_connection_;

private slots:
    void refreshPref(tr_quark key);
    void applyText();
    void onActivityIndexChanged(int index);
    void onTextChanged(QString const& str);
    void onTrackerIndexChanged(int index);
};
