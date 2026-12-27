// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <compare>
#include <cstddef> // size_t
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "libtransmission/shared-string.h"
#include "libtransmission/types.h"
#include "libtransmission/variant.h"
#include "libtransmission/web-utils.h"

struct tr_url_parsed_t;

class tr_announce_list
{
public:
    struct tracker_info {
        tr::shared_string announce;
        tr::shared_string scrape;
        tr_url_parsed_t announce_parsed;
        tr_tracker_tier_t tier = 0;
        tr_tracker_id_t id = 0;

        [[nodiscard]] auto operator<=>(tracker_info const& that) const noexcept
        {
            if (auto const res = this->tier <=> that.tier; res != 0) {
                return res;
            }

            return this->announce <=> that.announce;
        }

        [[nodiscard]] bool operator==(tracker_info const& that) const noexcept
        {
            return (*this <=> that) == 0;
        }
    };

private:
    using trackers_t = std::vector<tracker_info>;

public:
    [[nodiscard]] constexpr auto begin() const noexcept
    {
        return std::begin(trackers_);
    }

    [[nodiscard]] constexpr auto end() const noexcept
    {
        return std::end(trackers_);
    }

    [[nodiscard]] constexpr bool empty() const noexcept
    {
        return std::empty(trackers_);
    }

    [[nodiscard]] constexpr size_t size() const noexcept
    {
        return std::size(trackers_);
    }

    [[nodiscard]] constexpr tracker_info const& at(size_t i) const
    {
        return trackers_.at(i);
    }

    [[nodiscard]] tr_tracker_tier_t nextTier() const;

    [[nodiscard]] constexpr bool operator==(tr_announce_list const& that) const
    {
        return trackers_ == that.trackers_;
    }

    void add_to_map(tr_variant::Map& setme) const;

    bool add(std::string_view announce_url)
    {
        return add(announce_url, this->nextTier());
    }

    bool add(std::string_view announce_url, tr_tracker_tier_t tier);
    void add(tr_announce_list const& src);
    bool remove(std::string_view announce_url);
    bool remove(tr_tracker_id_t id);
    bool replace(tr_tracker_id_t id, std::string_view announce_url_sv);

    constexpr void clear()
    {
        trackers_.clear();
    }

    // The first line of a text that `parse()` can't take.
    struct ParseError {
        enum class Kind : uint8_t {
            NotATracker, // not a URL that a tracker announces on
            Duplicate, // the same tracker as an earlier line
        };

        size_t line = 0U; // counted from 1
        Kind kind = Kind::NotATracker;
        std::string url; // the line, without its surrounding whitespace
        size_t offset = 0U; // where `url` starts in the parsed text, in bytes

        [[nodiscard]] constexpr bool operator==(ParseError const&) const noexcept = default;
    };

    /**
     * Populate the announce list from a text string.
     * - One announce URL per line
     * - Blank line denotes a new tier
     * On a line it can't take, it leaves the list as it was, names that line in `error`, and returns false.
     */
    bool parse(std::string_view text, ParseError* error = nullptr);

    // Like parse(), skipping lines it can't add (e.g. unsupported protocols in published lists).
    // If `max_trackers` is set and the list exceeds it, leaves the list unchanged and returns false.
    bool parse_lenient(std::string_view text, std::optional<size_t> max_trackers = std::nullopt);
    [[nodiscard]] std::string to_string() const;

    [[nodiscard]] static std::optional<std::string> announce_to_scrape(std::string_view announce);

private:
    bool parse_impl(std::string_view text, ParseError* error, bool skip_unaddable, std::optional<size_t> max_trackers);

    [[nodiscard]] tr_variant to_tiers_variant() const;

    [[nodiscard]] tr_tracker_tier_t get_tier(tr_tracker_tier_t tier, tr_url_parsed_t const& announce) const;

    [[nodiscard]] bool can_add(tr_url_parsed_t const& announce) const noexcept;
    [[nodiscard]] std::optional<ParseError::Kind> try_add(std::string_view announce_url, tr_tracker_tier_t tier);
    [[nodiscard]] static tr_tracker_id_t next_unique_id() noexcept;
    [[nodiscard]] trackers_t::iterator find(std::string_view announce);
    [[nodiscard]] trackers_t::iterator find(tr_tracker_id_t id);

    trackers_t trackers_;
};
