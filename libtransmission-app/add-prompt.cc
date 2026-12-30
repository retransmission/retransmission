// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/add-prompt.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "libtransmission/file.h" // tr_sys_path_is_same()
#include "libtransmission/string-utils.h" // tr_strv_is_empty_or_blank(), tr_strv_strip()
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/web-utils.h" // tr_urlIsValid()

#include "libtransmission-app/add-data.h"
#include "libtransmission-app/session.h"

namespace tr::app
{

AddPrompt::AddPrompt(Session& session, AddData add)
    : session_{ session }
    , add_{ std::move(add) }
    , source_text_{ add_.readable_name() }
    , source_field_{ add_.type == AddData::Type::File ? SourceField::File : SourceField::Text }
    , stopped_connection_{ session.stopped.connect_scoped([this] {
        end();
        ended(); // last: its slot may destroy this prompt, e.g. by closing the dialog
    }) }
{
    files_.set_preview(add_.files());
}

void AddPrompt::edit_source(std::string_view const text)
{
    if (!ended_) {
        typed_ = std::string{ text };
    }
}

void AddPrompt::set_source(std::string_view key)
{
    if (ended_) {
        return;
    }

    key = tr_strv_strip(key);
    // e.g. re-picking the file: readying it again would reset the user's file choices
    if (key == tr_strv_strip(source_text_) || (add_.type == AddData::Type::File && tr_sys_path_is_same(key, add_.source))) {
        typed_.reset();
        return;
    }

    auto add = AddData{ key };
    // e.g. the user left the field half-typed to copy the rest of a link
    if (typed_ && !std::empty(key) && !can_add(add)) {
        return;
    }

    typed_.reset();
    resolving_.reset();
    source_text_ = key;
    add_ = std::move(add);

    if (add_.type == AddData::Type::None) {
        if (!std::empty(key)) {
            session_.report_unrecognized_add(key);
            source_text_.clear();
        }

        on_add_changed();
        return;
    }

    // runs only while `resolving_` is this source's token, so `this` is alive
    resolving_ = std::make_shared<bool const>(true);
    session_.resolve_add(
        add_.type == AddData::Type::Url || session_.is_shutting_down() ? add_ : std::move(add_),
        resolving_,
        [this](std::optional<AddData> resolved) {
            resolving_.reset();

            if (resolved) {
                add_ = std::move(*resolved);
            } else {
                add_ = {};
                source_text_.clear();
            }

            on_add_changed();
        });

    // a URL being fetched: show it as it stands meanwhile
    if (resolving_) {
        on_add_changed();
    }
}

bool AddPrompt::can_add(AddData const& add) const
{
    auto const* const tm = add.parsed();
    return tm != nullptr ? session_.torrents().find(tm->info_hash()) == nullptr : add.type == AddData::Type::Url;
}

bool AddPrompt::can_accept() const
{
    if (ended_) {
        return false;
    }

    return typed_ ? !tr_strv_is_empty_or_blank(*typed_) : add_.type != AddData::Type::None;
}

bool AddPrompt::accept(AddOptions options, bool const trash_source)
{
    if (auto const typed = std::exchange(typed_, {})) {
        if (auto const key = tr_strv_strip(*typed); tr_urlIsValid(key) && key != tr_strv_strip(source_text_)) {
            // the session fetches it, so the fetch that `set_source()` makes would be a second one
            add_ = AddData{ key };
            files_.set_preview({});
        } else {
            set_source(*typed);
        }
    }

    if (ended_ || add_.type == AddData::Type::None) {
        return false;
    }

    add_.trash_source = trash_source && can_trash_source();
    options.set_file_choices(files_.files());
    end();
    session_.add_torrent(std::exchange(add_, {}), std::move(options));
    return true;
}

void AddPrompt::on_add_changed()
{
    files_.set_preview(add_.files());
    changed();
}

void AddPrompt::end() noexcept
{
    ended_ = true;
    typed_.reset();
    resolving_.reset();
}

} // namespace tr::app
