// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#pragma once

#include <compare>
#include <cstdint> // uint8_t
#include <string>
#include <string_view>

// whether this platform can bind a socket to an interface by name
#ifdef __APPLE__
inline constexpr bool TrNetCanBindInterface = true;
#else
inline constexpr bool TrNetCanBindInterface = false;
#endif

// The bind_interface setting, resolved when the session binds its sockets.
struct tr_interface_binding {
    enum class Kind : uint8_t {
        None, // normal OS routing
        Blocked, // TrBindInterfaceBlocked: every socket is refused
        Interface, // every socket is bound to the interface `index`
        Unavailable, // the interface is absent, or the platform can't bind to one: every socket is refused
    };

    [[nodiscard]] static tr_interface_binding resolve(std::string_view name);

    [[nodiscard]] constexpr bool is_set() const noexcept
    {
        return kind != Kind::None;
    }

    [[nodiscard]] constexpr bool refuses_sockets() const noexcept
    {
        return kind == Kind::Blocked || kind == Kind::Unavailable;
    }

    [[nodiscard]] bool operator==(tr_interface_binding const&) const = default;
    [[nodiscard]] auto operator<=>(tr_interface_binding const&) const = default;

    Kind kind = Kind::None;
    std::string name; // the setting's value
    unsigned index = 0U; // the OS index when `kind` is Interface, else 0
};
