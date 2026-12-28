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
#include "libtransmission-app/file-tree-controller.h"

namespace tr::app
{

class Session;

// A source it can't use leaves the prompt with none: a listed torrent, a file that isn't
// a torrent, or text naming nothing to add. `Session::torrent_add_report` tells the user which.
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

    // the text that last named the source, at first the add's `readable_name()`; empty while there is none
    [[nodiscard]] constexpr std::string const& source_text() const noexcept
    {
        return source_text_;
    }

    // `Type::None` while the prompt has no source
    [[nodiscard]] constexpr AddData const& add() const noexcept
    {
        return add_;
    }

    // `add()`'s files, with the user's wanted and priority choices for `accept()`
    [[nodiscard]] constexpr FileTreeController& files() noexcept
    {
        return files_;
    }

    // typed but not yet named as the source; changes only `can_accept()`, so fires nothing
    void edit_source(std::string_view text);

    // whether the source field's text is stale: there is no source, and the user isn't typing one
    [[nodiscard]] constexpr bool should_clear_source_field() const noexcept
    {
        return add_.type == AddData::Type::None && !typed_;
    }

    // Unless `key` names the current source, `add()` becomes it at once and again once readied
    // (a URL when its fetch ends), and `changed` fires each time.
    // Typed text that can't be added, e.g. half a link, is left for the user to finish: only `accept()` reports it.
    void set_source(std::string_view key);

    [[nodiscard]] constexpr bool can_trash_source() const noexcept
    {
        return add_.type == AddData::Type::File;
    }

    // if the user typed in the source field, whether that text isn't blank; else whether the prompt has a source
    [[nodiscard]] bool can_accept() const;

    // Names any typed text as the source, then sends the add with `options` and the choices in `files()`,
    // which ends the prompt, trashing its source once added if `trash_source` and `can_trash_source()`.
    // Returns false, sending nothing, if there is no source.
    [[nodiscard]] bool accept(AddOptions options, bool trash_source);

    // An ended prompt ignores its user, and a fetch that lands later does nothing.
    void end() noexcept;

    // when `add()` changes, and with it `files()`
    sigslot::signal<> changed;

    // when the session stops, whose folder the destination is; not on `accept()` or `end()`
    sigslot::signal<> ended;

private:
    // whether the session could take `add`: a URL, or a torrent it doesn't have
    [[nodiscard]] bool can_add(AddData const& add) const;

    // shows the new `add()`'s files, then fires `changed`
    void on_add_changed();

    Session& session_;
    AddData add_;
    FileTreeController files_;
    std::string source_text_;
    std::optional<std::string> typed_; // the source field's text, if the user typed in it since naming a source
    std::shared_ptr<std::monostate const> resolving_; // the pending `resolve_add()`'s token
    SourceField const source_field_;
    bool ended_ = false;
    sigslot::scoped_connection stopped_connection_;
};

} // namespace tr::app
