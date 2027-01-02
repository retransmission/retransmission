// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Actions.h"

#include "Prefs.h"
#include "Utils.h"

#include <libtransmission/quark.h>

#include <giomm/menu.h>
#include <giomm/simpleaction.h>

#include <glibmm/i18n.h>
#include <glibmm/variant.h>

#include <sigslot/signal.hpp>

#include <array>
#include <string>
#include <unordered_map>
#include <utility>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/shortcut.h>
#include <gtkmm/shortcutaction.h>
#include <gtkmm/shortcuttrigger.h>

#include <giomm/liststore.h>
#include <giomm/menuattributeiter.h>
#include <giomm/menulinkiter.h>

#include <stack>
#endif

using VariantString = Glib::Variant<Glib::ustring>;

namespace
{

tr::app::Prefs* my_prefs = nullptr;

void action_cb(Gio::SimpleAction const& action, gpointer user_data)
{
    gtr_actions_handler(action.get_name(), user_data);
}

constexpr auto ShowToggleEntries = std::array{
    "toggle-main-window",
    "toggle-message-log",
};

constexpr auto PrefToggleEntries = std::to_array<std::pair<char const*, tr_quark>>({
    { "alt-speed-enabled", TR_KEY_alt_speed_enabled },
    { "compact-view", TR_KEY_compact_view },
    { "show-filterbar", TR_KEY_show_filterbar },
    { "show-statusbar", TR_KEY_show_statusbar },
    { "show-toolbar", TR_KEY_show_toolbar },
    { "sort-reversed", TR_KEY_sort_reversed },
});

constexpr auto Entries = std::array{
    "change-session",
    "copy-magnet-link-to-clipboard",
    "delete-torrent",
    "deselect-all",
    "donate",
    "edit-preferences",
    "help",
    "new-torrent",
    "open-torrent",
    "open-torrent-folder",
    "open-torrent-from-url",
    "pause-all-torrents",
    "present-main-window",
    "queue-move-bottom",
    "queue-move-down",
    "queue-move-top",
    "queue-move-up",
    "quit",
    "relocate-torrent",
    "remove-torrent",
    "select-all",
    "show-about-dialog",
    "show-stats",
    "show-torrent-properties",
    "start-all-torrents",
    "torrent-reannounce",
    "torrent-start",
    "torrent-start-now",
    "torrent-stop",
    "torrent-verify",
};

Gtk::Builder* my_builder = nullptr;

std::unordered_map<Glib::ustring, Glib::RefPtr<Gio::SimpleAction>> key_to_action;
sigslot::scoped_connection prefs_tag;

[[nodiscard]] Glib::RefPtr<Gio::SimpleAction> get_action(Glib::ustring const& name)
{
    return key_to_action.at(name);
}

// activating a pref's action sets only the pref; the action's state follows it here
void sync_pref_action(tr_quark const key)
{
    if (key == TR_KEY_sort_mode) {
        get_action("sort-torrents")->set_state(VariantString::create(my_prefs->get<std::string>(key)));
    }

    for (auto const& [action_name, prefs_key] : PrefToggleEntries) {
        if (prefs_key == key) {
            get_action(action_name)->set_state(Glib::Variant<bool>::create(my_prefs->get<bool>(key)));
        }
    }
}

// the popup shares these sections with the main menu
void fill_popup_menu()
{
    auto const get_menu = [](char const* const name) {
        return gtr_action_get_object<Gio::Menu>(name);
    };

    auto const popup = get_menu("main-window-popup");
    if (!popup || popup->get_n_items() > 1) {
        return;
    }

    popup->insert_section(0, get_menu("torrent-info-section"));
    for (auto const* const name : { "torrent-transfer-section", "torrent-data-section", "torrent-remove-section" }) {
        popup->append_section(get_menu(name));
    }

    auto const popup_sort = get_menu("popup-sort-submenu");
    for (auto const* const name : { "torrent-sort-section", "torrent-sort-reverse-section" }) {
        popup_sort->append_section(get_menu(name));
    }
}

} // namespace

Glib::RefPtr<Gio::SimpleActionGroup> gtr_actions_init(
    Glib::RefPtr<Gtk::Builder> const& builder,
    tr::app::Prefs& prefs,
    gpointer callback_user_data)
{
    gtr_actions_shutdown();

    my_builder = builder.get();
    my_prefs = &prefs;
    fill_popup_menu();

    auto action_group = Gio::SimpleActionGroup::create();
    auto const add_action = [&action_group](Glib::RefPtr<Gio::SimpleAction> const& action) {
        action_group->add_action(action);
        key_to_action.insert_or_assign(action->get_name(), action);
    };

    {
        auto const action = Gio::SimpleAction::create_radio_string("sort-torrents", prefs.get<std::string>(TR_KEY_sort_mode));
        action->signal_activate().connect([](Glib::VariantBase const& value) {
            my_prefs->set(TR_KEY_sort_mode, Glib::VariantBase::cast_dynamic<VariantString>(value).get());
        });
        add_action(action);
    }

    for (auto const* const action_name : ShowToggleEntries) {
        auto const action = Gio::SimpleAction::create_bool(action_name);
        action->signal_activate().connect(
            [a = action.get(), callback_user_data](auto const& /*value*/) { action_cb(*a, callback_user_data); });
        add_action(action);
    }

    for (auto const& [action_name, prefs_name_quark] : PrefToggleEntries) {
        auto const action = Gio::SimpleAction::create_bool(action_name, prefs.get<bool>(prefs_name_quark));
        action->signal_activate().connect(
            [key = prefs_name_quark](auto const& /*value*/) { my_prefs->set(key, !my_prefs->get<bool>(key)); });
        add_action(action);
    }

    for (auto const* const action_name : Entries) {
        auto const action = Gio::SimpleAction::create(action_name);
        action->signal_activate().connect(
            [a = action.get(), callback_user_data](auto const& /*value*/) { action_cb(*a, callback_user_data); });
        add_action(action);
    }

    prefs_tag = prefs.observe_changes(&sync_pref_action);

    return action_group;
}

void gtr_actions_shutdown()
{
    prefs_tag.disconnect();
    key_to_action.clear();
    my_builder = nullptr;
    my_prefs = nullptr;
}

void gtr_action_activate(Glib::ustring const& name)
{
    get_action(name)->activate();
}

void gtr_action_set_sensitive(Glib::ustring const& name, bool is_sensitive)
{
    get_action(name)->set_enabled(is_sensitive);
}

void gtr_action_set_toggled(Glib::ustring const& name, bool is_toggled)
{
    get_action(name)->change_state(is_toggled);
}

Glib::RefPtr<Glib::Object> gtr_action_get_object(Glib::ustring const& name)
{
    return my_builder->get_object(name);
}

#if GTKMM_CHECK_VERSION(4, 0, 0)

Glib::RefPtr<Gio::ListModel> gtr_shortcuts_get_from_menu(Glib::RefPtr<Gio::MenuModel> const& menu)
{
    auto result = Gio::ListStore<Gtk::Shortcut>::create();

    std::stack<Glib::RefPtr<Gio::MenuModel>> links;
    links.push(menu);

    while (!links.empty()) {
        auto const link = links.top();
        links.pop();

        for (int i = 0; i < link->get_n_items(); ++i) {
            Glib::ustring action_name;
            Glib::ustring action_accel;

            for (auto const it = link->iterate_item_attributes(i); it->next();) {
                if (auto const name = it->get_name(); name == "action") {
                    action_name = Glib::VariantBase::cast_dynamic<VariantString>(it->get_value()).get();
                } else if (name == "accel") {
                    action_accel = Glib::VariantBase::cast_dynamic<VariantString>(it->get_value()).get();
                }
            }

            if (!action_name.empty() && !action_accel.empty()) {
                result->append(
                    Gtk::Shortcut::create(
                        Gtk::ShortcutTrigger::parse_string(action_accel),
                        Gtk::NamedAction::create(action_name)));
            }

            for (auto const it = link->iterate_item_links(i); it->next();) {
                links.push(it->get_value());
            }
        }
    }

    return result;
}

#endif
