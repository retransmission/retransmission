// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <QtWidgets/QItemDelegate>

class FilterBarComboBox;

class FilterBarComboBoxDelegate : public QItemDelegate
{
    Q_OBJECT

public:
    FilterBarComboBoxDelegate(QObject* parent, FilterBarComboBox* combo);

    void paint(QPainter* painter, QStyleOptionViewItem const& option, QModelIndex const& index) const override;
    [[nodiscard]] QSize sizeHint(QStyleOptionViewItem const& option, QModelIndex const& index) const override;

private:
    FilterBarComboBox* const combo_ = {};
};
