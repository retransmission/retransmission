// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint> // uint8_t
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant> // std::monostate

#include <sigslot/signal.hpp>

#include "libtransmission-app/add-data.h"

namespace tr::app
{

class Session;

// What a dialog that asks about adding a torrent holds besides its widgets:
// the source its user names, readied by `Session::resolve_add()`, and the add it sends.
// A source it can't use leaves the prompt with none: a torrent the session lists already,
// a file that isn't a torrent, or text that names nothing to add.
// `Session::torrent_add_report` tells the user which.
class AddPrompt
{
public:
    // How the user names the source, fixed when the prompt opens.
    enum class SourceField : uint8_t {
        File, // a local .torrent, picked by browsing
        Text, // a link, a magnet link or a path, typed
    };

    // `add` is what `Session::torrent_add_prompt` fired with
    AddPrompt(Session& session, AddData add);
    AddPrompt(AddPrompt&&) = delete;
    AddPrompt(AddPrompt const&) = delete;
    AddPrompt& operator=(AddPrompt&&) = delete;
    AddPrompt& operator=(AddPrompt const&) = delete;
    ~AddPrompt() = default;

    // `File` if the prompt opened with a local file, else `Text`
    [[nodiscard]] constexpr SourceField source_field() const noexcept
    {
        return source_field_;
    }

    // What the source field shows: the text that last named the source,
    // at first the add's `readable_name()`. Empty while the prompt has no source.
    [[nodiscard]] constexpr std::string const& source_text() const noexcept
    {
        return source_text_;
    }

    // `Type::None` while the prompt has no source
    [[nodiscard]] constexpr AddData const& add() const noexcept
    {
        return add_;
    }

    // The user typed `text` into the source field but hasn't named it as the source yet.
    // Changes only `can_accept()`, so it fires nothing.
    void edit_source(std::string_view text);

    // The user named `key` as the source: picked a file, or committed the field's text.
    // Unless it names the current source, `add()` becomes it at once and again once readied,
    // and `changed` fires each time. A URL is readied when its fetch ends.
    void set_source(std::string_view key);

    // whether the source can go to the trash once added: a local file's only
    [[nodiscard]] constexpr bool can_trash_source() const noexcept
    {
        return add_.type == AddData::Type::File;
    }

    // Whether `accept()` may send an add: the source field has text the user typed,
    // or else the prompt has a source.
    [[nodiscard]] bool can_accept() const;

    // Sends the add with the user's choices, trashing its source once added if `trash_source`
    // and `can_trash_source()`. That ends the prompt.
    // Returns false, sending nothing, if the prompt has no source, or if the user typed another
    // one: that is named as `set_source()` does, for the user to make choices for its files.
    [[nodiscard]] bool accept(AddOptions options, bool trash_source);

    // the user cancelled, which ends the prompt
    void cancel() noexcept;

    // when `add()` changes, and with it `can_trash_source()` and maybe `can_accept()`
    sigslot::signal<> changed;

    // When the session stops, which ends the prompt: its destination is that session's folder.
    // `accept()` and `cancel()` end it without this.
    sigslot::signal<> ended;

private:
    // `set_source()`, returning whether `add()` changed
    bool name_source(std::string_view key);

    // An ended prompt ignores its user, and a fetch that lands later does nothing.
    void end() noexcept;

    Session& session_;
    AddData add_;
    std::string source_text_;
    std::optional<std::string> typed_; // the source field's text, if the user typed in it since naming a source
    std::shared_ptr<std::monostate const> resolving_; // the pending `resolve_add()`'s token
    SourceField const source_field_;
    bool ended_ = false;
    sigslot::scoped_connection stopped_connection_;
};

} // namespace tr::app
