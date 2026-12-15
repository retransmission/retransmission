// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "SessionDialog.h"

#include "GtkCompat.h"
#include "Utils.h"

#include <libtransmission-app/option-ranges.h>
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session-source.h>
#include <libtransmission-app/session.h>

#include <gtkmm/checkbutton.h>
#include <gtkmm/entry.h>
#include <gtkmm/spinbutton.h>
#include <gtkmm/widget.h>

#include <glibmm/i18n.h>

#include <fmt/format.h>

#include <memory>
#include <string>
#include <vector>

class SessionDialog::Impl
{
public:
    Impl(SessionDialog& dialog, Glib::RefPtr<Gtk::Builder> const& builder, tr::app::Session& core, tr::app::Prefs const& prefs);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

    void show_config_dir_busy() const;

private:
    [[nodiscard]] tr::app::SessionSource source() const;
    void resensitize() const;
    void on_response(int response);

    SessionDialog& dialog_;
    tr::app::Session& core_;

    Gtk::CheckButton* const remote_radio_;
    Gtk::Entry* const host_entry_;
    Gtk::SpinButton* const port_spin_;
    Gtk::CheckButton* const https_check_;
    Gtk::CheckButton* const auth_check_;
    Gtk::Entry* const username_entry_;
    Gtk::Entry* const password_entry_;
    Gtk::Entry* const path_entry_;

    std::vector<Gtk::Widget*> const remote_widgets_;
    std::vector<Gtk::Widget*> const auth_widgets_;
};

tr::app::SessionSource SessionDialog::Impl::source() const
{
    return tr::app::SessionSource{
        .remote = remote_radio_->get_active(),
        .host = host_entry_->get_text(),
        .port = port_spin_->get_value_as_int(),
        .https = https_check_->get_active(),
        .url_base_path = path_entry_->get_text(),
        .requires_authentication = auth_check_->get_active(),
        .username = username_entry_->get_text(),
        .password = password_entry_->get_text(),
    };
}

void SessionDialog::Impl::resensitize() const
{
    auto const source = this->source();

    for (auto* const widget : remote_widgets_) {
        widget->set_sensitive(source.has_remote_fields());
    }

    for (auto* const widget : auth_widgets_) {
        widget->set_sensitive(source.has_credentials());
    }

    dialog_.set_response_sensitive(TR_GTK_RESPONSE_TYPE(OK), !source.problem());
}

void SessionDialog::Impl::on_response(int const response)
{
    using SourceChange = tr::app::Session::SourceChange;

    if (response == TR_GTK_RESPONSE_TYPE(OK)) {
        port_spin_->update(); // a typed port counts before the spin button commits it
        switch (core_.change_source(source())) {
        case SourceChange::Applied:
            break;

        case SourceChange::Invalid:
        case SourceChange::ConfigDirTaken: // already said on this dialog
            return;

        case SourceChange::ConfigDirBusy:
            show_config_dir_busy();
            return;
        }
    }

    dialog_.close();
}

void SessionDialog::Impl::show_config_dir_busy() const
{
    gtr_show_error(
        dialog_,
        _("Couldn't start the local session"),
        fmt::format(
            fmt::runtime(
                _("Another program is already using '{path}'. Quit that program, or connect to it as a remote session.")),
            fmt::arg("path", core_.config_dir())));
}

SessionDialog::Impl::Impl(
    SessionDialog& dialog,
    Glib::RefPtr<Gtk::Builder> const& builder,
    tr::app::Session& core,
    tr::app::Prefs const& prefs)
    : dialog_{ dialog }
    , core_{ core }
    , remote_radio_{ gtr_get_widget<Gtk::CheckButton>(builder, "remote_session_radio") }
    , host_entry_{ gtr_get_widget<Gtk::Entry>(builder, "host_entry") }
    , port_spin_{ gtr_get_widget<Gtk::SpinButton>(builder, "port_spin") }
    , https_check_{ gtr_get_widget<Gtk::CheckButton>(builder, "https_check") }
    , auth_check_{ gtr_get_widget<Gtk::CheckButton>(builder, "auth_check") }
    , username_entry_{ gtr_get_widget<Gtk::Entry>(builder, "username_entry") }
    , password_entry_{ gtr_get_widget<Gtk::Entry>(builder, "password_entry") }
    , path_entry_{ gtr_get_widget<Gtk::Entry>(builder, "path_entry") }
    , remote_widgets_{
        gtr_get_widget<Gtk::Widget>(builder, "host_label"),
        host_entry_,
        gtr_get_widget<Gtk::Widget>(builder, "port_label"),
        port_spin_,
        https_check_,
        auth_check_,
        gtr_get_widget<Gtk::Widget>(builder, "path_label"),
        path_entry_,
    }
    , auth_widgets_{
        gtr_get_widget<Gtk::Widget>(builder, "username_label"),
        username_entry_,
        gtr_get_widget<Gtk::Widget>(builder, "password_label"),
        password_entry_,
    }
{
    auto const source = tr::app::SessionSource::from_prefs(prefs);

    (source.remote ? remote_radio_ : gtr_get_widget<Gtk::CheckButton>(builder, "local_session_radio"))->set_active(true);
    host_entry_->set_text(source.host);
    port_spin_->set_range(tr::app::RemoteSessionPortRange.min, tr::app::RemoteSessionPortRange.max);
    port_spin_->set_increments(1, 100);
    port_spin_->set_value(source.port);
    gtr_spin_on_input(*port_spin_);
#if GTK_CHECK_VERSION(4, 14, 0)
    // in code, since GtkBuilder rejects the property before GTK 4.14
    gtk_spin_button_set_activates_default(port_spin_->gobj(), TRUE);
#endif
    https_check_->set_active(source.https);
    auth_check_->set_active(source.requires_authentication);
    username_entry_->set_text(source.username);
    password_entry_->set_text(source.password);
    path_entry_->set_text(source.url_base_path);

    remote_radio_->signal_toggled().connect([this] { resensitize(); });
    auth_check_->signal_toggled().connect([this] { resensitize(); });
    host_entry_->signal_changed().connect([this] { resensitize(); });
    username_entry_->signal_changed().connect([this] { resensitize(); });

    dialog_.set_default_response(TR_GTK_RESPONSE_TYPE(OK));
    dialog_.signal_response().connect([this](int const response) { on_response(response); });

    resensitize();
}

SessionDialog::SessionDialog(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Window& parent,
    tr::app::Session& core,
    tr::app::Prefs const& prefs)
    : Gtk::Dialog{ cast_item }
    , impl_{ std::make_unique<Impl>(*this, builder, core, prefs) }
{
    set_transient_for(parent);
}

SessionDialog::~SessionDialog() = default;

void SessionDialog::show_config_dir_busy() const
{
    impl_->show_config_dir_busy();
}

std::unique_ptr<SessionDialog> SessionDialog::create(Gtk::Window& parent, tr::app::Session& core, tr::app::Prefs const& prefs)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("SessionDialog.ui"));
    return std::unique_ptr<SessionDialog>(gtr_get_widget_derived<SessionDialog>(builder, "SessionDialog", parent, core, prefs));
}
