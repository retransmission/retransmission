// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <libtransmission/lock-file.h>

#include "libtransmission-app/interop.h" // Instance, Intent, Transport

namespace tr::interop
{

// The launch's torrent arguments in wire form (encode_metainfo_args()). Called at most once,
// and only when an instance will take them, so a lone launch reads no torrent file.
using MetainfoProvider = std::function<std::vector<std::string>()>;

// Holds the startup lock between delegation and publication; not the session's config dir lock.
class StartupCoordinator
{
public:
    // `config_dir` must already exist, as launch_config_dir() leaves it: a lock file needs its dir.
    StartupCoordinator(std::string config_dir, std::unique_ptr<Transport> transport);
    StartupCoordinator(StartupCoordinator&&) = delete;
    StartupCoordinator(StartupCoordinator const&) = delete;
    StartupCoordinator& operator=(StartupCoordinator&&) = delete;
    StartupCoordinator& operator=(StartupCoordinator const&) = delete;
    ~StartupCoordinator() = default;

    // an exit code when this launch must end, e.g. once another instance took it; nullopt to keep starting
    [[nodiscard]] std::optional<int> delegate(
        Intent intent,
        MetainfoProvider const& metainfos,
        std::string_view activation_token = {},
        std::chrono::milliseconds patience = std::chrono::minutes{ 2 });

    // Makes `self` reachable, then releases the startup lock.
    // `self` must outlive this coordinator. Destroying the coordinator stops the transport answering.
    void publish(Instance& self);

    // For an instance on its way out, which holds its config dir lock until it exits: stops answering
    // and holds the startup lock until then, so a new launch waits for this process to exit, then starts,
    // unless its `patience` runs out first.
    void withdraw();

private:
    std::string const config_dir_;
    std::unique_ptr<Transport> transport_;
    tr_lock_file lock_;
};

// Tells the user that a process this launch can't delegate to holds the dir. Returns the exit code.
[[nodiscard]] int report_config_dir_busy(std::string_view config_dir);

} // namespace tr::interop
