// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

#include <libtransmission/utils-ev.h>
#include <libtransmission/variant.h>

struct tr_error;
struct tr_session;

class tr_daemon
{
public:
    [[nodiscard]] bool spawn(bool foreground, int* exit_code, tr_error& error);
    [[nodiscard]] bool init(int argc, char const* const* argv, bool* foreground, int* ret);
    void handle_error(tr_error const& /*error*/) const;
    [[nodiscard]] int start(bool foreground);
    void periodic_update();
    void reconfigure();

    // Has the thread that runs start() call reconfigure(). Safe to call from any thread.
    void reconfigure_soon() noexcept
    {
        reload_pending_ = true;
    }

    void stop();

private:
    tr::evhelpers::evbase_unique_ptr ev_base_;
#ifdef HAVE_SYS_SIGNALFD_H
    int sigfd_ = -1;
#endif /* HAVE_SYS_SIGNALFD_H */
    std::vector<tr::evhelpers::event_unique_ptr> sig_evs_;
    std::atomic<bool> reload_pending_ = false;
    std::string config_dir_;
    tr::Settings settings_;
    tr_session* my_session_ = nullptr;
    char const* log_file_name_ = nullptr;
    FILE* log_stream_ = nullptr;

    [[nodiscard]] bool parse_args(int argc, char const* const* argv, bool* dump_settings, bool* foreground, int* exit_code);
    bool reopen_log_file(char const* filename);
    [[nodiscard]] bool setup_signals();
    void cleanup_signals();
    void report_status();
};
