// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#pragma once

#include <gtkmm/builder.h>
#include <gtkmm/dialog.h>
#include <gtkmm/label.h>
#include <gtkmm/window.h>

#include <glibmm/refptr.h>

#include <sigslot/signal.hpp>

#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace tr::app
{
class Session;
} // namespace tr::app

class AboutDialog : public Gtk::Dialog
{
public:
    AboutDialog(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Gtk::Window& parent,
        tr::app::Session& core);
    AboutDialog(AboutDialog&&) = delete;
    AboutDialog(AboutDialog const&) = delete;
    AboutDialog& operator=(AboutDialog&&) = delete;
    AboutDialog& operator=(AboutDialog const&) = delete;
    ~AboutDialog() override = default;

    [[nodiscard]] static std::unique_ptr<AboutDialog> create(Gtk::Window& parent, tr::app::Session& core);

    [[nodiscard]] static std::string title_markup(std::optional<std::string_view> server_version);

private:
    void update_title() const;

    tr::app::Session const& core_;
    Gtk::Label* const title_label_;
    sigslot::scoped_connection session_version_tag_;
};
