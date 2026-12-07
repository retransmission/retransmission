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
    , reconnected_connection_{ session.reconnected.connect_scoped([this] { ask_anew(); }) }
    , stopped_connection_{ session.stopped.connect_scoped([this] { on_stopped(); }) }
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
    auto const next_status = !std::empty(path_) && session_.is_started() ? Status::Asking : Status::Idle;
    auto const did_change = status_ != next_status || bytes_ != 0U;
    status_ = next_status;
    bytes_ = 0U;
    ask();
    if (did_change) {
        changed();
    }
}

void FreeSpace::on_stopped()
{
    cancel();
    set_state(Status::Idle, 0U);
}

void FreeSpace::cancel()
{
    timer_->stop();
    request_ = std::make_shared<std::monostate const>();
}

void FreeSpace::ask()
{
    cancel();

    if (std::empty(path_) || !session_.is_started()) {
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
            auto const bytes = result != nullptr ? result->value_if<uint64_t>(TR_KEY_size_bytes) : std::nullopt;
            on_answer(bytes);
        });
}

void FreeSpace::on_answer(std::optional<uint64_t> const bytes)
{
    timer_->start_single_shot(Interval);
    set_state(bytes ? Status::Known : Status::Failed, bytes.value_or(0U));
}

void FreeSpace::set_state(Status const status, uint64_t const bytes)
{
    if (status_ != status || bytes_ != bytes) {
        status_ = status;
        bytes_ = bytes;
        changed();
    }
}

} // namespace tr::app
