// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "Timer.h"

#include <libtransmission-app/toolkit.h>

#include <functional>
#include <memory>
#include <string>
#include <string_view>

class GtkToolkit final : public tr::app::Toolkit
{
public:
    void run_on_ui_thread(std::function<void()> fn) override;

    [[nodiscard]] GlibTimerMaker& timer_maker() noexcept override
    {
        return timer_maker_;
    }

    [[nodiscard]] std::unique_ptr<tr::app::DirMonitor> monitor_dir(std::string_view dirname, std::function<void()> on_change)
        override;

    [[nodiscard]] bool trash(std::string_view path, std::string& why) override;

private:
    GlibTimerMaker timer_maker_;
};
