// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef LIBTRANSMISSION_WATCHDIR_MODULE
#error only the wathcdir module should #include this header.
#endif

#include <chrono>
#include <cstdint>
#include <ctime>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "libtransmission/error.h"
#include "libtransmission/timer.h"
#include "libtransmission/watchdir.h"

namespace tr::impl
{
// base class for concrete tr_watchdirs
class BaseWatchdir : public Watchdir
{
public:
    BaseWatchdir(std::string_view dirname, Callback callback, TimerMaker& timer_maker, NameFilter filter = {})
        : dirname_{ dirname }
        , callback_{ std::move(callback) }
        , filter_{ std::move(filter) }
        , retry_timer_{ timer_maker.create([this] { onRetryTimer(); }) }
    {
    }

    ~BaseWatchdir() override = default;

    BaseWatchdir(BaseWatchdir&&) = delete;
    BaseWatchdir(BaseWatchdir const&) = delete;
    BaseWatchdir& operator=(BaseWatchdir&&) = delete;
    BaseWatchdir& operator=(BaseWatchdir const&) = delete;

    [[nodiscard]] std::string_view dirname() const noexcept override
    {
        return dirname_;
    }

    void rescan() override
    {
        scan();
    }

protected:
    // Offers the callback each new file, and each one it couldn't use that has changed since.
    // Forgets the files that have left.
    void scan();
    void processFile(std::string_view basename, bool is_retry = false);

    // For a file that has left the directory, so that a later file of that name is offered again.
    void forgetFile(std::string_view basename);

    // For the `errno` of a failed call that sets up a native watch.
    void logWatchError(int error_code) const;

private:
    static constexpr auto RetryInterval = std::chrono::seconds{ 5 };

    // how many retries in a row may find a file unchanged before the next one waits for a change
    static constexpr auto MaxRetries = 3;

    using Stamp = std::pair<time_t, uint64_t>; // a file's `last_changed_at` and size

    // a file that the callback couldn't use, or that can't be read
    struct Pending {
        Stamp stamp; // `Stamp{}` if it can't be read
        int n_retries = 0; // since `stamp` changed
    };

    void onRetryTimer();

    std::string const dirname_;
    Callback const callback_;
    NameFilter const filter_;
    std::unique_ptr<Timer> const retry_timer_;

    std::map<std::string, Pending, std::less<>> pending_;
    std::set<std::string, std::less<>> handled_;
    tr_error::code_t scan_error_code_ = {};
};

} // namespace tr::impl
