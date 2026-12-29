// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include "Dialogs.h"

#include "GtkCompat.h"
#include "Utils.h"

#include <libtransmission-app/remove-prompt.h>
#include <libtransmission-app/session.h>

#include <gtkmm/messagedialog.h>

#include <glibmm/i18n.h>

#include <fmt/format.h>
#include <sigslot/signal.hpp>

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{

using tr::app::RemovePrompt;

[[nodiscard]] std::string question_text(RemovePrompt const& prompt)
{
    auto const count = prompt.count();

    switch (prompt.question) {
    case RemovePrompt::Question::RemoveOne:
        return _("Remove torrent?");

    case RemovePrompt::Question::RemoveMany:
        return fmt::format(
            fmt::runtime(ngettext("Remove {count:L} torrent?", "Remove {count:L} torrents?", gtr_plural_count(count))),
            fmt::arg("count", count));

    case RemovePrompt::Question::DeleteOne:
        return _("Delete this torrent's downloaded files?");

    case RemovePrompt::Question::DeleteMany:
        return fmt::format(
            fmt::runtime(ngettext(
                "Delete this {count:L} torrent's downloaded files?",
                "Delete these {count:L} torrents' downloaded files?",
                gtr_plural_count(count))),
            fmt::arg("count", count));
    }

    return {};
}

[[nodiscard]] char const* note_text(RemovePrompt::Note const note) noexcept
{
    switch (note) {
    case RemovePrompt::Note::AddAgainOne:
        return _("Once removed, you'll need the torrent file or magnet link to add it again.");
    case RemovePrompt::Note::AddAgainMany:
        return _("Once removed, you'll need the torrent files or magnet links to add them again.");
    case RemovePrompt::Note::IncompleteThis:
        return _("This torrent has not finished downloading.");
    case RemovePrompt::Note::IncompleteThese:
        return _("These torrents have not finished downloading.");
    case RemovePrompt::Note::IncompleteOneOfThese:
        return _("One of these torrents has not finished downloading.");
    case RemovePrompt::Note::IncompleteSomeOfThese:
        return _("Some of these torrents have not finished downloading.");
    case RemovePrompt::Note::ConnectedThis:
        return _("This torrent is connected to peers.");
    case RemovePrompt::Note::ConnectedThese:
        return _("These torrents are connected to peers.");
    case RemovePrompt::Note::ConnectedOneOfThese:
        return _("One of these torrents is connected to peers.");
    case RemovePrompt::Note::ConnectedSomeOfThese:
        return _("Some of these torrents are connected to peers.");
    }

    return "";
}

} // namespace

void gtr_confirm_remove(
    Gtk::Window& parent,
    tr::app::Session& core,
    std::vector<tr_torrent_id_t> const& torrent_ids,
    bool const delete_files)
{
    auto prompt = tr::app::remove_prompt(core.torrents(), torrent_ids, delete_files);
    if (!prompt) {
        return;
    }

    auto secondary_text = std::string{};
    for (auto const note : prompt->notes) {
        if (!secondary_text.empty()) {
            secondary_text += '\n';
        }

        secondary_text += note_text(note);
    }

    auto d = std::make_shared<Gtk::MessageDialog>(
        parent,
        question_text(*prompt),
        false /*use_markup*/,
        TR_GTK_MESSAGE_TYPE(WARNING),
        TR_GTK_BUTTONS_TYPE(NONE),
        true /*modal*/);

    d->set_secondary_text(secondary_text);

    d->add_button(_("_Cancel"), TR_GTK_RESPONSE_TYPE(CANCEL));
    d->add_button(delete_files ? _("_Delete") : _("_Remove"), TR_GTK_RESPONSE_TYPE(ACCEPT));
    d->set_default_response(TR_GTK_RESPONSE_TYPE(CANCEL));

    // The prompt asks about this session's torrents only. The response handler owns the connection,
    // so it lasts as long as the dialog.
    auto stopped_tag = std::make_shared<sigslot::scoped_connection>(
        core.stopped.connect_scoped([dialog = d.get()] { dialog->response(TR_GTK_RESPONSE_TYPE(CANCEL)); }));

    gtr_dialog_show(
        std::move(d),
        parent,
        [&core, hashes = std::move(prompt->hashes), delete_files, stopped_tag = std::move(stopped_tag)](
            int const response) mutable {
            if (response == TR_GTK_RESPONSE_TYPE(ACCEPT)) {
                core.remove_torrents(std::move(hashes), delete_files);
            }
        });
}
