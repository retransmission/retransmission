// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "GtkCompat.h"

#include <libtransmission/values.h>

#include <gtkmm/builder.h>
#include <gtkmm/combobox.h>
#include <gtkmm/dialog.h>
#include <gtkmm/label.h>
#include <gtkmm/liststore.h>
#include <gtkmm/nativedialog.h>
#include <gtkmm/popover.h>
#include <gtkmm/spinbutton.h>
#include <gtkmm/textbuffer.h>
#include <gtkmm/textview.h>
#include <gtkmm/treemodel.h>
#include <gtkmm/treemodelcolumn.h>
#include <gtkmm/treeview.h>
#include <gtkmm/widget.h>
#include <gtkmm/window.h>

#include <giomm/file.h>

#include <glibmm/refptr.h>
#include <glibmm/ustring.h>
#include <glibmm/variant.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/listview.h>
#endif

#include <sigc++/connection.h>
#include <sigc++/functors/slot.h>

#include <fmt/format.h>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

struct tr_announce_parse_error;

void gtr_message(std::string const& message);
void gtr_warning(std::string const& message);

// Safe from any thread. `func` runs later on the GTK thread, or never if the loop stops first,
// so it must keep alive whatever it dereferences.
void gtr_run_on_ui_thread(std::function<void()> func);

[[nodiscard]] Glib::ustring tr_strlsize(guint64 size_in_bytes);
[[nodiscard]] Glib::ustring tr_strlsize(tr::Values::Storage const& storage);
[[nodiscard]] Glib::ustring gtr_format_torrent_size(
    tr::Values::Storage const& total,
    uint64_t file_count,
    uint64_t piece_count,
    std::optional<uint32_t> piece_size);

// nullopt for no time, i.e. 0, and for one out of range
[[nodiscard]] std::optional<Glib::ustring> gtr_format_local_time(int64_t timestamp, char const* format);

// Use this, not tr::interop::activation_token(): GTK 4 moves the token out of
// the environment before main() runs, and this knows where it went.
[[nodiscard]] std::string gtr_activation_token();

// D-Bus parameters are always a tuple, even of one or none. The vector is spelled out
// because an empty braced list matches two create_tuple() overloads.
template<typename... Ts>
[[nodiscard]] Glib::VariantContainerBase gtr_variant_tuple(Ts&&... args)
{
    return Glib::VariantContainerBase::create_tuple(
        std::vector<Glib::VariantBase>{ Glib::Variant<std::remove_cvref_t<Ts>>::create(std::forward<Ts>(args))... });
}

template<typename T>
[[nodiscard]] std::optional<T> gtr_variant_child(Glib::VariantContainerBase const& tuple, gsize const index)
{
    if (!tuple || index >= tuple.get_n_children()) {
        return {};
    }

    auto child = Glib::VariantBase{};
    tuple.get_child(child, index);
    if (!child.is_of_type(Glib::Variant<T>::variant_type())) {
        return {};
    }

    return Glib::Variant<T>{ child.gobj(), true }.get();
}

// Clamps a count to `ngettext()`'s `unsigned long` range so large counts don't wrap into a wrong plural form.
template<std::integral T>
[[nodiscard]] constexpr unsigned long gtr_plural_count(T const count) noexcept
{
    if constexpr (std::signed_integral<T>) {
        if (count <= 0) {
            return 0UL;
        }
    }

    return static_cast<unsigned long>(
        std::min<uint64_t>(static_cast<uint64_t>(count), std::numeric_limits<unsigned long>::max()));
}

// durations, as in "5 minutes", "5 minutes ago", "5 minutes from now", "5 minutes left"
[[nodiscard]] std::string tr_format_time(int64_t seconds);
[[nodiscard]] std::string tr_format_time_ago(int64_t seconds);
[[nodiscard]] std::string tr_format_time_from_now(int64_t seconds);
[[nodiscard]] std::string tr_format_time_left(int64_t seconds);

template<typename T>
[[nodiscard]] inline GParamSpec* gtr_get_param_spec(char const* name, char const* nick, char const* blurb)
{
    auto dummy_value = Glib::Value<T>();
    dummy_value.init(decltype(dummy_value)::value_type());

    return dummy_value.create_param_spec(name, nick, blurb, TR_GLIB_PARAM_FLAGS(READABLE));
}

void gtr_open_file(std::string_view filename);
void gtr_open_uri(std::string_view uri);

// Shows or hides `root` along with its transient children, restoring only transient children hidden this way.
void gtr_window_set_visible(Gtk::Window& root, bool is_visible);

[[nodiscard]] Gtk::Window& gtr_widget_get_window(Gtk::Widget& widget);

// `widget` can gain or lose focus as it is shown or destroyed: pass a `sigc::trackable` slot or disconnect the result first.
sigc::connection gtr_widget_on_focus_enter(Gtk::Widget& widget, sigc::slot<void()> const& callback);
sigc::connection gtr_widget_on_focus_leave(Gtk::Widget& widget, sigc::slot<void()> const& callback);

void gtr_popover_set_child(Gtk::Popover& popover, Gtk::Widget& child);
void gtr_popover_unparent(Gtk::Popover& popover);
void gtr_popover_attach(Gtk::Popover& popover, Gtk::Widget& parent);

void gtr_native_dialog_destroy(Gtk::NativeDialog& dialog);

using TrDroppedFiles = std::function<bool(std::vector<Glib::RefPtr<Gio::File>> const&)>;
using TrDroppedText = std::function<bool(Glib::ustring const&)>;

// Hands what is dropped on `widget` to `on_files`, or, given `on_text`, a drop of text, such as a link
// from a browser, to that. Each returns whether it took the drop.
void gtr_widget_on_drop(Gtk::Widget& widget, TrDroppedFiles on_files, TrDroppedText on_text = {});

// The number a spin's text shows, or nullopt unless all of the text is one.
// Reads the locale's decimal point and digits, as GTK's own parser does;
// that parser would take 3 from "3o", and 0 from "abc" or from empty text.
[[nodiscard]] std::optional<double> gtr_spin_parse_number(Glib::ustring const& text);

[[nodiscard]] double gtr_spin_round(Gtk::SpinButton const& spin, double value) noexcept;

using TrSpinTextParser = std::function<std::optional<double>(Glib::ustring const&)>;

// `spin` reads its text with `parse` on Enter, on focus-out, and before an arrow steps; a number is rounded
// to the digits shown. Text `parse` rejects is no edit: the spin keeps its value and shows it again.
sigc::connection gtr_spin_on_input(Gtk::SpinButton& spin, TrSpinTextParser parse = gtr_spin_parse_number);

void gtr_window_set_skip_taskbar_hint(Gtk::Window& window, bool value);
void gtr_window_set_urgency_hint(Gtk::Window& window, bool value);
void gtr_window_raise(Gtk::Window& window);

// Closes `window` at once, as its close button does. GTK 3's `close()` queues the close,
// then drops it if another window holds a modal grab by then, e.g. a dialog just opened.
void gtr_window_close_now(Gtk::Window& window);

[[nodiscard]] bool gtr_window_is_maximized(Gtk::Window const& window);
void gtr_window_set_size(Gtk::Window& window, int width, int height);
void gtr_window_get_size(Gtk::Window const& window, int& width, int& height);
// calls back after a resize, a maximize or a restore
void gtr_window_on_size_changed(Gtk::Window& window, sigc::slot<void()> const& callback);

// `store`'s row number `row`, or `end()` if there is none
[[nodiscard]] Gtk::TreeModel::iterator gtr_get_row(Glib::RefPtr<Gtk::ListStore> const& store, size_t row);

// sets a cell only to a new value: any set redraws the row
template<typename T>
void gtr_set_cell(auto&& row, Gtk::TreeModelColumn<T> const& column, std::type_identity_t<T> const& value)
{
    if (row.get_value(column) != value) {
        row.set_value(column, value);
    }
}

void gtr_priority_combo_init(Gtk::ComboBox& combo);

void gtr_combo_box_set_enum(Gtk::ComboBox& combo, std::vector<std::pair<Glib::ustring, int>> const& items);
[[nodiscard]] int gtr_combo_box_get_active_enum(Gtk::ComboBox const& combo);
// selects nothing if no item has `value`
void gtr_combo_box_set_active_enum(Gtk::ComboBox& combo, int value);

// selects the URL that `error` names, from parsing `view`'s text, and says what is wrong with it
void gtr_show_tracker_text_error(Gtk::TextView& view, tr_announce_parse_error const& error);

// Shows a self-owning `dialog`, dismissing it with DELETE_EVENT if `parent` is destroyed first
// and invoking `on_response` at most once before releasing `dialog`.
void gtr_dialog_show(std::shared_ptr<Gtk::Dialog> dialog, Gtk::Window& parent, std::function<void(int)> on_response = {});

// a modal error box on `parent`; `secondary` may be empty
void gtr_show_error(Gtk::Window& parent, Glib::ustring const& primary, Glib::ustring const& secondary = {});

// the key for `tr::app::AddData` that names `file`: its path, or else its URI, e.g. a link given on the command line
[[nodiscard]] std::string gtr_add_key(Glib::RefPtr<Gio::File> const& file);

// a right-click selects the row under it, if unselected, and pops up the context menu
bool on_item_view_button_pressed(
    Gtk::TreeView& view,
    double event_x,
    double event_y,
    bool context_menu_requested,
    std::function<void(double, double)> const& callback = {});
#if GTKMM_CHECK_VERSION(4, 0, 0)
bool on_item_view_button_pressed(
    Gtk::ListView& view,
    double event_x,
    double event_y,
    bool context_menu_requested,
    std::function<void(double, double)> const& callback = {});
#endif

using TrGdkModifierType = IF_GTKMM4(Gdk::ModifierType, guint);

// A release outside every row clears the selection.
void setup_item_view_button_event_handling(
    Gtk::TreeView& view,
    std::function<bool(guint, TrGdkModifierType, double, double, bool)> const& press_callback = {});
#if GTKMM_CHECK_VERSION(4, 0, 0)
void setup_item_view_button_event_handling(
    Gtk::ListView& view,
    std::function<bool(guint, TrGdkModifierType, double, double, bool)> const& press_callback = {});
#endif

// Reads the primary selection's text, then the clipboard's, and calls `on_read` with both.
// One that holds no text reads as empty.
void gtr_read_clipboard_text(
    std::function<void(Glib::ustring const& selection, Glib::ustring const& clipboard)> const& on_read);

void gtr_write_clipboard_text(Glib::ustring const& text);

// fills `buffer` with a tracker announce URL from the primary selection or the clipboard, if either holds one
void gtr_paste_clipboard_tracker_into_buffer(Glib::RefPtr<Gtk::TextBuffer> const& buffer);

// sets only changed text: any set makes the label recalculate its size and drop its selection
void gtr_label_set_text(Gtk::Label& lb, Glib::ustring const& text);

[[nodiscard]] std::string gtr_get_full_resource_path(std::string const& rel_path);

// Fills in the {speed_units} field of the label of `widget`, which names the units of the speed beside it.
template<typename T>
void gtr_label_set_speed_units(T& widget)
{
    widget.set_label(
        fmt::format(
            fmt::runtime(widget.get_label().raw()),
            fmt::arg("speed_units", tr::Values::Speed::units().display_name(tr::Values::Speed::Units::KByps))));
}

// Fills in the {appname} field of an already-translated string, such as one from a .ui file.
[[nodiscard]] Glib::ustring gtr_with_app_name(Glib::ustring const& text);

namespace tr::app
{
struct RequestError;
} // namespace tr::app

// why a request failed, in words
[[nodiscard]] std::string gtr_request_error_text(tr::app::RequestError const& error);

template<typename T, typename U>
[[nodiscard]] inline Glib::RefPtr<T> gtr_ptr_static_cast(Glib::RefPtr<U> const& ptr)
{
    return IF_GTKMM4(std::static_pointer_cast<T>(ptr), Glib::RefPtr<T>::cast_static(ptr));
}

template<typename T, typename U>
[[nodiscard]] inline Glib::RefPtr<T> gtr_ptr_dynamic_cast(Glib::RefPtr<U> const& ptr)
{
    return IF_GTKMM4(std::dynamic_pointer_cast<T>(ptr), Glib::RefPtr<T>::cast_dynamic(ptr));
}

template<>
struct std::hash<Glib::ustring> {
    std::size_t operator()(Glib::ustring const& s) const
    {
        return std::hash<std::string>()(s.raw());
    }
};

template<>
struct fmt::formatter<Glib::ustring> : formatter<std::string> {
    template<typename FormatContext>
    auto format(Glib::ustring const& ustr, FormatContext& ctx) const
    {
        return formatter<std::string>::format(ustr.raw(), ctx);
    }
};

template<typename T>
T* gtr_get_widget(Glib::RefPtr<Gtk::Builder> const& builder, Glib::ustring const& name)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    return builder->get_widget<T>(name);
#else
    T* widget = nullptr;
    builder->get_widget(name, widget);
    return widget;
#endif
}

template<typename T, typename... ArgTs>
T* gtr_get_widget_derived(Glib::RefPtr<Gtk::Builder> const& builder, Glib::ustring const& name, ArgTs&&... args)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    return Gtk::Builder::get_widget_derived<T>(builder, name, std::forward<ArgTs>(args)...);
#else
    T* widget = nullptr;
    builder->get_widget_derived(name, widget, std::forward<ArgTs>(args)...);
    return widget;
#endif
}

// the window `name` from the .ui file of the same name
template<typename T, typename... ArgTs>
[[nodiscard]] std::unique_ptr<T> gtr_create_window(std::string const& name, ArgTs&&... args)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path(name + ".ui"));
    return std::unique_ptr<T>{ gtr_get_widget_derived<T>(builder, name, std::forward<ArgTs>(args)...) };
}

template<typename F>
void gtr_window_on_close(Gtk::Window& widget, F&& callback)
{
    auto bool_callback = [callback = std::forward<F>(callback)] mutable -> bool {
        if constexpr (std::is_same_v<void, std::invoke_result_t<decltype(callback)>>) {
            callback();
            return false;
        } else {
            return callback();
        }
    };

#if GTKMM_CHECK_VERSION(4, 0, 0)
    widget.signal_close_request().connect(std::move(bool_callback), false);
#else
    widget.signal_delete_event().connect(sigc::hide<0>(bool_callback), false);
#endif
}
