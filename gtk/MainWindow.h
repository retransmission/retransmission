// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#pragma once

#include <libtransmission/types.h> // tr_torrent_id_t

#include <gtkmm/application.h>
#include <gtkmm/applicationwindow.h>
#include <gtkmm/builder.h>

#include <giomm/actiongroup.h>

#include <glibmm/refptr.h>

#include <memory>
#include <vector>

namespace tr::app
{
class Prefs;
} // namespace tr::app

class Session;

class MainWindow : public Gtk::ApplicationWindow
{
public:
    MainWindow(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Gtk::Application& app,
        Glib::RefPtr<Gio::ActionGroup> const& actions,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs& prefs);
    MainWindow(MainWindow&&) = delete;
    MainWindow(MainWindow const&) = delete;
    MainWindow& operator=(MainWindow&&) = delete;
    MainWindow& operator=(MainWindow const&) = delete;
    ~MainWindow() override;

    [[nodiscard]] static std::unique_ptr<MainWindow> create(
        Gtk::Application& app,
        Glib::RefPtr<Gio::ActionGroup> const& actions,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs& prefs);

    [[nodiscard]] std::vector<tr_torrent_id_t> get_selected_torrent_ids() const;

    void select_all();
    void unselect_all();

    void set_busy(bool isBusy);
    void refresh();

    [[nodiscard]] sigc::signal<void()>& signal_selection_changed();

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
