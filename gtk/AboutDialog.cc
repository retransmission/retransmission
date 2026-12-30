// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include "AboutDialog.h"

#include "GtkCompat.h"
#include "Utils.h"

#include <libtransmission-app/session.h>

#include <libtransmission/macros.h>
#include <libtransmission/version.h>

#include <gtkmm/image.h>
#include <gtkmm/label.h>

#include <glibmm/i18n.h>
#include <glibmm/markup.h>

#include <fmt/format.h>

#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace
{

auto constexpr CreditsResponse = 1;

} // namespace

std::string AboutDialog::title_markup(std::optional<std::string_view> const server_version)
{
    if (!server_version || std::empty(*server_version)) {
        return fmt::format(
            "<span size='x-large' weight='bold'>{:s}</span>",
            Glib::Markup::escape_text(TR_PROJ_APPNAME_TITLECASE " " LONG_VERSION_STRING));
    }

    auto const client_line = fmt::format(fmt::runtime(_("Client: {version}")), fmt::arg("version", LONG_VERSION_STRING));
    auto const server_line = fmt::format(fmt::runtime(_("Server: {version}")), fmt::arg("version", *server_version));
    return fmt::format(
        "<span size='x-large' weight='bold'>{:s}</span>\n{:s}\n{:s}",
        Glib::Markup::escape_text(TR_PROJ_APPNAME_TITLECASE),
        Glib::Markup::escape_text(client_line),
        Glib::Markup::escape_text(server_line));
}

AboutDialog::AboutDialog(
    BaseObjectType* const cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Window& parent,
    tr::app::Session& core)
    : Gtk::Dialog{ cast_item }
    , core_{ core }
    , title_label_{ gtr_get_widget<Gtk::Label>(builder, "title_label") }
    , session_version_tag_{ core.remote_session_version_changed.connect_scoped(&AboutDialog::update_title, this) }
{
    set_transient_for(parent);
    set_title(gtr_with_app_name(get_title()));

    auto* const icon = gtr_get_widget<Gtk::Image>(builder, "icon_image");
#if GTKMM_CHECK_VERSION(4, 0, 0)
    icon->set_from_icon_name(TR_GTK_ICON_NAME);
#else
    icon->set_from_icon_name(TR_GTK_ICON_NAME, Gtk::ICON_SIZE_DIALOG);
#endif

    update_title();
    auto* const copyright = gtr_get_widget<Gtk::Label>(builder, "copyright_label");
    copyright->set_text(gtr_with_app_name(copyright->get_text()));
    gtr_get_widget<Gtk::Label>(builder, "homepage_label")
        ->set_markup("<a href=\"" TR_PROJ_URL_HOMEPAGE "\">" TR_PROJ_URL_HOMEPAGE "</a>");

    set_default_response(TR_GTK_RESPONSE_TYPE(CLOSE));
    signal_response().connect([this](int const response) {
        if (response == CreditsResponse) {
            gtr_open_uri(TR_PROJ_URL_CREDITS);
        } else if (response == TR_GTK_RESPONSE_TYPE(CLOSE)) {
            close();
        }
    });
}

void AboutDialog::update_title() const
{
    auto const markup = title_markup(core_.remote_session_version());
    if (!title_label_->get_use_markup() || title_label_->get_label().raw() != markup) {
        title_label_->set_markup(markup);
    }
}

std::unique_ptr<AboutDialog> AboutDialog::create(Gtk::Window& parent, tr::app::Session& core)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("AboutDialog.ui"));
    return std::unique_ptr<AboutDialog>{ gtr_get_widget_derived<AboutDialog>(builder, "AboutDialog", parent, core) };
}
