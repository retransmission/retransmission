// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include <libtransmission/file.h>
#include <libtransmission/lock-file.h>
#include <libtransmission/log.h>
#include <libtransmission/tr-assert.h>
#include <libtransmission/tr-strbuf.h>

#include "libtransmission-app/interop-names.h"
#include "libtransmission-app/interop.h"
#include "libtransmission-app/startup-coordinator.h"

namespace tr::interop
{
namespace
{

enum class StartupDecision : uint8_t {
    Start,
    Delegated,
    Refused,
    Interrupted, // the instance took some torrents, then stopped answering
    NothingToAdd, // an instance was there, but no argument was usable
    Busy,
};

// `ours_canonical`: `config_dir` canonical, which the caller computes once rather than re-resolving per candidate
[[nodiscard]] bool matches(Instance& other, std::string_view const config_dir, std::string_view const ours_canonical)
{
    auto const theirs = other.config_dir();

    // a release too old to have ConfigDir(): take it rather than start a second instance
    if (std::empty(theirs)) {
        return true;
    }

    // when both dirs exist, sees through bind mounts and hard links, which comparing resolved paths doesn't
    if (tr_sys_path_is_same(theirs, config_dir)) {
        return true;
    }

    return canonical_config_dir(theirs) == ours_canonical;
}

// One attempt to hand this launch over. Start means nobody took it.
[[nodiscard]] StartupDecision try_delegate(
    Transport& transport,
    std::string_view const config_dir,
    std::string_view const ours_canonical,
    Intent const intent,
    MetainfoProvider const& metainfos,
    std::string_view const activation_token)
{
    if (intent == Intent::Standalone) {
        return StartupDecision::Start;
    }

    auto const other = transport.find_other_instance();
    if (!other || !matches(*other, config_dir, ours_canonical)) {
        return StartupDecision::Start;
    }

    tr_logAddDebug(fmt::format("handing this launch to {:s}", other->description()));

    // only silence, or an instance that has gone, leaves the launch with us
    switch (intent) {
    case Intent::AddTorrents:
        {
            auto decision = StartupDecision::Start;

            // read the torrents here, not earlier: only now is an instance known to be serving this config dir
            auto const encoded = metainfos();

            // starting would end on the instance's config dir lock, blaming the dir for bad arguments
            if (std::empty(encoded)) {
                return StartupDecision::NothingToAdd;
            }

            for (auto const& metainfo : encoded) {
                switch (other->add_metainfo(metainfo)) {
                case Reply::Yes:
                    if (decision == StartupDecision::Start) {
                        decision = StartupDecision::Delegated;
                    }

                    break;

                case Reply::No:
                    // one refusal decides the launch: a file the user named went nowhere
                    decision = StartupDecision::Refused;
                    break;

                case Reply::Gone:
                    // its config dir lock died with it, so this launch starts with the files;
                    // the new session may re-take what the instance took as a duplicate
                    return StartupDecision::Start;

                case Reply::Unanswered:
                    // silence before any answer proves nothing; a busy instance's config dir lock ends the launch
                    if (decision == StartupDecision::Start) {
                        return StartupDecision::Start;
                    }

                    // the instance is still there, so starting would fail on its config dir lock
                    return StartupDecision::Interrupted;
                }
            }

            return decision;
        }

    case Intent::Present:
        switch (other->present_window(activation_token)) {
        case Reply::Yes:
            return StartupDecision::Delegated;

        case Reply::No:
            return StartupDecision::Refused;

        case Reply::Gone:
        case Reply::Unanswered:
            return StartupDecision::Start;
        }

        break;

    case Intent::Standalone:
        break;
    }

    return StartupDecision::Start;
}

[[nodiscard]] std::optional<int> report_startup_decision(
    StartupDecision const decision,
    Intent const intent,
    std::string_view const config_dir)
{
    switch (decision) {
    case StartupDecision::Delegated:
        if (intent == Intent::Present) {
            fmt::print(stderr, "Already running on '{:s}'; presenting it.\n", config_dir);
        }

        return 0;

    case StartupDecision::Refused:
        fmt::print(stderr, "The client already running on '{:s}' could not do that.\n", config_dir);
        return 1;

    case StartupDecision::Interrupted:
        fmt::print(stderr, "The client running on '{:s}' stopped answering; not every torrent was handed over.\n", config_dir);
        return 1;

    case StartupDecision::NothingToAdd:
        // The metainfo provider already reported each unusable argument.
        return 1;

    case StartupDecision::Busy:
        return report_config_dir_busy(config_dir);

    case StartupDecision::Start:
        break;
    }

    return {};
}

} // namespace

class StartupCoordinator::Impl
{
public:
    Impl(std::string config_dir, std::unique_ptr<Transport> transport)
        : config_dir_{ std::move(config_dir) }
        , ours_canonical_{ canonical_config_dir(config_dir_) }
        , transport_{ std::move(transport) }
        , lock_{ tr_pathbuf{ config_dir_, '/', StartupLockFilename } }
    {
        TR_ASSERT(transport_ != nullptr);

        (void)lock_.try_acquire();
    }

    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

    [[nodiscard]] StartupDecision arbitrate(
        Intent const intent,
        MetainfoProvider const& metainfos,
        std::string_view const activation_token,
        std::chrono::milliseconds const patience)
    {
        using namespace std::chrono_literals;

        // at most once: the retry after the lock wait would re-read files and re-print reports
        auto encoded = std::optional<std::vector<std::string>>{};
        auto const metainfos_once = MetainfoProvider{ [&] {
            if (!encoded) {
                encoded = metainfos ? metainfos() : std::vector<std::string>{};
            }

            return *encoded;
        } };

        auto const delegate = [&] {
            return try_delegate(*transport_, config_dir_, ours_canonical_, intent, metainfos_once, activation_token);
        };

        if (auto const decision = delegate(); decision != StartupDecision::Start) {
            return decision;
        }

        if (lock_.status() != tr_lock_file::Status::Contended) {
            return StartupDecision::Start;
        }

        // another launch releases this lock just after it publishes; wait for that, or for it to exit
        auto const deadline = std::chrono::steady_clock::now() + patience;
        while (!lock_.try_acquire()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return StartupDecision::Busy;
            }

            std::this_thread::sleep_for(50ms);
        }

        // whoever released the lock published first, so give that peer one last chance
        return delegate();
    }

    [[nodiscard]] std::optional<int> delegate(
        Intent const intent,
        MetainfoProvider const& metainfos,
        std::string_view const activation_token,
        std::chrono::milliseconds const patience)
    {
        return report_startup_decision(arbitrate(intent, metainfos, activation_token, patience), intent, config_dir_);
    }

    void publish(Instance& self)
    {
        transport_->publish(self);
        lock_.release();
    }

    void withdraw()
    {
        (void)lock_.try_acquire();
        transport_.reset();
    }

private:
    std::string const config_dir_;
    std::string const ours_canonical_;
    std::unique_ptr<Transport> transport_;
    tr_lock_file lock_;
};

StartupCoordinator::StartupCoordinator(std::string config_dir, std::unique_ptr<Transport> transport)
    : impl_{ std::make_unique<Impl>(std::move(config_dir), std::move(transport)) }
{
}

StartupCoordinator::~StartupCoordinator() = default;

std::optional<int> StartupCoordinator::delegate(
    Intent const intent,
    MetainfoProvider const& metainfos,
    std::string_view const activation_token,
    std::chrono::milliseconds const patience)
{
    return impl_->delegate(intent, metainfos, activation_token, patience);
}

int report_config_dir_busy(std::string_view const config_dir)
{
    fmt::print(stderr, "Another process is already using '{:s}'.\n", config_dir);
    return 1;
}

void StartupCoordinator::publish(Instance& self)
{
    impl_->publish(self);
}

void StartupCoordinator::withdraw()
{
    impl_->withdraw();
}

} // namespace tr::interop
