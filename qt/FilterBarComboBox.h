// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <QtWidgets/QComboBox>

class FilterBarComboBox : public QComboBox
{
    Q_OBJECT

public:
    // NOLINTNEXTLINE(performance-enum-size)
    enum { CountStringRole = Qt::UserRole + 1 };

    explicit FilterBarComboBox(QWidget* parent = nullptr);

    [[nodiscard]] QSize minimumSizeHint() const override;
    [[nodiscard]] QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* e) override;

private:
    class Delegate;

    // between the icon, the text and the count
    [[nodiscard]] int hSpacing() const;
    [[nodiscard]] QSize calculateSize(QSize const& text_size, QSize const& count_size) const;
};
