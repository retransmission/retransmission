// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <algorithm>
#include <array>
#include <cstddef> // size_t
#include <cstdint> // uint8_t
#include <initializer_list>
#include <span>

#include "libtransmission/constants.h"
#include "libtransmission/tr-assert.h"

namespace tr
{

/**
 * A fixed-capacity buffer holding up to one block of data.
 *
 * Growing the buffer leaves the new bytes uninitialized. Callers
 * always overwrite them, so zeroing them first would waste a pass
 * over 16 KiB on every block.
 */
class BlockData
{
public:
    using value_type = uint8_t;

    // Don't replace this with `= default`. That would make the
    // constructor trivial, and `BlockData{}` would zero all 16 KiB.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init,modernize-use-equals-default)
    BlockData() noexcept
    {
    }

    explicit BlockData(std::span<value_type const> const data) // NOLINT(cppcoreguidelines-pro-type-member-init)
    {
        assign(data);
    }

    void assign(std::span<value_type const> const data) noexcept
    {
        TR_ASSERT(std::size(data) <= std::size(buf_));
        size_ = std::min(std::size(data), std::size(buf_));
        std::copy_n(std::begin(data), size_, std::begin(buf_));
    }

    void assign(std::initializer_list<value_type> const data) noexcept
    {
        assign(std::span{ std::data(data), std::size(data) });
    }

    constexpr void resize(size_t const size) noexcept
    {
        TR_ASSERT(size <= std::size(buf_));
        size_ = std::min(size, std::size(buf_));
    }

    [[nodiscard]] constexpr auto* data() noexcept
    {
        return std::data(buf_);
    }

    [[nodiscard]] constexpr auto const* data() const noexcept
    {
        return std::data(buf_);
    }

    [[nodiscard]] constexpr auto size() const noexcept
    {
        return size_;
    }

    [[nodiscard]] constexpr auto begin() noexcept
    {
        return std::begin(buf_);
    }

    [[nodiscard]] constexpr auto begin() const noexcept
    {
        return std::begin(buf_);
    }

    [[nodiscard]] constexpr auto end() noexcept
    {
        return std::begin(buf_) + size_;
    }

    [[nodiscard]] constexpr auto end() const noexcept
    {
        return std::begin(buf_) + size_;
    }

private:
    std::array<value_type, TrBlockSize> buf_;
    size_t size_ = 0U;
};

} // namespace tr
