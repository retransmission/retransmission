// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/free-space.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant> // std::monostate

#include "libtransmission/quark.h"
#include "libtransmission/timer.h"
#include "libtransmission/variant.h"

#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session.h"

namespace tr::app
{

FreeSpace::FreeSpace(Session& session, tr::TimerMaker& timer_maker)
    : session_{ session }
    , timer_{ timer_maker.create([this] { ask(); }) }
    , source_changed_connection_{ session.source_changed.connect_scoped([this] { ask_anew(); }) }
    , stopped_connection_{ session.stopped.connect_scoped([this] { cancel(); }) }
{
}

void FreeSpace::set_path(std::string_view const path)
{
    if (path_ != path) {
        path_ = path;
        ask_anew();
    }
}

void FreeSpace::ask_anew()
{
    set_state(std::empty(path_) ? Status::Idle : Status::Asking, 0);
    ask();
}

void FreeSpace::cancel()
{
    timer_->stop();
    request_ = std::make_shared<std::monostate const>();
}

void FreeSpace::ask()
{
    cancel();

    if (std::empty(path_)) {
        return;
    }

    auto params = tr_variant::Map{ 1U };
    params.try_emplace(TR_KEY_path, path_);
    session_.send(
        TR_KEY_free_space,
        std::move(params),
        [this, request = std::weak_ptr<std::monostate const>{ request_ }](RpcResponse const& response) {
            if (request.expired()) {
                return;
            }

            auto const* const result = response.result_map();
            auto bytes = result != nullptr ? result->value_if<int64_t>(TR_KEY_size_bytes) : std::nullopt;
            if (bytes && *bytes < 0) {
                bytes.reset(); // the session's answer for a path it can't measure
            }
            on_answer(bytes);
        });
}

void FreeSpace::on_answer(std::optional<int64_t> const bytes)
{
    set_state(bytes ? Status::Known : Status::Failed, bytes.value_or(0));
    timer_->start_single_shot(Interval);
}

void FreeSpace::set_state(Status const status, int64_t const bytes)
{
    if (status_ != status || bytes_ != bytes) {
        status_ = status;
        bytes_ = bytes;
        changed();
    }
}

} // namespace tr::app
