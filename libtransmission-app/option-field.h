// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <functional> // std::equal_to
#include <optional>

namespace tr::app
{

// the first torrent's value, and whether another torrent's differs from it
template<typename T>
struct OptionNumber {
    T value = {};
    bool mixed = false;

    // exact: a field asks whether a value changed; -Wfloat-equal flags `==` on a `double`
    [[nodiscard]] constexpr bool operator==(OptionNumber const& that) const noexcept
    {
        return std::equal_to{}(value, that.value) && mixed == that.mixed;
    }
};

// An Options tab's number field:
// - shows blank while the torrents differ, still holding the first one's value for its arrows
// - sends an edit to every torrent, so while they differ, even one equal to the first torrent's value
// - sends nothing before it has shown the torrents' number, or when emptied
template<typename T>
class OptionField
{
public:
    // false if the field already shows `number`, so the toolkit can leave the user's typing alone
    constexpr bool show(OptionNumber<T> const& number) noexcept
    {
        if (number_ == number) {
            return false;
        }

        number_ = number;
        return true;
    }

    [[nodiscard]] constexpr T value() const noexcept
    {
        return number_.value_or(OptionNumber<T>{}).value;
    }

    [[nodiscard]] constexpr bool mixed() const noexcept
    {
        return number_ && number_->mixed;
    }

    // `edit` is nullopt for an emptied field; returns the value to send to every torrent, if any
    [[nodiscard]] constexpr std::optional<T> commit(std::optional<T> const edit) noexcept
    {
        if (!number_ || !edit || !show({ .value = *edit, .mixed = false })) {
            return {};
        }

        return edit;
    }

private:
    std::optional<OptionNumber<T>> number_;
};

} // namespace tr::app
