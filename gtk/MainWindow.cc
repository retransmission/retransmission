// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include "MainWindow.h"

#include "Actions.h"
#include "FilterBar.h"
#include "GtkCompat.h"
#include "Prefs.h"
#include "PrefsDialog.h"
#include "Session.h"
#include "Torrent.h"
#include "Utils.h"

#if !GTKMM_CHECK_VERSION(4, 0, 0)
#include "TorrentCellRenderer.h"
#endif

#include <libtransmission-app/display-modes.h>
#include <libtransmission-app/option-ranges.h>
#include <libtransmission-app/transfer-stats.h>

#include <libtransmission/transmission.h>
#include <libtransmission/values.h>

#include <gdkmm/cursor.h>
#include <gdkmm/rectangle.h>
#include <gtkmm/button.h>
#include <gtkmm/image.h>
#include <gtkmm/label.h>
#include <gtkmm/menubutton.h>
#include <gtkmm/scrolledwindow.h>
#include <gtkmm/togglebutton.h>
#include <gtkmm/treemodel.h>
#include <gtkmm/treeview.h>
#include <gtkmm/widget.h>
#include <gtkmm/window.h>

#include <giomm/menu.h>
#include <giomm/menuitem.h>
#include <giomm/menumodel.h>
#include <giomm/simpleaction.h>
#include <giomm/simpleactiongroup.h>

#include <glibmm/i18n.h>
#include <glibmm/main.h>
#include <glibmm/miscutils.h>
#include <glibmm/ustring.h>
#include <glibmm/variant.h>

#include <sigslot/signal.hpp>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/listitemfactory.h>
#include <gtkmm/multiselection.h>
#include <gtkmm/popovermenu.h>
#else
#include <gdkmm/display.h>
#include <gdkmm/window.h>
#include <gtkmm/menu.h>
#include <gtkmm/treeselection.h>
#include <gtkmm/treeviewcolumn.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <string>

using namespace std::string_literals;
using namespace std::string_view_literals;
using namespace tr::Values;
using tr::app::Prefs;
using tr::app::StatsMode;
using tr::app::StatsModeCount;

using VariantInt = Glib::Variant<int>;
using VariantDouble = Glib::Variant<double>;
using VariantString = Glib::Variant<Glib::ustring>;

namespace
{

auto constexpr OptionsMenuActionGroupName = "options-menu"sv;
auto constexpr StatsMenuActionGroupName = "stats-menu"sv;

} // namespace

class MainWindow::Impl
{
    struct OptionMenuInfo {
        Glib::RefPtr<Gio::SimpleAction> action;
        Glib::RefPtr<Gio::MenuItem> on_item;
        Glib::RefPtr<Gio::Menu> section;
    };

    using TorrentView = IF_GTKMM4(Gtk::ListView, Gtk::TreeView);
    using TorrentViewSelection = IF_GTKMM4(Gtk::MultiSelection, Gtk::TreeSelection);

public:
    Impl(
        MainWindow& window,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Gio::ActionGroup> const& actions,
        Glib::RefPtr<Session> const& core,
        Prefs& prefs);
    ~Impl();
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;

    [[nodiscard]] Glib::RefPtr<TorrentViewSelection> get_selection() const;

    void refresh();

    void prefsChanged(tr_quark key);

    [[nodiscard]] auto& signal_selection_changed()
    {
        return signal_selection_changed_;
    }

private:
    void init_view(TorrentView* view, Glib::RefPtr<FilterBar::Model> const& model);

    [[nodiscard]] Glib::RefPtr<Gio::MenuModel> createOptionsMenu();
    [[nodiscard]] Glib::RefPtr<Gio::MenuModel> createSpeedMenu(
        Glib::RefPtr<Gio::SimpleActionGroup> const& actions,
        tr_direction dir);
    [[nodiscard]] Glib::RefPtr<Gio::MenuModel> createRatioMenu(Glib::RefPtr<Gio::SimpleActionGroup> const& actions);

    [[nodiscard]] Glib::RefPtr<Gio::MenuModel> createStatsMenu();

    void on_popup_menu(double event_x, double event_y);

    void onSpeedToggled(std::string const& action_name, tr_direction dir, bool enabled);
    void onSpeedSet(tr_direction dir, int KBps);

    void onRatioToggled(std::string const& action_name, bool enabled);
    void onRatioSet(double ratio);

    void updateStats();
    void updateSpeeds();

    void syncAltSpeedButton();

    void update_filter_notice(guint visible_count);

    // the title and the network indicator name the daemon, while there is one
    void refresh_daemon_indicators();
    void refresh_network_indicator() const;

    void onOptionsClicked();
    void alt_speed_toggled_cb();

private:
    MainWindow& window_;
    Glib::RefPtr<Session> const core_;
    Prefs& prefs_;

    sigc::signal<void()> signal_selection_changed_;

    Glib::RefPtr<Gio::ActionGroup> options_actions_;

    std::array<OptionMenuInfo, 2> speed_menu_info_;
    OptionMenuInfo ratio_menu_info_;

#if GTKMM_CHECK_VERSION(4, 0, 0)
    Glib::RefPtr<Gtk::ListItemFactory> item_factory_compact_;
    Glib::RefPtr<Gtk::ListItemFactory> item_factory_full_;
    Glib::RefPtr<Gtk::MultiSelection> selection_;
#else
    TorrentCellRenderer* renderer_ = nullptr;
    Gtk::TreeViewColumn* column_ = nullptr;
#endif

    Gtk::ScrolledWindow* scroll_ = nullptr;
    TorrentView* view_ = nullptr;
    Gtk::Widget* toolbar_ = nullptr;
    FilterBar* filter_;
    Gtk::Label* filter_notice_ = nullptr;
    Gtk::Widget* status_ = nullptr;
    Gtk::Label* ul_lb_ = nullptr;
    Gtk::Label* dl_lb_ = nullptr;
    Gtk::Label* stats_lb_ = nullptr;
    Gtk::Image* alt_speed_image_ = nullptr;
    Gtk::ToggleButton* alt_speed_button_ = nullptr;
    Gtk::Button* network_button_ = nullptr;
    Gtk::Image* network_image_ = nullptr;
    sigc::connection pref_handler_id_;
    sigc::connection network_timer_;
    sigslot::scoped_connection source_changed_tag_;
    sigslot::scoped_connection stopped_tag_;
    IF_GTKMM4(Gtk::PopoverMenu*, Gtk::Menu*) popup_menu_ = nullptr;
};

/***
****
***/

void MainWindow::Impl::on_popup_menu([[maybe_unused]] double event_x, [[maybe_unused]] double event_y)
{
    if (popup_menu_ == nullptr) {
        auto const menu = gtr_action_get_object<Gio::Menu>("main-window-popup");

#if GTKMM_CHECK_VERSION(4, 0, 0)
        popup_menu_ = Gtk::make_managed<Gtk::PopoverMenu>(menu, Gtk::PopoverMenu::Flags::NESTED);
        popup_menu_->set_parent(*view_);
        popup_menu_->set_has_arrow(false);
        popup_menu_->set_halign(view_->get_direction() == Gtk::TextDirection::RTL ? Gtk::Align::END : Gtk::Align::START);

        view_->signal_destroy().connect([this] {
            popup_menu_->unparent();
            popup_menu_ = nullptr;
        });
#else
        popup_menu_ = Gtk::make_managed<Gtk::Menu>(menu);
        popup_menu_->attach_to_widget(window_);
#endif
    }

#if GTKMM_CHECK_VERSION(4, 0, 0)
    popup_menu_->set_pointing_to({ static_cast<int>(event_x), static_cast<int>(event_y), 1, 1 });
    popup_menu_->popup();
#else
    popup_menu_->popup_at_pointer(nullptr);
#endif
}

namespace
{

#if GTKMM_CHECK_VERSION(4, 0, 0)

class GtrStrvBuilderDeleter
{
public:
    void operator()(GStrvBuilder* builder) const
    {
        if (builder != nullptr) {
            g_strv_builder_unref(builder);
        }
    }
};

using GtrStrvBuilderPtr = std::unique_ptr<GStrvBuilder, GtrStrvBuilderDeleter>;

GStrv gtr_strv_join(GObject* /*object*/, GStrv lhs, GStrv rhs)
{
    auto const builder = GtrStrvBuilderPtr(g_strv_builder_new());
    if (builder == nullptr) {
        return nullptr;
    }

    g_strv_builder_addv(builder.get(), const_cast<char const**>(lhs)); // NOLINT(cppcoreguidelines-pro-type-const-cast)
    g_strv_builder_addv(builder.get(), const_cast<char const**>(rhs)); // NOLINT(cppcoreguidelines-pro-type-const-cast)

    return g_strv_builder_end(builder.get());
}

#else

bool tree_view_search_equal_func(
    Glib::RefPtr<Gtk::TreeModel> const& /*model*/,
    int /*column*/,
    Glib::ustring const& key,
    Gtk::TreeModel::const_iterator const& iter)
{
    static auto const& self_col = Torrent::get_columns().self;

    auto const name = iter->get_value(self_col)->get_name_collated();
    return name.find(key.lowercase()) == Glib::ustring::npos;
}

#endif

} // namespace

void MainWindow::Impl::init_view(TorrentView* view, Glib::RefPtr<FilterBar::Model> const& model)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto const create_builder_list_item_factory = [](std::string const& filename) {
        auto builder_scope = Glib::wrap(G_OBJECT(gtk_builder_cscope_new()));
        gtk_builder_cscope_add_callback(GTK_BUILDER_CSCOPE(builder_scope->gobj()), gtr_strv_join);

        return Glib::wrap(gtk_builder_list_item_factory_new_from_resource(
            GTK_BUILDER_SCOPE(builder_scope->gobj()),
            gtr_get_full_resource_path(filename).c_str()));
    };

    item_factory_compact_ = create_builder_list_item_factory("TorrentListItemCompact.ui"s);
    item_factory_full_ = create_builder_list_item_factory("TorrentListItemFull.ui"s);

    view->signal_activate().connect([](guint /*position*/) { gtr_action_activate("show-torrent-properties"); });

    selection_ = Gtk::MultiSelection::create(model);
    selection_->signal_selection_changed().connect(
        [this](guint /*position*/, guint /*n_items*/) { signal_selection_changed_.emit(); });

    view->set_factory(prefs_.get<bool>(TR_KEY_compact_view) ? item_factory_compact_ : item_factory_full_);
    view->set_model(selection_);
#else
    static auto const& torrent_cols = Torrent::get_columns();

    view->set_search_column(torrent_cols.name_collated);
    view->set_search_equal_func(&tree_view_search_equal_func);

    column_ = view->get_column(0);

    renderer_ = Gtk::make_managed<TorrentCellRenderer>();
    column_->pack_start(*renderer_, false);
    column_->add_attribute(renderer_->property_torrent(), torrent_cols.self);

    view->signal_popup_menu().connect_notify([this] { on_popup_menu(0, 0); });
    view->signal_row_activated().connect(
        [](auto const& /*path*/, auto* /*column*/) { gtr_action_activate("show-torrent-properties"); });

    view->set_model(model);

    view->get_selection()->signal_changed().connect([this] { signal_selection_changed_.emit(); });
#endif

    setup_item_view_button_event_handling(
        *view,
        [this, view](guint /*button*/, TrGdkModifierType /*state*/, double view_x, double view_y, bool context_menu_requested) {
            return on_item_view_button_pressed(
                *view,
                view_x,
                view_y,
                context_menu_requested,
                sigc::mem_fun(*this, &Impl::on_popup_menu));
        },
        [view](double view_x, double view_y) { return on_item_view_button_released(*view, view_x, view_y); });
}

void MainWindow::Impl::prefsChanged(tr_quark const key)
{
    switch (key) {
    case TR_KEY_compact_view:
#if GTKMM_CHECK_VERSION(4, 0, 0)
        view_->set_factory(prefs_.get<bool>(key) ? item_factory_compact_ : item_factory_full_);
#else
        renderer_->property_compact() = prefs_.get<bool>(key);
        /* since the cell size has changed, we need gtktreeview to revalidate
         * its fixed-height mode values. Unfortunately there's not an API call
         * for that, but this seems to work */
        view_->set_fixed_height_mode(false);
        view_->set_row_separator_func({});
        view_->unset_row_separator_func();
        view_->set_fixed_height_mode(true);
#endif
        break;

    case TR_KEY_show_statusbar:
        status_->set_visible(prefs_.get<bool>(key));
        break;

    case TR_KEY_show_filterbar:
        filter_->set_visible(prefs_.get<bool>(key));
        break;

    case TR_KEY_show_toolbar:
        toolbar_->set_visible(prefs_.get<bool>(key));
        break;

    case TR_KEY_statusbar_stats:
        refresh();
        break;

    case TR_KEY_alt_speed_enabled:
    case TR_KEY_alt_speed_up:
    case TR_KEY_alt_speed_down:
        syncAltSpeedButton();
        break;

    default:
        break;
    }
}

MainWindow::Impl::~Impl()
{
    network_timer_.disconnect();
    pref_handler_id_.disconnect();
}

void MainWindow::Impl::update_filter_notice(guint const visible_count)
{
    auto const count = core_->get_model()->get_n_items();
    filter_notice_->set_visible(visible_count != count);

    if (visible_count != count) {
        filter_notice_->set_text(
            fmt::format(
                fmt::runtime(ngettext(
                    "Showing {visible_count:L} of {count:L} torrent",
                    "Showing {visible_count:L} of {count:L} torrents",
                    count)),
                fmt::arg("visible_count", visible_count),
                fmt::arg("count", count)));
    }
}

void MainWindow::Impl::syncAltSpeedButton()
{
    bool const b = prefs_.get<bool>(TR_KEY_alt_speed_enabled);
    alt_speed_button_->set_active(b);
    alt_speed_button_->set_tooltip_text(
        fmt::format(
            fmt::runtime(
                b ? _("Click to disable Alternative Speed Limits\n ({download_speed} down, {upload_speed} up)") :
                    _("Click to enable Alternative Speed Limits\n ({download_speed} down, {upload_speed} up)")),
            fmt::arg("download_speed", Speed{ prefs_.get<size_t>(TR_KEY_alt_speed_down), Speed::Units::KByps }.to_string()),
            fmt::arg("upload_speed", Speed{ prefs_.get<size_t>(TR_KEY_alt_speed_up), Speed::Units::KByps }.to_string())));
}

void MainWindow::Impl::alt_speed_toggled_cb()
{
    core_->set_pref(TR_KEY_alt_speed_enabled, alt_speed_button_->get_active());
}

/***
****  Speed limit menu
***/

void MainWindow::Impl::onSpeedToggled(std::string const& action_name, tr_direction dir, bool enabled)
{
    options_actions_->change_action_state(action_name, VariantInt::create(enabled ? 1 : 0));
    core_->set_pref(dir == tr_direction::Up ? TR_KEY_speed_limit_up_enabled : TR_KEY_speed_limit_down_enabled, enabled);
}

void MainWindow::Impl::onSpeedSet(tr_direction dir, int KBps)
{
    core_->set_pref(dir == tr_direction::Up ? TR_KEY_speed_limit_up : TR_KEY_speed_limit_down, KBps);
    core_->set_pref(dir == tr_direction::Up ? TR_KEY_speed_limit_up_enabled : TR_KEY_speed_limit_down_enabled, true);
}

Glib::RefPtr<Gio::MenuModel> MainWindow::Impl::createSpeedMenu(
    Glib::RefPtr<Gio::SimpleActionGroup> const& actions,
    tr_direction dir)
{
    auto& info = speed_menu_info_.at(static_cast<uint8_t>(dir));

    auto m = Gio::Menu::create();

    auto const action_name = fmt::format("speed-limit-{}", dir == tr_direction::Up ? "up" : "down");
    auto const full_action_name = fmt::format("{}.{}", OptionsMenuActionGroupName, action_name);
    info.action = actions->add_action_radio_integer(
        action_name,
        [this, action_name, dir](int value) { onSpeedToggled(action_name, dir, value != 0); },
        0);

    info.section = Gio::Menu::create();

    auto speedlimit_off_item = Gio::MenuItem::create(_("Unlimited"), full_action_name);
    speedlimit_off_item->set_action_and_target(full_action_name, VariantInt::create(0));
    info.section->append_item(speedlimit_off_item);

    info.on_item = Gio::MenuItem::create("...", full_action_name);
    info.on_item->set_action_and_target(full_action_name, VariantInt::create(1));
    info.section->append_item(info.on_item);

    m->append_section(info.section);
    auto section = Gio::Menu::create();

    auto const stock_action_name = fmt::format("{}-stock", action_name);
    auto const full_stock_action_name = fmt::format("{}.{}", OptionsMenuActionGroupName, stock_action_name);
    actions->add_action_with_parameter(
        stock_action_name,
        VariantInt::variant_type(),
        [this, dir](Glib::VariantBase const& value) {
            onSpeedSet(dir, Glib::VariantBase::cast_dynamic<VariantInt>(value).get());
        });

    for (auto const KBps : tr::app::StockSpeedLimits) {
        auto item = Gio::MenuItem::create(Speed{ KBps, Speed::Units::KByps }.to_string(), full_stock_action_name);
        item->set_action_and_target(full_stock_action_name, VariantInt::create(KBps));
        section->append_item(item);
    }

    m->append_section(section);
    return m;
}

/***
****  Speed limit menu
***/

void MainWindow::Impl::onRatioToggled(std::string const& action_name, bool enabled)
{
    options_actions_->change_action_state(action_name, VariantInt::create(enabled ? 1 : 0));
    core_->set_pref(TR_KEY_seed_ratio_limited, enabled);
}

void MainWindow::Impl::onRatioSet(double ratio)
{
    core_->set_pref(TR_KEY_seed_ratio_limit, ratio);
    core_->set_pref(TR_KEY_seed_ratio_limited, true);
}

Glib::RefPtr<Gio::MenuModel> MainWindow::Impl::createRatioMenu(Glib::RefPtr<Gio::SimpleActionGroup> const& actions)
{
    auto& info = ratio_menu_info_;

    auto m = Gio::Menu::create();

    auto const action_name = "ratio-limit"s;
    auto const full_action_name = fmt::format("{}.{}", OptionsMenuActionGroupName, action_name);
    info.action = actions->add_action_radio_integer(
        action_name,
        [this, action_name](int value) { onRatioToggled(action_name, value != 0); },
        0);

    info.section = Gio::Menu::create();

    auto ratio_off_item = Gio::MenuItem::create(_("Seed Forever"), full_action_name);
    ratio_off_item->set_action_and_target(full_action_name, VariantInt::create(0));
    info.section->append_item(ratio_off_item);

    info.on_item = Gio::MenuItem::create("...", full_action_name);
    info.on_item->set_action_and_target(full_action_name, VariantInt::create(1));
    info.section->append_item(info.on_item);

    m->append_section(info.section);
    auto section = Gio::Menu::create();

    auto const stock_action_name = fmt::format("{}-stock", action_name);
    auto const full_stock_action_name = fmt::format("{}.{}", OptionsMenuActionGroupName, stock_action_name);
    actions->add_action_with_parameter(
        stock_action_name,
        VariantDouble::variant_type(),
        [this](Glib::VariantBase const& value) { onRatioSet(Glib::VariantBase::cast_dynamic<VariantDouble>(value).get()); });

    for (auto const ratio : tr::app::StockSeedRatioLimits) {
        auto item = Gio::MenuItem::create(Ratio::from_double(ratio).to_string(), full_stock_action_name);
        item->set_action_and_target(full_stock_action_name, VariantDouble::create(ratio));
        section->append_item(item);
    }

    m->append_section(section);
    return m;
}

/***
****  Option menu
***/

Glib::RefPtr<Gio::MenuModel> MainWindow::Impl::createOptionsMenu()
{
    auto top = Gio::Menu::create();
    auto actions = Gio::SimpleActionGroup::create();

    auto section = Gio::Menu::create();
    section->append_submenu(_("Limit Download Speed"), createSpeedMenu(actions, tr_direction::Down));
    section->append_submenu(_("Limit Upload Speed"), createSpeedMenu(actions, tr_direction::Up));
    top->append_section(section);

    section = Gio::Menu::create();
    section->append_submenu(_("Stop Seeding at Ratio"), createRatioMenu(actions));
    top->append_section(section);

    window_.insert_action_group(std::string(OptionsMenuActionGroupName), actions);
    options_actions_ = actions;

    return top;
}

void MainWindow::Impl::onOptionsClicked()
{
    auto const update_menu = [this](OptionMenuInfo& info, Glib::ustring const& new_on_label, tr_quark on_off_key) {
        if (auto on_label = Glib::VariantBase::cast_dynamic<VariantString>(info.on_item->get_attribute_value("label")).get();
            on_label != new_on_label) {
            info.on_item->set_label(new_on_label);

            // Items aren't refed by menu on insert but their attributes copied instead, so need to replace.
            // (see https://docs.gtk.org/gio/method.Menu.insert_item.html)
            info.section->remove(info.section->get_n_items() - 1);
            info.section->append_item(info.on_item);
        }

        info.action->change_state(prefs_.get<bool>(on_off_key) ? 1 : 0);
    };

    update_menu(
        speed_menu_info_[static_cast<uint8_t>(tr_direction::Down)],
        Speed{ prefs_.get<size_t>(TR_KEY_speed_limit_down), Speed::Units::KByps }.to_string(),
        TR_KEY_speed_limit_down_enabled);

    update_menu(
        speed_menu_info_[static_cast<uint8_t>(tr_direction::Up)],
        Speed{ prefs_.get<size_t>(TR_KEY_speed_limit_up), Speed::Units::KByps }.to_string(),
        TR_KEY_speed_limit_up_enabled);

    update_menu(
        ratio_menu_info_,
        fmt::format(
            fmt::runtime(_("Stop at Ratio ({ratio})")),
            fmt::arg("ratio", Ratio::from_double(prefs_.get<double>(TR_KEY_seed_ratio_limit)).to_string())),
        TR_KEY_seed_ratio_limited);
}

Glib::RefPtr<Gio::MenuModel> MainWindow::Impl::createStatsMenu()
{
    using StatsType = gint32;
    using StatsVariant = Glib::Variant<StatsType>;

    auto const to_var = [](auto const mode) {
        return StatsVariant::create(static_cast<StatsType>(mode));
    };

    // build the action group
    static auto constexpr Key = TR_KEY_statusbar_stats;
    auto const action_name = "stats-mode"s;
    auto const current_value = prefs_.get<StatsMode>(Key);
    auto actions = Gio::SimpleActionGroup::create();
    actions->add_action_radio_integer(
        action_name,
        [this, action_name, actions, to_var](gint32 const ival) {
            actions->change_action_state(action_name, to_var(ival));
            core_->set_pref(Key, static_cast<StatsMode>(ival));
        },
        static_cast<StatsType>(current_value));

    // build the menu
    auto const full_action_name = fmt::format("{}.{}", StatsMenuActionGroupName, action_name);
    auto top = Gio::Menu::create();
    auto const stats_modes = std::array<std::pair<StatsMode, char const*>, StatsModeCount>({ {
        { StatsMode::TotalRatio, N_("Total Ratio") },
        { StatsMode::SessionRatio, N_("Session Ratio") },
        { StatsMode::TotalTransfer, N_("Total Transfer") },
        { StatsMode::SessionTransfer, N_("Session Transfer") },
    } });
    for (auto const& [mode, display_name] : stats_modes) {
        auto item = Gio::MenuItem::create(_(display_name), full_action_name);
        item->set_action_and_target(full_action_name, to_var(mode));
        top->append_item(item);
    }

    window_.insert_action_group(std::string(StatsMenuActionGroupName), actions);

    return top;
}

/***
****  PUBLIC
***/

std::unique_ptr<MainWindow> MainWindow::create(
    Gtk::Application& app,
    Glib::RefPtr<Gio::ActionGroup> const& actions,
    Glib::RefPtr<Session> const& core,
    Prefs& prefs)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("MainWindow.ui"));
    return std::unique_ptr<MainWindow>(gtr_get_widget_derived<MainWindow>(builder, "MainWindow", app, actions, core, prefs));
}

MainWindow::MainWindow(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Application& app,
    Glib::RefPtr<Gio::ActionGroup> const& actions,
    Glib::RefPtr<Session> const& core,
    Prefs& prefs)
    : Gtk::ApplicationWindow(cast_item)
    , impl_(std::make_unique<Impl>(*this, builder, actions, core, prefs))
{
    app.add_window(*this);
}

void MainWindow::Impl::refresh_daemon_indicators()
{
    auto const endpoint = core_->daemon_endpoint();

    if (endpoint) {
        window_.set_title(
            fmt::format(
                fmt::runtime(_("{appname} - {host}:{port}")),
                fmt::arg("appname", Glib::get_application_name().raw()),
                fmt::arg("host", endpoint->host),
                fmt::arg("port", endpoint->port)));
    } else {
        window_.set_title(Glib::get_application_name());
    }

    network_timer_.disconnect();
    network_button_->set_visible(endpoint.has_value());
    if (endpoint) {
        refresh_network_indicator();
        network_timer_ = Glib::signal_timeout().connect_seconds(
            [this] {
                refresh_network_indicator();
                return true;
            },
            1U);
    }
}

void MainWindow::Impl::refresh_network_indicator() const
{
    using Status = tr::app::Session::ConnectionStatus;
    auto const status = core_->connection_status();

    auto const icon_name = [&status] {
        switch (status.activity) {
        case Status::Activity::Error:
            return "network-error-symbolic";
        case Status::Activity::SendingAndReceiving:
            return "network-transmit-receive-symbolic";
        case Status::Activity::Sending:
            return "network-transmit-symbolic";
        case Status::Activity::Receiving:
            return "network-receive-symbolic";
        case Status::Activity::Idle:
            break;
        }
        return "network-idle-symbolic";
    }();
#if GTKMM_CHECK_VERSION(4, 0, 0)
    network_image_->set_from_icon_name(icon_name);
#else
    network_image_->set_from_icon_name(icon_name, Gtk::ICON_SIZE_MENU);
#endif

    auto const endpoint = core_->daemon_endpoint();
    auto const host = endpoint ? endpoint->host : std::string{};
    auto const health = [&status, &host, this] -> std::string {
        switch (status.health) {
        case Status::Health::Error:
            if (auto const& error = core_->network_error()) {
                return Session::error_text(*error);
            }
            return {};
        case Status::Health::NoReplyYet:
            return fmt::format(fmt::runtime(_("{host} has not responded yet")), fmt::arg("host", host));
        case Status::Health::Responding:
            return fmt::format(fmt::runtime(_("{host} is responding")), fmt::arg("host", host));
        case Status::Health::LastResponded:
            return fmt::format(
                fmt::runtime(_("{host} last responded {time_span} ago")),
                fmt::arg("host", host),
                fmt::arg("time_span", tr_format_time(status.since_last_reply.count())));
        case Status::Health::NotResponding:
            break;
        }
        return fmt::format(fmt::runtime(_("{host} is not responding")), fmt::arg("host", host));
    }();

    network_button_->set_tooltip_text(fmt::format("{:s}\n{:s}", health, _("Click to change the session")));
}

MainWindow::~MainWindow() = default;

MainWindow::Impl::Impl(
    MainWindow& window,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Gio::ActionGroup> const& actions,
    Glib::RefPtr<Session> const& core,
    Prefs& prefs)
    : window_(window)
    , core_(core)
    , prefs_(prefs)
    , scroll_(gtr_get_widget<Gtk::ScrolledWindow>(builder, "torrents_view_scroll"))
    , view_(gtr_get_widget<TorrentView>(builder, "torrents_view"))
    , toolbar_(gtr_get_widget<Gtk::Widget>(builder, "toolbar"))
    , filter_(gtr_get_widget_derived<FilterBar>(builder, "filterbar", core_, prefs_))
    , filter_notice_(gtr_get_widget<Gtk::Label>(builder, "filter_notice_label"))
    , status_(gtr_get_widget<Gtk::Widget>(builder, "statusbar"))
    , ul_lb_(gtr_get_widget<Gtk::Label>(builder, "upload_speed_label"))
    , dl_lb_(gtr_get_widget<Gtk::Label>(builder, "download_speed_label"))
    , stats_lb_(gtr_get_widget<Gtk::Label>(builder, "statistics_label"))
    , alt_speed_image_(gtr_get_widget<Gtk::Image>(builder, "alt_speed_button_image"))
    , alt_speed_button_(gtr_get_widget<Gtk::ToggleButton>(builder, "alt_speed_button"))
    , network_button_(gtr_get_widget<Gtk::Button>(builder, "network_button"))
    , network_image_(gtr_get_widget<Gtk::Image>(builder, "network_button_image"))
{
    /* make the window */
    window.set_default_size(prefs_.get<int>(TR_KEY_main_window_width), prefs_.get<int>(TR_KEY_main_window_height));
#if !GTKMM_CHECK_VERSION(4, 0, 0)
    window.move(prefs_.get<int>(TR_KEY_main_window_x), prefs_.get<int>(TR_KEY_main_window_y));
#endif

    if (prefs_.get<bool>(TR_KEY_main_window_is_maximized)) {
        window.maximize();
    }

    window.insert_action_group("win", actions);

    /**
    *** Statusbar
    **/

    /* gear */
    auto* gear_button = gtr_get_widget<Gtk::MenuButton>(builder, "gear_button");
    gear_button->set_menu_model(createOptionsMenu());
#if GTKMM_CHECK_VERSION(4, 0, 0)
    for (auto* child = gear_button->get_first_child(); child != nullptr; child = child->get_next_sibling()) {
        if (auto* popover = dynamic_cast<Gtk::Popover*>(child); popover != nullptr) {
            popover->signal_show().connect([this] { onOptionsClicked(); }, false);
            break;
        }
    }
#else
    gear_button->signal_clicked().connect([this] { onOptionsClicked(); }, false);
#endif

    /* turtle */
    alt_speed_button_->signal_toggled().connect(sigc::mem_fun(*this, &Impl::alt_speed_toggled_cb));

    /* ratio selector */
    auto* ratio_button = gtr_get_widget<Gtk::MenuButton>(builder, "ratio_button");
    ratio_button->set_menu_model(createStatsMenu());

    /**
    *** Workarea
    **/

    init_view(view_, filter_->get_filter_model());
    filter_->signal_visible_count_changed().connect(sigc::mem_fun(*this, &Impl::update_filter_notice));

    {
        // size the speed labels to fit any speed, so they keep their width as the speeds change
        auto width = 0;
        auto height = 0;
        for (auto const& sample : tr::app::speed_label_width_samples()) {
            auto sample_width = 0;
            auto sample_height = 0;
            ul_lb_->create_pango_layout(sample)->get_pixel_size(sample_width, sample_height);
            width = std::max(width, sample_width);
            height = std::max(height, sample_height);
        }
        ul_lb_->set_size_request(width, height);
        dl_lb_->set_size_request(width, height);
    }

    /* listen for prefs changes that affect the window */
    prefsChanged(TR_KEY_compact_view);
    prefsChanged(TR_KEY_show_filterbar);
    prefsChanged(TR_KEY_show_statusbar);
    prefsChanged(TR_KEY_statusbar_stats);
    prefsChanged(TR_KEY_show_toolbar);
    prefsChanged(TR_KEY_alt_speed_enabled);
    pref_handler_id_ = core_->signal_prefs_changed().connect(sigc::mem_fun(*this, &Impl::prefsChanged));

    refresh_daemon_indicators();
    source_changed_tag_ = core_->source_changed.connect_scoped(&Impl::refresh_daemon_indicators, this);
    stopped_tag_ = core_->stopped.connect_scoped(&Impl::refresh_daemon_indicators, this);

    refresh();

#if !GTKMM_CHECK_VERSION(4, 0, 0)
    /* prevent keyboard events being sent to the window first */
    window.signal_key_press_event().connect(
        [this](GdkEventKey* event) { return gtk_window_propagate_key_event(static_cast<Gtk::Window&>(window_).gobj(), event); },
        false);
    window.signal_key_release_event().connect(
        [this](GdkEventKey* event) { return gtk_window_propagate_key_event(static_cast<Gtk::Window&>(window_).gobj(), event); },
        false);
#endif
}

void MainWindow::Impl::updateStats()
{
    auto const stats = tr::app::statusbar_stats(
        prefs_.get<StatsMode>(TR_KEY_statusbar_stats),
        core_->stats(),
        core_->cumulative_stats());

    switch (stats.phrase) {
    case tr::app::StatusbarStats::Phrase::Ratio:
        stats_lb_->set_text(fmt::format(fmt::runtime(_("Ratio: {ratio}")), fmt::arg("ratio", stats.ratio.to_string())));
        break;

    case tr::app::StatusbarStats::Phrase::Transfer:
        stats_lb_->set_text(
            fmt::format(
                fmt::runtime(_("Down: {downloaded_size}, Up: {uploaded_size}")),
                fmt::arg("downloaded_size", tr_strlsize(stats.downloaded)),
                fmt::arg("uploaded_size", tr_strlsize(stats.uploaded))));
        break;
    }
}

void MainWindow::Impl::updateSpeeds()
{
    auto const stats = tr::app::transfer_stats(core_->torrents());

    dl_lb_->set_text(tr::app::speed_down_text(stats.speed_down));
    dl_lb_->set_visible(stats.shows_speed_down);

    ul_lb_->set_text(tr::app::speed_up_text(stats.speed_up));
    ul_lb_->set_visible(stats.shows_speed_up);
}

void MainWindow::refresh()
{
    impl_->refresh();
}

void MainWindow::Impl::refresh()
{
    updateSpeeds();
    updateStats();
}

Glib::RefPtr<MainWindow::Impl::TorrentViewSelection> MainWindow::Impl::get_selection() const
{
    return IF_GTKMM4(selection_, view_->get_selection());
}

void MainWindow::for_each_selected_torrent(std::function<void(Glib::RefPtr<Torrent> const&)> const& callback) const
{
    for_each_selected_torrent_until(sigc::bind_return(callback, false));
}

bool MainWindow::for_each_selected_torrent_until(std::function<bool(Glib::RefPtr<Torrent> const&)> const& callback) const
{
    auto const selection = impl_->get_selection();
    auto const model = selection->get_model();
    bool result = false;

#if GTKMM_CHECK_VERSION(4, 0, 0)
    for (auto const selected_items = selection->get_selection(); auto const position : *selected_items) {
        if (callback(gtr_ptr_dynamic_cast<Torrent>(model->get_object(position)))) {
            result = true;
            break;
        }
    }
#else
    static auto const& self_col = Torrent::get_columns().self;

    for (auto const& path : selection->get_selected_rows()) {
        auto const torrent = Glib::make_refptr_for_instance(model->get_iter(path)->get_value(self_col));
        torrent->reference();
        if (callback(torrent)) {
            result = true;
            break;
        }
    }
#endif

    return result;
}

void MainWindow::select_all()
{
    impl_->get_selection()->select_all();
}

void MainWindow::unselect_all()
{
    impl_->get_selection()->unselect_all();
}

void MainWindow::set_busy(bool isBusy)
{
    if (get_realized()) {
#if GTKMM_CHECK_VERSION(4, 0, 0)
        auto const cursor = isBusy ? Gdk::Cursor::create(Glib::ustring("wait")) : Glib::RefPtr<Gdk::Cursor>();
        set_cursor(cursor);
#else
        auto const display = get_display();
        auto const cursor = isBusy ? Gdk::Cursor::create(display, Gdk::WATCH) : Glib::RefPtr<Gdk::Cursor>();
        get_window()->set_cursor(cursor);
        display->flush();
#endif
    }
}

sigc::signal<void()>& MainWindow::signal_selection_changed()
{
    return impl_->signal_selection_changed();
}
