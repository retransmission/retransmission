// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <QtWidgets/QListView>

class TorrentView : public QListView
{
    Q_OBJECT

public:
    explicit TorrentView(QWidget* parent = nullptr);

    void setHeaderText(QString const& text);

signals:
    void headerDoubleClicked();

protected:
    void updateGeometries() override;

private:
    class HeaderWidget;

    HeaderWidget* const header_widget_ = {};
    bool updating_geometries_ = false;
};
