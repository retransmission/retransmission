// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <functional> // std::equal_to
#include <optional>

namespace tr::app
{

// A number that an Options tab shows for some torrents: the first torrent's
// value, and whether another torrent's differs from it.
template<typename T>
struct OptionNumber {
    T value = {};
    bool mixed = false;

    // Exact, since a field asks whether a value changed, not whether two are
    // close. `std::equal_to` because -Wfloat-equal flags `==` on a `double`.
    [[nodiscard]] constexpr bool operator==(OptionNumber const& that) const noexcept
    {
        return std::equal_to{}(value, that.value) && mixed == that.mixed;
    }
};

// An Options tab's number field: what it shows, and what an edit sends.
// - While the torrents differ, the field shows blank, as on macOS. It still
//   holds the first torrent's value, which its arrows step from.
// - Nothing is sent until the user edits. An edit goes to every torrent, so
//   it is sent while they differ even if it equals the first torrent's value.
// - An emptied field sends nothing, and keeps its value or its blank.
// - A field sends nothing until it has shown the torrents' number.
template<typename T>
class OptionField
{
public:
    // Shows `number`. Returns false, and changes nothing, if the field already
    // shows it, so the toolkit can leave the user's typing alone.
    constexpr bool show(OptionNumber<T> const& number) noexcept
    {
        if (number_ == number) {
            return false;
        }

        number_ = number;
        return true;
    }

    // the value that the field holds, which its arrows step from
    [[nodiscard]] constexpr T value() const noexcept
    {
        return number_.value_or(OptionNumber<T>{}).value;
    }

    // whether the torrents differ, so the field shows blank
    [[nodiscard]] constexpr bool mixed() const noexcept
    {
        return number_ && number_->mixed;
    }

    // The user left the field holding `edit`, typed or stepped to, or empty
    // if `edit` is nullopt. Returns the value to send to every torrent, if any.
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
