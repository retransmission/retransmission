// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <memory>

#include <sigslot/signal.hpp>

#include <QtCore/QString>

#include <QtWidgets/QLabel>

#include <libtransmission-app/free-space.h>

namespace tr::app
{
class Session;
} // namespace tr::app

class FreeSpaceLabel : public QLabel
{
    Q_OBJECT

public:
    explicit FreeSpaceLabel(QWidget* parent = nullptr);
    ~FreeSpaceLabel() override = default;
    FreeSpaceLabel(FreeSpaceLabel&&) = delete;
    FreeSpaceLabel(FreeSpaceLabel const&) = delete;
    FreeSpaceLabel& operator=(FreeSpaceLabel&&) = delete;
    FreeSpaceLabel& operator=(FreeSpaceLabel const&) = delete;

    // once, before `setPath()`
    void setSession(tr::app::Session& session);
    void setPath(QString const& path);

private:
    void refresh();

    std::unique_ptr<tr::app::FreeSpace> free_space_; // from `setSession()`
    sigslot::scoped_connection changed_connection_;
};
