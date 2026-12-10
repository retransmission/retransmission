// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <QtCore/QObject>

#include <libtransmission-app/toolkit.h>

#include "Timer.h"

class QtToolkit final : public tr::app::Toolkit
{
public:
    void run_on_ui_thread(std::function<void()> fn) override;

    [[nodiscard]] QtTimerMaker& timer_maker() noexcept override
    {
        return timer_maker_;
    }

    [[nodiscard]] std::unique_ptr<tr::app::DirMonitor> monitor_dir(std::string_view dirname, std::function<void()> on_change)
        override;

    [[nodiscard]] bool trash(std::string_view path, std::string& why) override;

private:
    QObject context_; // drops the functions queued on it
    QtTimerMaker timer_maker_;
};
