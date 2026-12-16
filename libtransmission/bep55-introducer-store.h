// This file Copyright © Mnemosyne LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosyne LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <algorithm>
#include <cstddef>
#include <ctime>
#include <optional>
#include <vector>

#include "libtransmission/net.h"
#include "libtransmission/utils.h"

namespace bep55
{

// Bounded per-swarm store tracking which connected peer advertised a target via PEX.
// Maps target endpoint -> { advertising peer socket address, time recorded }.
// Used to find a relay candidate when a direct connection fails.
class HolepunchIntroducerStore
{
public:
    struct Entry {
        tr_socket_address target;
        tr_socket_address introducer;
        time_t recorded_at = 0;
    };

    void record(tr_socket_address const& target, tr_socket_address const& introducer)
    {
        auto const entry = Entry{ .target = target, .introducer = introducer, .recorded_at = tr_time() };

        if (auto const it = std::ranges::find(store_, target, &Entry::target); it != std::end(store_)) {
            *it = entry;
        } else if (std::size(store_) < MaxSize) {
            store_.push_back(entry);
        } else {
            *std::ranges::min_element(store_, {}, &Entry::recorded_at) = entry;
        }
    }

    [[nodiscard]] std::optional<tr_socket_address> find_introducer(tr_socket_address const& target) const noexcept
    {
        auto const cutoff = tr_time() - MaxAgeSecs;

        if (auto const it = std::ranges::find(store_, target, &Entry::target);
            it != std::end(store_) && it->recorded_at >= cutoff) {
            return it->introducer;
        }
        return std::nullopt;
    }

    static auto constexpr MaxSize = size_t{ 256 };
    static auto constexpr MaxAgeSecs = time_t{ 300 }; // 5 minutes

private:
    // Empty, and so unallocated, until the swarm's first PEX message;
    // full, it is a single buffer.
    std::vector<Entry> store_;
};

} // namespace bep55
