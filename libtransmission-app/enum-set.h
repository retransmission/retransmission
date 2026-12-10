// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <initializer_list>
#include <type_traits> // std::is_enum_v

namespace tr::app
{

// A set of an enum's values, one bit each. The values must be below 32.
template<typename Enum>
    requires std::is_enum_v<Enum>
class EnumSet
{
public:
    constexpr EnumSet() noexcept = default;

    constexpr EnumSet(std::initializer_list<Enum> const values) noexcept
    {
        for (auto const value : values) {
            insert(value);
        }
    }

    constexpr void insert(Enum const value) noexcept
    {
        bits_ |= bit(value);
    }

    [[nodiscard]] constexpr bool contains(Enum const value) const noexcept
    {
        return (bits_ & bit(value)) != 0U;
    }

    [[nodiscard]] constexpr bool empty() const noexcept
    {
        return bits_ == 0U;
    }

    constexpr EnumSet& operator|=(EnumSet const& that) noexcept
    {
        bits_ |= that.bits_;
        return *this;
    }

    [[nodiscard]] constexpr bool operator==(EnumSet const&) const noexcept = default;

private:
    [[nodiscard]] static constexpr uint32_t bit(Enum const value) noexcept
    {
        return uint32_t{ 1 } << static_cast<unsigned>(value);
    }

    uint32_t bits_ = 0U;
};

} // namespace tr::app
