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
#include <string_view>
#include <unordered_map>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/shortcut.h>
#include <gtkmm/shortcutaction.h>
#include <gtkmm/shortcuttrigger.h>

#include <giomm/liststore.h>
#include <giomm/menuattributeiter.h>
#include <giomm/menulinkiter.h>

#include <stack>
#include <utility>
#endif

using namespace std::string_view_literals;

using VariantString = Glib::Variant<Glib::ustring>;

namespace
{

tr::app::Prefs* my_prefs = nullptr;

void action_cb(Gio::SimpleAction const& action, gpointer user_data)
{
    gtr_actions_handler(action.get_name(), user_data);
}

void sort_changed_cb(Gio::SimpleAction& action, Glib::VariantBase const& value, gpointer /*user_data*/)
{
    action.set_state(value);
    my_prefs->set(TR_KEY_sort_mode, Glib::VariantBase::cast_dynamic<VariantString>(value).get());
}

constexpr auto ShowToggleEntries = std::array{
    "toggle-main-window"sv,
    "toggle-message-log"sv,
};

void toggle_pref_cb(Gio::SimpleAction& action, gpointer prefs_key)
{
    bool val = false;
    action.get_state(val);
    val = !val;

    action.set_state(Glib::Variant<bool>::create(val));
    my_prefs->set(GPOINTER_TO_INT(prefs_key), val);
}

constexpr auto PrefToggleEntries = std::to_array<std::pair<std::string_view, tr_quark>>({
    { "alt-speed-enabled"sv, TR_KEY_alt_speed_enabled },
    { "compact-view"sv, TR_KEY_compact_view },
    { "show-filterbar"sv, TR_KEY_show_filterbar },
    { "show-statusbar"sv, TR_KEY_show_statusbar },
    { "show-toolbar"sv, TR_KEY_show_toolbar },
    { "sort-reversed"sv, TR_KEY_sort_reversed },
});

constexpr auto Entries = std::array{
    "change-session"sv,
    "copy-magnet-link-to-clipboard"sv,
    "delete-torrent"sv,
    "deselect-all"sv,
    "donate"sv,
    "edit-preferences"sv,
    "help"sv,
    "new-torrent"sv,
    "open-torrent"sv,
    "open-torrent-folder"sv,
    "open-torrent-from-url"sv,
    "pause-all-torrents"sv,
    "present-main-window"sv,
    "queue-move-bottom"sv,
    "queue-move-down"sv,
    "queue-move-top"sv,
    "queue-move-up"sv,
    "quit"sv,
    "relocate-torrent"sv,
    "remove-torrent"sv,
    "select-all"sv,
    "show-about-dialog"sv,
    "show-stats"sv,
    "show-torrent-properties"sv,
    "start-all-torrents"sv,
    "torrent-reannounce"sv,
    "torrent-start"sv,
    "torrent-start-now"sv,
    "torrent-stop"sv,
    "torrent-verify"sv,
};

Gtk::Builder* my_builder = nullptr;

std::unordered_map<Glib::ustring, Glib::RefPtr<Gio::SimpleAction>> key_to_action;
sigslot::scoped_connection prefs_tag;

void sync_pref_action(tr_quark const key)
{
    if (my_prefs == nullptr) {
        return;
    }

    if (key == TR_KEY_sort_mode) {
        if (auto const it = key_to_action.find("sort-torrents"); it != key_to_action.end()) {
            auto const value = Glib::ustring{ my_prefs->get<std::string>(TR_KEY_sort_mode) };
            auto current = Glib::ustring{};
            it->second->get_state(current);
            if (current != value) {
                it->second->set_state(VariantString::create(value));
            }
        }
        return;
    }

    for (auto const& [action_name_view, prefs_key] : PrefToggleEntries) {
        if (prefs_key != key) {
            continue;
        }

        if (auto const it = key_to_action.find(Glib::ustring{ std::string{ action_name_view } }); it != key_to_action.end()) {
            auto const value = my_prefs->get<bool>(prefs_key);
            auto current = false;
            it->second->get_state(current);
            if (current != value) {
                it->second->set_state(Glib::Variant<bool>::create(value));
            }
        }
        break;
    }
}

void assemble_shared_menus(Glib::RefPtr<Gtk::Builder> const& builder)
{
    auto const get_menu = [&builder](char const* const name) {
        return gtr_ptr_dynamic_cast<Gio::Menu>(builder->get_object(name));
    };

    auto const torrent_submenu = get_menu("torrent-submenu");
    if (!torrent_submenu || torrent_submenu->get_n_items() > 0) {
        return;
    }

    auto const torrent_info = get_menu("torrent-info-section");
    auto const torrent_transfer = get_menu("torrent-transfer-section");
    auto const torrent_data = get_menu("torrent-data-section");
    auto const torrent_remove = get_menu("torrent-remove-section");
    auto const torrent_sort = get_menu("torrent-sort-section");
    auto const torrent_sort_reverse = get_menu("torrent-sort-reverse-section");

    torrent_submenu->append_section(torrent_info);
    torrent_submenu->append_section(torrent_transfer);
    torrent_submenu->append_section(torrent_data);
    torrent_submenu->append_section(torrent_remove);

    if (auto const view_submenu = get_menu("view-submenu")) {
        view_submenu->append_section(torrent_sort);
        view_submenu->append_section(torrent_sort_reverse);
    }

    if (auto const popup_sort_submenu = get_menu("popup-sort-submenu")) {
        popup_sort_submenu->append_section(torrent_sort);
        popup_sort_submenu->append_section(torrent_sort_reverse);
    }

    if (auto const popup_menu = get_menu("main-window-popup")) {
        popup_menu->insert_section(0, torrent_info);
        popup_menu->append_section(torrent_transfer);
        popup_menu->append_section(torrent_data);
        popup_menu->append_section(torrent_remove);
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
    assemble_shared_menus(builder);

    auto action_group = Gio::SimpleActionGroup::create();

    {
        auto const action_name = Glib::ustring{ "sort-torrents" };
        auto const current_val = prefs.get<std::string>(TR_KEY_sort_mode);
        auto const action = Gio::SimpleAction::create_radio_string(action_name, current_val);
        action->signal_activate().connect([a = action.get()](auto const& value) { sort_changed_cb(*a, value, nullptr); });
        action_group->add_action(action);
        key_to_action.try_emplace(action_name, action);
    }

    for (auto const& action_name_view : ShowToggleEntries) {
        auto const action_name = Glib::ustring{ std::string{ action_name_view } };
        auto const action = Gio::SimpleAction::create_bool(action_name);
        action->signal_activate().connect(
            [a = action.get(), callback_user_data](auto const& /*value*/) { action_cb(*a, callback_user_data); });
        action_group->add_action(action);
        key_to_action.try_emplace(action_name, action);
    }

    for (auto const& [action_name_view, prefs_name_quark] : PrefToggleEntries) {
        auto const action_name = Glib::ustring{ std::string{ action_name_view } };
        auto const action = Gio::SimpleAction::create_bool(action_name, prefs.get<bool>(prefs_name_quark));
        action->signal_activate().connect([a = action.get(), prefs_name_quark](auto const& /*value*/) {
            toggle_pref_cb(*a, GINT_TO_POINTER(prefs_name_quark));
        });
        action_group->add_action(action);
        key_to_action.try_emplace(action_name, action);
    }

    for (auto const& action_name_view : Entries) {
        auto const action_name = Glib::ustring{ std::string{ action_name_view } };
        auto const action = Gio::SimpleAction::create(action_name);
        action->signal_activate().connect(
            [a = action.get(), callback_user_data](auto const& /*value*/) { action_cb(*a, callback_user_data); });
        action_group->add_action(action);
        key_to_action.try_emplace(action_name, action);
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

namespace
{

[[nodiscard]] Glib::RefPtr<Gio::SimpleAction> get_action(Glib::ustring const& name)
{
    return key_to_action.at(name);
}

} // namespace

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
