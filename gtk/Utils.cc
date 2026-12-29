// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Utils.h"

#include <libtransmission-app/duration.h>
#include <libtransmission-app/interop.h>
#include <libtransmission-app/rpc-client.h>

#include <libtransmission/announce-list.h>
#include <libtransmission/macros.h>
#include <libtransmission/quark.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/types.h> // TR_PRI_*
#include <libtransmission/values.h>
#include <libtransmission/web-utils.h>

#include <gdkmm/display.h>
#include <gtkmm/cellrenderertext.h>
#include <gtkmm/liststore.h>
#include <gtkmm/messagedialog.h>
#include <gtkmm/textbuffer.h>
#include <gtkmm/textview.h>
#include <gtkmm/treemodel.h>
#include <gtkmm/treemodelcolumn.h>

#include <giomm/appinfo.h>
#include <giomm/asyncresult.h>
#include <giomm/file.h>

#include <glibmm/convert.h>
#include <glibmm/datetime.h>
#include <glibmm/error.h>
#include <glibmm/exceptionhandler.h>
#include <glibmm/i18n.h>
#include <glibmm/quark.h>
#include <glibmm/spawn.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gdkmm/clipboard.h>
#include <gtkmm/droptarget.h>
#include <gtkmm/eventcontroller.h>
#include <gtkmm/eventcontrollerfocus.h>
#include <gtkmm/gesture.h>
#include <gtkmm/gestureclick.h>

#include <glibmm/vectorutils.h>
#else
#include <gdkmm/dragcontext.h>
#include <gdkmm/window.h>
#include <gtkmm/clipboard.h>
#include <gtkmm/selectiondata.h>
#endif

#include <sigc++/adaptors/hide.h>

#include <fmt/format.h>

#include <algorithm>
#include <cmath> // std::isfinite(), std::lround(), std::pow(), std::round()
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtk/gtk.h>

#include <gdk/gdk.h>

#include <glib.h> // g_strtod(), g_unichar_*()

#if GTK_CHECK_VERSION(4, 0, 0) && defined(GDK_WINDOWING_X11)
#include <gdk/x11/gdkx.h>
#endif

using namespace std::literals;

using namespace tr::Values;

void gtr_message(std::string const& message)
{
    // NOLINTNEXTLINE(*-vararg)
    g_message("%s", message.c_str());
}

void gtr_warning(std::string const& message)
{
    // NOLINTNEXTLINE(*-vararg)
    g_warning("%s", message.c_str());
}

void gtr_run_on_ui_thread(std::function<void()> func)
{
    // g_idle_add_full() is thread-safe, and the one copy of `func` moves to the heap here
    // and dies on the GTK thread. Glib::SignalIdle::connect_once() would copy it per
    // slot, and the copies would die on the calling thread.
    using Func = std::function<void()>;

    g_idle_add_full(
        G_PRIORITY_DEFAULT_IDLE,
        [](gpointer data) -> gboolean {
            // GLib's dispatcher is C code, so an exception must stop here;
            // hand it to glibmm's handler, as its own idle callbacks do.
            try {
                (*static_cast<Func*>(data))();
            } catch (...) {
                Glib::exception_handlers_invoke();
            }

            return G_SOURCE_REMOVE;
        },
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        new Func{ std::move(func) },
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        [](gpointer data) { delete static_cast<Func*>(data); });
}

Glib::ustring tr_strlsize(tr::Values::Storage const& storage)
{
    return storage.is_zero() ? Q_("None") : storage.to_string();
}

Glib::ustring tr_strlsize(guint64 const n_bytes)
{
    return tr_strlsize(Storage{ n_bytes, Storage::Units::Bytes });
}

Glib::ustring gtr_format_torrent_size(
    tr::Values::Storage const& total,
    uint64_t const file_count,
    uint64_t const piece_count,
    std::optional<uint32_t> const piece_size)
{
    auto str = tr_strlsize(total);
    if (total.is_zero()) {
        return str;
    }

    if (file_count > 0U) {
        str = fmt::format(
            fmt::runtime(ngettext(
                "{total_size} in {file_count:L} file",
                "{total_size} in {file_count:L} files",
                gtr_plural_count(file_count))),
            fmt::arg("total_size", str),
            fmt::arg("file_count", file_count));
    }

    if (piece_count == 0U) {
        return str;
    }

    str += ' ';

    if (piece_size) {
        str += fmt::format(
            fmt::runtime(ngettext(
                "({piece_count:L} BitTorrent piece @ {piece_size})",
                "({piece_count:L} BitTorrent pieces @ {piece_size})",
                gtr_plural_count(piece_count))),
            fmt::arg("piece_count", piece_count),
            fmt::arg("piece_size", Memory{ *piece_size, Memory::Units::Bytes }.to_string()));
    } else {
        str += fmt::format(
            fmt::runtime(ngettext(
                "({piece_count:L} BitTorrent piece)",
                "({piece_count:L} BitTorrent pieces)",
                gtr_plural_count(piece_count))),
            fmt::arg("piece_count", piece_count));
    }

    return str;
}

std::optional<Glib::ustring> gtr_format_local_time(int64_t const timestamp, char const* const format)
{
    if (auto const dt = Glib::DateTime::create_now_local(timestamp); dt.gobj() != nullptr) {
        if (auto formatted = dt.format(format); !formatted.empty()) {
            return formatted;
        }
    }

    return {};
}

using DurationUnit = tr::app::Duration::Unit;

std::string tr_format_time_from_now(int64_t const seconds)
{
    auto const [unit, count] = tr::app::Duration::from_seconds(seconds);
    auto const plural = gtr_plural_count(count);

    switch (unit) {
    case DurationUnit::Days:
        return fmt::format(
            fmt::runtime(ngettext("{days_from_now:L} day from now", "{days_from_now:L} days from now", plural)),
            fmt::arg("days_from_now", count));

    case DurationUnit::Hours:
        return fmt::format(
            fmt::runtime(ngettext("{hours_from_now:L} hour from now", "{hours_from_now:L} hours from now", plural)),
            fmt::arg("hours_from_now", count));

    case DurationUnit::Minutes:
        return fmt::format(
            fmt::runtime(ngettext("{minutes_from_now:L} minute from now", "{minutes_from_now:L} minutes from now", plural)),
            fmt::arg("minutes_from_now", count));

    case DurationUnit::Seconds:
        return fmt::format(
            fmt::runtime(ngettext("{seconds_from_now:L} second from now", "{seconds_from_now:L} seconds from now", plural)),
            fmt::arg("seconds_from_now", count));
    }

    return {};
}

std::string tr_format_time_ago(int64_t const seconds)
{
    auto const [unit, count] = tr::app::Duration::from_seconds(seconds);
    auto const plural = gtr_plural_count(count);

    switch (unit) {
    case DurationUnit::Days:
        return fmt::format(
            fmt::runtime(ngettext("{days_ago:L} day ago", "{days_ago:L} days ago", plural)),
            fmt::arg("days_ago", count));

    case DurationUnit::Hours:
        return fmt::format(
            fmt::runtime(ngettext("{hours_ago:L} hour ago", "{hours_ago:L} hours ago", plural)),
            fmt::arg("hours_ago", count));

    case DurationUnit::Minutes:
        return fmt::format(
            fmt::runtime(ngettext("{minutes_ago:L} minute ago", "{minutes_ago:L} minutes ago", plural)),
            fmt::arg("minutes_ago", count));

    case DurationUnit::Seconds:
        return fmt::format(
            fmt::runtime(ngettext("{seconds_ago:L} second ago", "{seconds_ago:L} seconds ago", plural)),
            fmt::arg("seconds_ago", count));
    }

    return {};
}

std::string tr_format_time(int64_t const seconds)
{
    auto const [unit, count] = tr::app::Duration::from_seconds(seconds);
    auto const plural = gtr_plural_count(count);

    switch (unit) {
    case DurationUnit::Days:
        return fmt::format(fmt::runtime(ngettext("{days:L} day", "{days:L} days", plural)), fmt::arg("days", count));

    case DurationUnit::Hours:
        return fmt::format(fmt::runtime(ngettext("{hours:L} hour", "{hours:L} hours", plural)), fmt::arg("hours", count));

    case DurationUnit::Minutes:
        return fmt::format(
            fmt::runtime(ngettext("{minutes:L} minute", "{minutes:L} minutes", plural)),
            fmt::arg("minutes", count));

    case DurationUnit::Seconds:
        return fmt::format(
            fmt::runtime(ngettext("{seconds:L} second", "{seconds:L} seconds", plural)),
            fmt::arg("seconds", count));
    }

    return {};
}

std::string tr_format_time_left(int64_t const seconds)
{
    auto const [unit, count] = tr::app::Duration::from_seconds(seconds);
    auto const plural = gtr_plural_count(count);

    switch (unit) {
    case DurationUnit::Days:
        return fmt::format(
            fmt::runtime(ngettext("{days_left:L} day left", "{days_left:L} days left", plural)),
            fmt::arg("days_left", count));

    case DurationUnit::Hours:
        return fmt::format(
            fmt::runtime(ngettext("{hours_left:L} hour left", "{hours_left:L} hours left", plural)),
            fmt::arg("hours_left", count));

    case DurationUnit::Minutes:
        return fmt::format(
            fmt::runtime(ngettext("{minutes_left:L} minute left", "{minutes_left:L} minutes left", plural)),
            fmt::arg("minutes_left", count));

    case DurationUnit::Seconds:
        return fmt::format(
            fmt::runtime(ngettext("{seconds_left:L} second left", "{seconds_left:L} seconds left", plural)),
            fmt::arg("seconds_left", count));
    }

    return {};
}

std::string gtr_add_key(Glib::RefPtr<Gio::File> const& file)
{
    if (auto path = file->get_path(); !std::empty(path)) {
        return path;
    }

    auto uri = file->get_uri();

    // Gio::File turns `magnet:?...` into `magnet:///?...`
    if (auto constexpr BrokenMagnetLinkPrefix = "magnet:///?"sv; uri.starts_with(BrokenMagnetLinkPrefix)) {
        uri.replace(0, std::size(BrokenMagnetLinkPrefix), "magnet:?");
    }

    return uri;
}

bool on_item_view_button_pressed(
    Gtk::TreeView& view,
    double event_x,
    double event_y,
    bool context_menu_requested,
    std::function<void(double, double)> const& callback)
{
    if (context_menu_requested) {
        Gtk::TreeModel::Path path;

        if (auto const selection = view.get_selection();
            view.get_path_at_pos(static_cast<int>(event_x), static_cast<int>(event_y), path) && !selection->is_selected(path)) {
            selection->unselect_all();
            selection->select(path);
        }

        if (callback) {
            callback(event_x, event_y);
        }

        return true;
    }

    return false;
}

#if GTKMM_CHECK_VERSION(4, 0, 0)

namespace
{

// NOTE: Estimated position (`get_position_from_allocation` vfunc is private)
[[nodiscard]] std::optional<guint> get_position_from_allocation(Gtk::ListView& view, double const view_x, double const view_y)
{
    auto* child = view.pick(view_x, view_y);
    while (child != nullptr && child->get_css_name() != "row") {
        child = child->get_parent();
    }

    if (child == nullptr) {
        return {};
    }

    auto const model = view.get_model();
    auto const max_pos = model ? g_list_model_get_n_items(G_LIST_MODEL(model->gobj())) : std::numeric_limits<guint>::max();
    if (max_pos == 0U) {
        return {};
    }

    auto const vadjustment = view.get_vadjustment();
    auto const height = child->get_allocated_height();
    double top_x = 0;
    double top_y = 0;
    if (!vadjustment || height <= 0 || !child->translate_coordinates(view, 0, 0, top_x, top_y)) {
        return {};
    }

    auto const estimated = (top_y + vadjustment->get_value()) / height;
    if (!std::isfinite(estimated) || estimated < -0.5 || estimated >= static_cast<double>(max_pos)) {
        return {};
    }

    auto const pos = static_cast<guint>(std::lround(estimated));
    if (pos >= max_pos) {
        return {};
    }

    return pos;
}

} // namespace

bool on_item_view_button_pressed(
    Gtk::ListView& view,
    double event_x,
    double event_y,
    bool context_menu_requested,
    std::function<void(double, double)> const& callback)
{
    if (context_menu_requested) {
        if (auto const position = get_position_from_allocation(view, event_x, event_y); position.has_value()) {
            if (auto const selection_model = view.get_model();
                selection_model && !selection_model->is_selected(position.value())) {
                selection_model->select_item(position.value(), true);
            }
        }

        if (callback) {
            callback(event_x, event_y);
        }

        return true;
    }

    return false;
}

#endif

namespace
{

void on_item_view_button_released(Gtk::TreeView& view, double const event_x, double const event_y)
{
    if (event_x < 0.0 || event_y < 0.0) {
        return;
    }

    if (Gtk::TreeModel::Path path; !view.get_path_at_pos(static_cast<int>(event_x), static_cast<int>(event_y), path)) {
        view.get_selection()->unselect_all();
    }
}

#if GTKMM_CHECK_VERSION(4, 0, 0)

void on_item_view_button_released(Gtk::ListView& view, double const event_x, double const event_y)
{
    if (!get_position_from_allocation(view, event_x, event_y).has_value()) {
        if (auto const selection_model = view.get_model()) {
            selection_model->unselect_all();
        }
    }
}

#endif

#if GTKMM_CHECK_VERSION(4, 0, 0)

[[nodiscard]] std::pair<int, int> convert_widget_to_bin_window_coords(Gtk::TreeView const& view, int view_x, int view_y)
{
    int event_x = 0;
    int event_y = 0;
    view.convert_widget_to_bin_window_coords(view_x, view_y, event_x, event_y);
    return { event_x, event_y };
}

[[nodiscard]] std::pair<int, int> convert_widget_to_bin_window_coords(Gtk::ListView const& /*view*/, int view_x, int view_y)
{
    return { view_x, view_y };
}

#endif

template<typename T>
void setup_item_view_button_event_handling_impl(
    T& view,
    std::function<bool(guint, TrGdkModifierType, double, double, bool)> const& press_callback)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto controller = Gtk::GestureClick::create();
    auto* const controller_ptr = controller.get();
    controller->set_button(0);
    controller->set_propagation_phase(Gtk::PropagationPhase::CAPTURE);
    if (press_callback) {
        controller->signal_pressed().connect(
            [&view, press_callback, controller_ptr](int /*n_press*/, double const view_x, double const view_y) {
                auto const [event_x, event_y] = convert_widget_to_bin_window_coords(
                    view,
                    static_cast<int>(view_x),
                    static_cast<int>(view_y));
                if constexpr (std::is_same_v<T, Gtk::TreeView>) {
                    if (event_x < 0 || event_y < 0) {
                        return;
                    }
                }

                auto* const sequence = controller_ptr->get_current_sequence();
                auto const event = controller_ptr->get_last_event(sequence);

                if (event != nullptr && event->get_event_type() == Gdk::Event::Type::BUTTON_PRESS &&
                    press_callback(
                        event->get_button(),
                        event->get_modifier_state(),
                        event_x,
                        event_y,
                        event->triggers_context_menu())) {
                    controller_ptr->set_sequence_state(sequence, Gtk::EventSequenceState::CLAIMED);
                }
            },
            false);
    }
    controller->signal_released().connect([&view, controller_ptr](int /*n_press*/, double const view_x, double const view_y) {
        auto const [event_x, event_y] = convert_widget_to_bin_window_coords(
            view,
            static_cast<int>(view_x),
            static_cast<int>(view_y));

        auto const event = controller_ptr->get_last_event(controller_ptr->get_current_sequence());
        if (event != nullptr && event->get_event_type() == Gdk::Event::Type::BUTTON_RELEASE) {
            on_item_view_button_released(view, event_x, event_y);
        }
    });
    view.add_controller(controller);
#else
    if (press_callback) {
        view.signal_button_press_event().connect(
            [&view, press_callback](GdkEventButton* const event) {
                auto const bin_window = view.get_bin_window();
                if (!bin_window || event->window != bin_window->gobj() || event->type != GDK_BUTTON_PRESS) {
                    return false;
                }
                return press_callback(event->button, event->state, event->x, event->y, event->button == GDK_BUTTON_SECONDARY);
            },
            false);
    }
    view.signal_button_release_event().connect([&view](GdkEventButton* const event) {
        if (auto const bin_window = view.get_bin_window(); bin_window && event->window == bin_window->gobj()) {
            on_item_view_button_released(view, event->x, event->y);
        }
        return false;
    });
#endif
}

} // namespace

void setup_item_view_button_event_handling(
    Gtk::TreeView& view,
    std::function<bool(guint, TrGdkModifierType, double, double, bool)> const& press_callback)
{
    setup_item_view_button_event_handling_impl(view, press_callback);
}

#if GTKMM_CHECK_VERSION(4, 0, 0)

void setup_item_view_button_event_handling(
    Gtk::ListView& view,
    std::function<bool(guint, TrGdkModifierType, double, double, bool)> const& press_callback)
{
    setup_item_view_button_event_handling_impl(view, press_callback);
}

#endif

namespace
{

void object_signal_notify_callback(GObject* object, GParamSpec* /*param_spec*/, gpointer data)
{
    if (object != nullptr && data != nullptr) {
        if (auto const* const slot = Glib::SignalProxyBase::data_to_slot(data); slot != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
            (*static_cast<sigc::slot<TrObjectSignalNotifyCallback> const*>(slot))(Glib::wrap(object, true));
        }
    }
}

} // namespace

Glib::SignalProxy<TrObjectSignalNotifyCallback> gtr_object_signal_notify(Glib::ObjectBase& object)
{
    static auto const object_signal_notify_info = Glib::SignalProxyInfo{
        .signal_name = "notify",
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        .callback = reinterpret_cast<GCallback>(&object_signal_notify_callback),
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        .notify_callback = reinterpret_cast<GCallback>(&object_signal_notify_callback),
    };

    return { &object, &object_signal_notify_info };
}

void gtr_object_notify_emit(Glib::ObjectBase& object)
{
    // NOLINTNEXTLINE(*-vararg)
    g_signal_emit_by_name(object.gobj(), "notify", nullptr);
}

void gtr_open_file(std::string_view const filename)
{
    if (std::empty(filename)) {
        return;
    }

    try {
        gtr_open_uri(Glib::filename_to_uri(std::string{ filename }).raw());
    } catch (Glib::ConvertError const& e) {
        gtr_warning(
            fmt::format(
                "Couldn't convert filename '{path}' to URI: {error} ({error_code})",
                fmt::arg("path", Glib::filename_display_name(std::string{ filename })),
                fmt::arg("error", TR_GLIB_EXCEPTION_WHAT(e)),
                fmt::arg("error_code", static_cast<int>(e.code()))));
    }
}

void gtr_open_uri(std::string_view const uri)
{
    if (std::empty(uri)) {
        return;
    }

    auto const uri_str = std::string{ uri };

    try {
        if (Gio::AppInfo::launch_default_for_uri(uri_str)) {
            return;
        }
    } catch (Glib::Error const& e) {
        gtr_warning(
            fmt::format(
                "Couldn't launch default application for URI '{uri}': {error} ({error_code})",
                fmt::arg("uri", uri),
                fmt::arg("error", e.what()),
                fmt::arg("error_code", e.code())));
    }

    try {
        Glib::spawn_async({}, std::vector<std::string>{ "xdg-open", uri_str }, TR_GLIB_SPAWN_FLAGS(SEARCH_PATH));
        return;
    } catch (Glib::SpawnError const& e) {
        gtr_warning(
            fmt::format(
                "Couldn't invoke xdg-open for URI '{uri}': {error} ({error_code})",
                fmt::arg("uri", uri),
                fmt::arg("error", e.what()),
                fmt::arg("error_code", static_cast<int>(e.code()))));
    }

    gtr_message(fmt::format("Couldn't open '{url}'", fmt::arg("url", uri)));
}

namespace
{

class EnumComboModelColumns : public Gtk::TreeModelColumnRecord
{
public:
    EnumComboModelColumns() noexcept
    {
        add(value);
        add(label);
    }

    Gtk::TreeModelColumn<int> value;
    Gtk::TreeModelColumn<Glib::ustring> label;
};

EnumComboModelColumns const enum_combo_cols;

} // namespace

void gtr_combo_box_set_active_enum(Gtk::ComboBox& combo, int value)
{
    auto const& column = enum_combo_cols.value;

    if (auto const iter = combo.get_active(); iter) {
        if (iter->get_value(column) == value) {
            return;
        }
    }

    for (auto const& row : combo.get_model()->children()) {
        if (row.get_value(column) == value) {
            combo.set_active(TR_GTK_TREE_MODEL_CHILD_ITER(row));
            return;
        }
    }

    combo.unset_active();
}

void gtr_combo_box_set_enum(Gtk::ComboBox& combo, std::vector<std::pair<Glib::ustring, int>> const& items)
{
    auto store = Gtk::ListStore::create(enum_combo_cols);

    for (auto const& [label, value] : items) {
        auto const iter = store->append();
        (*iter)[enum_combo_cols.value] = value;
        (*iter)[enum_combo_cols.label] = label;
    }

    combo.clear();
    combo.set_model(store);

    auto* r = Gtk::make_managed<Gtk::CellRendererText>();
    combo.pack_start(*r, true);
    combo.add_attribute(r->property_text(), enum_combo_cols.label);
}

int gtr_combo_box_get_active_enum(Gtk::ComboBox const& combo)
{
    int value = 0;

    if (auto const iter = combo.get_active(); iter) {
        iter->get_value(0, value);
    }

    return value;
}

void gtr_priority_combo_init(Gtk::ComboBox& combo)
{
    gtr_combo_box_set_enum(
        combo,
        {
            { _("High"), TR_PRI_HIGH },
            { _("Normal"), TR_PRI_NORMAL },
            { _("Low"), TR_PRI_LOW },
        });
}

void gtr_widget_set_visible(Gtk::Widget& widget, bool const is_visible)
{
    static auto const child_hidden_key = Glib::Quark("gtr-child-hidden");

    auto* const root = dynamic_cast<Gtk::Window*>(&widget);
    if (root == nullptr) {
        widget.set_visible(is_visible);
        return;
    }

    // Collect `root` and its affected transient descendants in parent-before-child order.
    auto const toplevels = Gtk::Window::list_toplevels();
    auto windows = std::vector<Gtk::Window*>{ root };
    auto visited = std::unordered_set<Gtk::Window*>{ root };

    for (std::size_t i = 0U; i < std::size(windows); ++i) {
        auto* const parent = windows[i];
        for (auto* const toplevel : toplevels) {
#if !GTKMM_CHECK_VERSION(4, 0, 0)
            if (toplevel->get_window_type() != Gtk::WINDOW_TOPLEVEL) {
                continue;
            }
#endif
            if (toplevel->get_transient_for() != parent || !visited.insert(toplevel).second) {
                continue;
            }

            if (is_visible) {
                if (toplevel->get_data(child_hidden_key) == nullptr) {
                    continue;
                }
            } else if (!toplevel->get_visible()) {
                continue;
            }

            windows.push_back(toplevel);
        }
    }

    if (is_visible) {
        for (auto* const window : windows) {
            window->steal_data(child_hidden_key);
            window->set_visible(true);
        }
    } else {
        for (auto* const window : std::views::reverse(windows)) {
            if (window != root) {
                window->set_data(child_hidden_key, GINT_TO_POINTER(1));
            }
            window->set_visible(false);
        }
    }
}

Gtk::Window& gtr_widget_get_window(Gtk::Widget& widget)
{
    if (auto* const window = dynamic_cast<Gtk::Window*>(TR_GTK_WIDGET_GET_ROOT(widget)); window != nullptr) {
        return *window;
    }

#if defined(G_DISABLE_ASSERT)
    throw std::logic_error("Supplied widget doesn't have a window");
#else
    g_assert_not_reached();
#endif
}

sigc::connection gtr_widget_on_focus_enter(Gtk::Widget& widget, sigc::slot<void()> const& callback)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto const controller = Gtk::EventControllerFocus::create();
    widget.add_controller(controller);
    return controller->signal_enter().connect(callback);
#else
    widget.add_events(Gdk::FOCUS_CHANGE_MASK);
    return widget.signal_focus_in_event().connect_notify(sigc::hide<0>(callback));
#endif
}

sigc::connection gtr_widget_on_focus_leave(Gtk::Widget& widget, sigc::slot<void()> const& callback)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto const controller = Gtk::EventControllerFocus::create();
    widget.add_controller(controller);
    return controller->signal_leave().connect(callback);
#else
    widget.add_events(Gdk::FOCUS_CHANGE_MASK);
    return widget.signal_focus_out_event().connect_notify(sigc::hide<0>(callback));
#endif
}

void gtr_popover_set_child(Gtk::Popover& popover, Gtk::Widget& child)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    popover.set_child(child);
#else
    if (auto* const old_child = popover.get_child(); old_child != nullptr) {
        if (old_child == &child) {
            return;
        }
        popover.remove();
        if (old_child->is_managed_()) {
            // Gtk::Container::remove() leaves a removed managed child floating for the caller to delete.
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            delete old_child;
        }
    }
    popover.add(child);
#endif
}

void gtr_popover_unparent([[maybe_unused]] Gtk::Popover& popover)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    if (popover.get_parent() != nullptr) {
        popover.unparent();
    }
#endif
}

sigc::connection gtr_popover_attach(Gtk::Popover& popover, Gtk::Widget& parent)
{
    auto destroy_conn = sigc::connection{};
#if GTKMM_CHECK_VERSION(4, 0, 0)
    popover.set_parent(parent);
    destroy_conn = parent.signal_destroy().connect([&popover] { gtr_popover_unparent(popover); });
#else
    popover.set_relative_to(parent);
#endif
    popover.set_position(TR_GTK_POSITION_TYPE(BOTTOM));
    return destroy_conn;
}

void gtr_native_dialog_destroy(Gtk::NativeDialog& dialog)
{
    gtk_native_dialog_destroy(GTK_NATIVE_DIALOG(dialog.gobj()));
}

void gtr_widget_on_drop(Gtk::Widget& widget, TrDroppedFiles on_files, TrDroppedText on_text)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    using StringValue = Glib::Value<Glib::ustring>;

    auto const controller = Gtk::DropTarget::create(G_TYPE_INVALID, Gdk::DragAction::COPY);
    controller->set_gtypes(
        on_text ? std::vector<GType>{ GDK_TYPE_FILE_LIST, StringValue::value_type() } :
                  std::vector<GType>{ GDK_TYPE_FILE_LIST });
    controller->signal_drop().connect(
        [on_files = std::move(on_files),
         on_text = std::move(on_text)](Glib::ValueBase const& value, double /*x*/, double /*y*/) {
            if (G_VALUE_HOLDS(value.gobj(), GDK_TYPE_FILE_LIST)) {
                auto* const file_list = static_cast<GdkFileList*>(g_value_get_boxed(value.gobj()));
                if (file_list == nullptr) {
                    return false;
                }

                return on_files(
                    Glib::SListHandler<Glib::RefPtr<Gio::File>>::slist_to_vector(
                        gdk_file_list_get_files(file_list),
                        Glib::OwnershipType::OWNERSHIP_SHALLOW));
            }

            if (on_text && G_VALUE_HOLDS(value.gobj(), StringValue::value_type())) {
                auto text = StringValue{};
                text.init(value.gobj());
                return on_text(text.get());
            }

            return false;
        },
        false);
    widget.add_controller(controller);
#else
    widget.drag_dest_set(Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_COPY);
    widget.drag_dest_add_uri_targets();
    if (on_text) {
        widget.drag_dest_add_text_targets();
    }
    widget.signal_drag_data_received().connect([on_files = std::move(on_files), on_text = std::move(on_text)](
                                                   Glib::RefPtr<Gdk::DragContext> const& context,
                                                   int /*x*/,
                                                   int /*y*/,
                                                   Gtk::SelectionData const& data,
                                                   guint /*info*/,
                                                   guint const time) {
        auto took = false;
        if (auto const uris = data.get_uris(); !uris.empty()) {
            auto files = std::vector<Glib::RefPtr<Gio::File>>{};
            std::ranges::transform(uris, std::back_inserter(files), &Gio::File::create_for_uri);
            took = on_files(files);
        } else if (on_text) {
            took = on_text(data.get_text());
        }
        context->drag_finish(took, false, time);
    });
#endif
}

std::optional<double> gtr_spin_parse_number(Glib::ustring const& text)
{
    auto const stripped = std::string{ tr_strv_strip(text.raw()) };
    if (stripped.empty()) {
        return {};
    }

    // in the C locale's or the user's format, e.g. "1.5" or "1,5"
    char* end = nullptr;
    if (auto const value = g_strtod(stripped.c_str(), &end); *end == '\0') {
        return std::isfinite(value) ? std::optional{ value } : std::nullopt;
    }

    // a whole number in the locale's digits, which GTK's own parser reads too
    auto const digits = Glib::ustring{ stripped };
    auto it = digits.begin();
    auto const negative = *it == '-';
    if (negative) {
        ++it;
    }
    if (it == digits.end()) {
        return {};
    }

    auto value = 0.0;
    for (; it != digits.end(); ++it) {
        if (g_unichar_isdigit(*it) == FALSE) {
            return {};
        }
        value = (value * 10) + g_unichar_digit_value(*it);
    }
    if (!std::isfinite(value)) {
        return {};
    }
    return negative ? -value : value;
}

double gtr_spin_round(Gtk::SpinButton const& spin, double const value) noexcept
{
    auto const digits = spin.get_digits();
    if (digits == 0U) {
        return std::round(value);
    }

    auto const scale = std::pow(10.0, digits);
    auto const scaled = value * scale;
    return std::isfinite(scaled) ? std::round(scaled) / scale : value;
}

sigc::connection gtr_spin_on_input(Gtk::SpinButton& spin, TrSpinTextParser parse)
{
    // what an `input` handler returns
    static constexpr int Parsed = TRUE;
    static constexpr int Rejected = IF_GTKMM4(Gtk::SpinButton::INPUT_ERROR, Gtk::INPUT_ERROR);

    auto on_input = [&spin, parse = std::move(parse)](double& value) {
        if (auto const parsed = parse(spin.get_text())) {
            value = gtr_spin_round(spin, *parsed); // so the spin holds what it shows
            return Parsed;
        }

        // GTK sets the spin to `value` even after an error: to its own value, which it then shows again
        value = spin.get_value();
        return Rejected;
    };

#if GTKMM_CHECK_VERSION(4, 0, 0)
    return spin.signal_input().connect(on_input, false);
#else
    return spin.signal_input().connect(
        // NOLINTNEXTLINE(readability-non-const-parameter): on_input() writes through it
        [on_input = std::move(on_input)](double* const value) { return on_input(*value); },
        false);
#endif
}

void gtr_window_set_skip_taskbar_hint([[maybe_unused]] Gtk::Window& window, [[maybe_unused]] bool value)
{
#if GTK_CHECK_VERSION(4, 0, 0)
#if defined(GDK_WINDOWING_X11)
    if (auto* const surface = Glib::unwrap(window.get_surface()); GDK_IS_X11_SURFACE(surface)) {
        gdk_x11_surface_set_skip_taskbar_hint(surface, value ? TRUE : FALSE);
    }
#endif
#else
    window.set_skip_taskbar_hint(value);
#endif
}

void gtr_window_set_urgency_hint([[maybe_unused]] Gtk::Window& window, [[maybe_unused]] bool value)
{
#if GTK_CHECK_VERSION(4, 0, 0)
#if defined(GDK_WINDOWING_X11)
    if (auto* const surface = Glib::unwrap(window.get_surface()); GDK_IS_X11_SURFACE(surface)) {
        gdk_x11_surface_set_urgency_hint(surface, value ? TRUE : FALSE);
    }
#endif
#else
    window.set_urgency_hint(value);
#endif
}

void gtr_window_raise([[maybe_unused]] Gtk::Window& window)
{
#if !GTKMM_CHECK_VERSION(4, 0, 0)
    window.get_window()->raise();
#endif
}

void gtr_window_close_now(Gtk::Window& window)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    window.close(); // runs `close-request` before it returns
#else
    auto* const widget = GTK_WIDGET(window.gobj());
    auto* const gdk_window = gtk_widget_get_window(widget);
    if (gdk_window == nullptr) {
        window.close();
        return;
    }

    // what gtk_main_do_event() does with a delete event, minus its check for a grab
    g_object_ref(widget); // a `delete-event` handler may free `window`
    auto* const event = gdk_event_new(GDK_DELETE);
    event->any.window = GDK_WINDOW(g_object_ref(gdk_window));
    event->any.send_event = TRUE;
    if (gtk_widget_event(widget, event) == FALSE) {
        gtk_widget_destroy(widget);
    }
    gdk_event_free(event);
    g_object_unref(widget);
#endif
}

void gtr_window_set_size(Gtk::Window& window, int const width, int const height)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    window.set_default_size(width, height);
#else
    window.resize(width, height);
#endif
}

void gtr_window_get_size(Gtk::Window const& window, int& width, int& height)
{
    window.IF_GTKMM4(get_default_size, get_size)(width, height);
}

std::vector<sigc::connection> gtr_window_on_size_changed(Gtk::Window& window, sigc::slot<void()> const& callback)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    return {
        window.property_default_width().signal_changed().connect(callback),
        window.property_default_height().signal_changed().connect(callback),
    };
#else
    return { window.signal_size_allocate().connect(sigc::hide<0>(callback)) };
#endif
}

void gtr_show_tracker_text_error(Gtk::TextView& view, tr_announce_list::ParseError const& error)
{
    auto const* fmt_str = "";
    switch (error.kind) {
    case tr_announce_list::ParseError::Kind::Duplicate:
        fmt_str = _("Line {line} repeats an earlier tracker: {url}");
        break;

    case tr_announce_list::ParseError::Kind::NotATracker:
        fmt_str = _("Line {line} is not a tracker announce URL: {url}");
        break;
    }
    auto const text = fmt::format(fmt::runtime(fmt_str), fmt::arg("line", error.line), fmt::arg("url", error.url));

    // the URL's UTF-8 bytes in the parsed text, as character offsets in the buffer
    auto const buffer = view.get_buffer();
    auto const utf8 = buffer->get_text(false);
    auto const text_bytes = std::string_view{ utf8.raw() };
    auto const url = text_bytes.substr(error.offset);
    auto const begin = g_utf8_pointer_to_offset(std::data(text_bytes), std::data(url));
    auto const end = begin + g_utf8_strlen(std::data(url), static_cast<gssize>(std::size(error.url)));
    buffer->select_range(
        buffer->get_iter_at_offset(static_cast<int>(begin)),
        buffer->get_iter_at_offset(static_cast<int>(end)));
    view.scroll_to(buffer->get_insert());
    view.grab_focus();

    gtr_show_error(gtr_widget_get_window(view), text);
}

void gtr_dialog_show(std::shared_ptr<Gtk::Dialog> dialog, Gtk::Window& parent, std::function<void(int)> on_response)
{
    auto* const raw = dialog.get();
    g_signal_connect_object(
        parent.gobj(),
        "destroy",
        G_CALLBACK(+[](GtkDialog* const target, GtkWindow* const /*owner*/) {
            if (auto* const wrapped = Glib::wrap(target)) {
                wrapped->response(TR_GTK_RESPONSE_TYPE(DELETE_EVENT));
            }
        }),
        raw->gobj(),
        G_CONNECT_SWAPPED);

    raw->signal_response().connect(
        [dialog = std::move(dialog), on_response = std::move(on_response)](int const response) mutable {
            // Destroy `callback` (and any captured signal connections) before `owned` tears down the dialog.
            auto const owned = std::exchange(dialog, {});
            auto const callback = std::exchange(on_response, {});
            if (!owned) {
                return;
            }

            if (callback) {
                callback(response);
            }
        });
    raw->show();
}

void gtr_show_error(Gtk::Window& parent, Glib::ustring const& primary, Glib::ustring const& secondary)
{
    auto w = std::make_shared<Gtk::MessageDialog>(
        parent,
        primary,
        false,
        TR_GTK_MESSAGE_TYPE(ERROR),
        TR_GTK_BUTTONS_TYPE(CLOSE),
        true);
    if (!std::empty(secondary)) {
        w->set_secondary_text(secondary);
    }
    gtr_dialog_show(std::move(w), parent);
}

std::string gtr_activation_token()
{
    if (auto token = tr::interop::activation_token(); !std::empty(token)) {
        return token;
    }

#if GTKMM_CHECK_VERSION(4, 0, 0)
    // GTK 4 moves the token into a GDK stash with no public getter. GTK's add_platform_data
    // fills platform data from that stash, so build it on a throwaway app and read it back.
    // NOLINTNEXTLINE(*-vararg)
    auto* const app = G_APPLICATION(g_object_new(GTK_TYPE_APPLICATION, "flags", G_APPLICATION_NON_UNIQUE, nullptr));

    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
    G_APPLICATION_GET_CLASS(app)->add_platform_data(app, &builder);
    auto* const data = g_variant_builder_end(&builder);

    char const* token = nullptr;
    // NOLINTNEXTLINE(*-vararg)
    g_variant_lookup(data, "activation-token", "&s", &token);
    auto ret = std::string{ token != nullptr ? token : "" };

    g_variant_unref(data);
    g_object_unref(app);
    return ret;
#else
    return {};
#endif
}

void gtr_read_clipboard_text(std::function<void(Glib::ustring const& selection, Glib::ustring const& clipboard)> const& on_read)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto const display = Gdk::Display::get_default();
    if (!display) {
        on_read({}, {});
        return;
    }

    auto const read = [](Glib::RefPtr<Gdk::Clipboard> const& clipboard, std::function<void(Glib::ustring const&)> on_text) {
        clipboard->read_text_async([clipboard, on_text = std::move(on_text)](Glib::RefPtr<Gio::AsyncResult>& result) {
            auto text = Glib::ustring{};
            try {
                text = clipboard->read_text_finish(result);
            } catch (Glib::Error const&) {
                text.clear(); // it holds no text
            }
            on_text(text);
        });
    };

    read(display->get_primary_clipboard(), [display, read, on_read](Glib::ustring const& selection) {
        read(display->get_clipboard(), [selection, on_read](Glib::ustring const& clipboard) { on_read(selection, clipboard); });
    });
#else
    auto const display = Gdk::Display::get_default();
    if (!display) {
        on_read({}, {});
        return;
    }

    auto const primary = Gtk::Clipboard::get_for_display(display, GDK_SELECTION_PRIMARY);
    auto const clipboard = Gtk::Clipboard::get_for_display(display, GDK_SELECTION_CLIPBOARD);
    if (!primary || !clipboard) {
        on_read({}, {});
        return;
    }

    primary->request_text([display, clipboard, on_read](Glib::ustring const& selection) {
        clipboard->request_text([selection, on_read](Glib::ustring const& text) { on_read(selection, text); });
    });
#endif
}

void gtr_write_clipboard_text(Glib::ustring const& text)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    if (auto const display = Gdk::Display::get_default()) {
        display->get_clipboard()->set_text(text);
        display->get_primary_clipboard()->set_text(text);
    }
#else
    if (auto const display = Gdk::Display::get_default()) {
        if (auto const clipboard = Gtk::Clipboard::get_for_display(display, GDK_SELECTION_CLIPBOARD)) {
            clipboard->set_text(text);
        }
        if (auto const primary = Gtk::Clipboard::get_for_display(display, GDK_SELECTION_PRIMARY)) {
            primary->set_text(text);
        }
    }
#endif
}

void gtr_paste_clipboard_tracker_into_buffer(Glib::RefPtr<Gtk::TextBuffer> const& buffer)
{
    // `buffer` is kept alive, so a late answer lands harmlessly after its view closes,
    // and it fills only an empty buffer, so it can't replace what the user typed meanwhile
    gtr_read_clipboard_text([buffer](Glib::ustring const& selection, Glib::ustring const& clipboard) {
        for (auto const* const text : { &selection, &clipboard }) {
            if (auto const sv = tr_strv_strip(text->raw()); tr_urlIsValidTracker(sv)) {
                if (buffer->get_char_count() == 0) {
                    buffer->set_text(Glib::ustring{ std::string{ sv } });
                }
                return;
            }
        }
    });
}

void gtr_label_set_text(Gtk::Label& lb, Glib::ustring const& text)
{
    if (lb.get_text() != text) {
        lb.set_text(text);
    }
}

std::string gtr_get_full_resource_path(std::string const& rel_path)
{
    return fmt::format("/{:s}/{:s}/{:s}/{:s}", TR_PROJ_DOMAIN_TLD, TR_PROJ_DOMAIN_SLD, TR_PROJ_APPNAME, rel_path);
}

Glib::ustring gtr_with_app_name(Glib::ustring const& text)
{
    return fmt::format(fmt::runtime(text.raw()), fmt::arg("appname", TR_PROJ_APPNAME_TITLECASE));
}

std::string gtr_request_error_text(tr::app::RequestError const& error)
{
    using Kind = tr::app::RequestError::Kind;

    switch (error.kind) {
    case Kind::Refused:
        return std::empty(error.message) ? std::string{ _("unknown error") } : error.message;
    case Kind::Transport:
        return error.message;
    case Kind::NotATorrent:
        return _("can't be read as a torrent");
    case Kind::NotBitTorrent:
        return _("This magnet link appears to be intended for something other than BitTorrent.");
    case Kind::NotConnected:
        return _("not connected to a session");
    case Kind::TimedOut:
        return _("request timed out");
    case Kind::CouldNotConnect:
        return _("couldn't connect to the server");
    case Kind::ConnectionLost:
        return _("the connection was lost");
    case Kind::RequestTooLarge:
        return fmt::format(
            fmt::runtime(_(
                "request body larger than configured limit in the server, consider increasing '{key}' in the server settings")),
            fmt::arg("key", tr_quark_get_string_view(TR_KEY_rpc_max_request_body_size)));
    case Kind::UnexpectedReply:
        return fmt::format(fmt::runtime(_("unexpected response (HTTP {status})")), fmt::arg("status", error.http_status));
    }

    return {};
}
