// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <array>
#include <cstddef> // size_t
#include <cstdint> // uint64_t
#include <memory>
#include <utility> // for std::move()
#include <vector>

#include "libtransmission/indexed-list.h"
#include "libtransmission/types.h"
#include "libtransmission/values.h"

class tr_peerIo;
struct tr_bandwidth;

namespace tr::detail
{
// For tests. Whether `bandwidth` is in its parent's allocation list.
[[nodiscard]] bool tr_bandwidthIsLinked(tr_bandwidth const& bandwidth) noexcept;

// For tests. How many children are in `bandwidth`'s allocation list.
[[nodiscard]] size_t tr_bandwidthLinkedChildCount(tr_bandwidth const& bandwidth) noexcept;
} // namespace tr::detail

/**
 * @addtogroup networked_io Networked IO
 * @{
 */

struct tr_bandwidth_limits {
    tr::Values::Speed up_limit;
    tr::Values::Speed down_limit;
    bool up_limited = false;
    bool down_limited = false;
};

/**
 * `tr_bandwidth` is an object for measuring and constraining bandwidth speeds.
 *
 * `tr_bandwidth` objects can be "stacked" so that a peer can be made to obey
 * multiple constraints (for example, obeying the global speed limit and a
 * per-torrent speed limit).
 *
 * HIERARCHY
 *
 *   Transmission's bandwidth hierarchy is a tree.
 *   At the top is the global bandwidth object owned by `tr_session`.
 *   Its children are per-torrent bandwidth objects owned by `tr_torrent`.
 *   Underneath those are per-peer bandwidth objects owned by `tr_peer`.
 *
 *   `tr_session` also owns a `tr_handshake`'s bandwidths, so that the handshake
 *   I/O can be counted in the global raw totals. When the handshake is done,
 *   the bandwidth's ownership passes to a `tr_peer`.
 *
 * MEASURING
 *
 *   When you ask a bandwidth object for its speed, it gives the speed of the
 *   subtree underneath it as well. So you can get Transmission's overall
 *   speed by querying `tr_session`'s bandwidth, per-torrent speeds by asking
 *   `tr_torrent`'s bandwidth, and per-peer speeds by asking `tr_peer`'s bandwidth.
 *
 * CONSTRAINING
 *
 *   Call `tr_bandwidth::allocate()` periodically. `tr_bandwidth` knows its current
 *   speed and will decide how many bytes to make available over the
 *   user-specified period to reach the user-specified desired speed.
 *   If appropriate, it notifies its peer-ios that new bandwidth is available.
 *
 *   `tr_bandwidth::allocate()` operates on the `tr_bandwidth` subtree, so usually
 *   you'll only need to invoke it for the top-level `tr_session` bandwidth.
 *
 *   The peer-ios all have a pointer to their associated `tr_bandwidth` object,
 *   and call `tr_bandwidth::clamp()` before performing I/O to see how much
 *   bandwidth they can safely use.
 */
struct tr_bandwidth {
private:
    using Speed = tr::Values::Speed;

    static constexpr auto HistoryMSec = 2000U;
    static constexpr auto GranularityMSec = 250U;
    static constexpr auto HistorySize = HistoryMSec / GranularityMSec;

public:
    explicit tr_bandwidth(tr_bandwidth* parent, bool is_group = false);

    explicit tr_bandwidth(bool is_group = false)
        : tr_bandwidth{ nullptr, is_group }
    {
    }

    ~tr_bandwidth() noexcept
    {
        deparent();
    }

    tr_bandwidth& operator=(tr_bandwidth&&) = delete;
    tr_bandwidth& operator=(tr_bandwidth) = delete;
    tr_bandwidth(tr_bandwidth&&) = delete;
    tr_bandwidth(tr_bandwidth&) = delete;

    /**
     * @brief Sets the peer. nullptr is allowed.
     */
    void set_peer(std::weak_ptr<tr_peerIo> peer)
    {
        peer_ = std::move(peer);
        set_active(!peer_.expired());
    }

    /**
     * @brief Marks whether this node directly needs periodic allocation
     * (e.g. an active webseed or a node attached to a peer-io).
     * Nodes with no active state and no linked children stay out of their
     * parent's allocation list while keeping their parent pointer intact.
     */
    void set_active(bool active);

    /**
     * @brief Notify the bandwidth object that some of its allocated bandwidth has been consumed.
     * This is is usually invoked by the peer-io after a read or write.
     */
    void notify_bandwidth_consumed(tr_direction dir, size_t byte_count, bool is_piece_data, uint64_t now);

    /**
     * @brief allocate the next `period_msec`'s worth of bandwidth for the peer-ios to consume
     */
    void allocate(uint64_t period_msec);

    void set_parent(tr_bandwidth* new_parent);

    [[nodiscard]] constexpr auto get_priority() const noexcept
    {
        return priority_;
    }

    constexpr void set_priority(tr_priority_t prio) noexcept
    {
        priority_ = prio;
    }

    /**
     * @brief clamps `byte_count` down to a number that this bandwidth will allow to be consumed
     */
    [[nodiscard]] size_t clamp(tr_direction dir, size_t byte_count) const noexcept;

    /** @brief Get the raw total of bytes read or sent by this bandwidth subtree. */
    [[nodiscard]] auto get_raw_speed(uint64_t const now, tr_direction const dir) const
    {
        return get_speed(band_[static_cast<uint8_t>(dir)].raw_, HistoryMSec, now);
    }

    /** @brief Get the number of piece data bytes read or sent by this bandwidth subtree. */
    [[nodiscard]] auto get_piece_speed(uint64_t const now, tr_direction const dir) const
    {
        return get_speed(band_[static_cast<uint8_t>(dir)].piece_, HistoryMSec, now);
    }

    /**
     * @brief Set the desired speed for this bandwidth subtree.
     * @see `tr_bandwidth::allocate`
     * @see `tr_bandwidth::getDesiredSpeed`
     */
    constexpr bool set_desired_speed(tr_direction const dir, Speed const desired_speed) noexcept
    {
        auto& band = band_[static_cast<uint8_t>(dir)];
        auto const did_change = desired_speed != band.desired_speed_;
        band.desired_speed_ = desired_speed;
        if (did_change && !is_linked()) {
            band.allocate_gen_ = 0U;
        }
        return did_change;
    }

    /**
     * @brief Get the desired speed for the bandwidth subtree.
     * @see `tr_bandwidth::setDesiredSpeed`
     */
    [[nodiscard]] constexpr auto get_desired_speed(tr_direction dir) const noexcept
    {
        return band_[static_cast<uint8_t>(dir)].desired_speed_;
    }

    [[nodiscard]] bool is_maxed_out(tr_direction dir, uint64_t now_msec) const noexcept
    {
        if (!is_limited(dir)) {
            return false;
        }

        auto const got = get_raw_speed(now_msec, dir);
        auto const want = get_desired_speed(dir);
        return got >= want;
    }

    /**
     * @brief Set whether or not this bandwidth should throttle its peer-io's speeds
     */
    constexpr bool set_limited(tr_direction const dir, bool const is_limited) noexcept
    {
        auto& band = band_[static_cast<uint8_t>(dir)];
        auto const did_change = is_limited != band.is_limited_;
        band.is_limited_ = is_limited;
        if (did_change && !is_linked()) {
            band.allocate_gen_ = 0U;
        }
        return did_change;
    }

    /**
     * @return nonzero if this bandwidth throttles its peer-ios speeds
     */
    [[nodiscard]] constexpr bool is_limited(tr_direction dir) const noexcept
    {
        return band_[static_cast<uint8_t>(dir)].is_limited_;
    }

    /**
     * Almost all the time we do want to honor a parents' bandwidth cap, so that
     * (for example) a peer is constrained by a per-torrent cap and the global cap.
     * But when we set a torrent's speed mode to `TR_SPEEDLIMIT_UNLIMITED`, then
     * in that particular case we want to ignore the global speed limit...
     */
    constexpr bool honor_parent_limits(tr_direction direction, bool is_enabled) noexcept
    {
        auto& value = band_[static_cast<uint8_t>(direction)].honor_parent_limits_;
        auto const did_change = is_enabled != value;
        value = is_enabled;
        return did_change;
    }

    [[nodiscard]] constexpr bool are_parent_limits_honored(tr_direction direction) const noexcept
    {
        return band_[static_cast<uint8_t>(direction)].honor_parent_limits_;
    }

    [[nodiscard]] tr_bandwidth_limits get_limits() const;

    void set_limits(tr_bandwidth_limits const& limits);

private:
    friend bool tr::detail::tr_bandwidthIsLinked(tr_bandwidth const& bandwidth) noexcept;
    friend size_t tr::detail::tr_bandwidthLinkedChildCount(tr_bandwidth const& bandwidth) noexcept;

    struct RateControl {
        std::array<uint64_t, HistorySize> date_;
        std::array<size_t, HistorySize> size_;
        uint64_t cache_time_;
        Speed cache_val_;
        size_t newest_;
    };

    struct Band {
        RateControl raw_;
        RateControl piece_;
        size_t bytes_left_;
        uint64_t allocate_gen_ = 0U;
        Speed desired_speed_;
        bool is_limited_ = false;
        bool honor_parent_limits_ = true;
    };

    [[nodiscard]] static Speed get_speed(RateControl& r, unsigned int interval_msec, uint64_t now);

    [[nodiscard]] constexpr auto* parent() noexcept
    {
        return parent_;
    }

    [[nodiscard]] constexpr bool is_linked() const noexcept
    {
        return parent_list_index_ != tr::NoListIndex;
    }

    [[nodiscard]] constexpr bool should_link_to_parent() const noexcept
    {
        return parent_ != nullptr && (is_active_ || !std::empty(children_));
    }

    [[nodiscard]] constexpr tr_bandwidth const* root_bandwidth() const noexcept
    {
        auto const* root = this;
        while (root->parent_ != nullptr) {
            root = root->parent_;
        }
        return root;
    }

    [[nodiscard]] static constexpr size_t budget_for_period(Speed const desired_speed, uint64_t const period_msec) noexcept
    {
        return desired_speed.base_quantity() * period_msec / 1000U;
    }

    void refill_direction(tr_direction dir, uint64_t period_msec, uint64_t root_gen) const noexcept;

    void sync_direction_from_root(tr_direction dir) const noexcept;

    void sync_subtree_from_root() noexcept;

    void link_to_parent();

    void unlink_from_parent() noexcept;

    void deparent() noexcept;

    static void notify_bandwidth_consumed_bytes(uint64_t now, RateControl& r, size_t size) noexcept;

    static void phase_one(std::vector<tr_peerIo*>& peers, tr_direction dir);

    void allocate_bandwidth(
        tr_priority_t parent_priority,
        uint64_t period_msec,
        uint64_t allocate_gen,
        std::vector<std::shared_ptr<tr_peerIo>>& peer_pool);

    mutable std::array<Band, 2> band_ = {};
    // The children that allocate() visits, and where this is in the parent's.
    std::vector<tr_bandwidth*> children_;
    size_t parent_list_index_ = tr::NoListIndex;

    tr_bandwidth* parent_ = nullptr;
    std::weak_ptr<tr_peerIo> peer_;
    uint64_t root_allocate_gen_ = 0U;
    uint64_t period_msec_ = 0U;
    tr_priority_t priority_;
    bool is_active_ = false;
};

/* @} */

[[nodiscard]] constexpr auto tr_isPriority(tr_priority_t p) noexcept
{
    return p == TR_PRI_LOW || p == TR_PRI_NORMAL || p == TR_PRI_HIGH;
}
