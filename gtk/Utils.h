// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "GtkCompat.h"

#include <libtransmission/announce-list.h>
#include <libtransmission/values.h>

#include <gtkmm/builder.h>
#include <gtkmm/combobox.h>
#include <gtkmm/label.h>
#include <gtkmm/spinbutton.h>
#include <gtkmm/textbuffer.h>
#include <gtkmm/textview.h>
#include <gtkmm/treeview.h>
#include <gtkmm/widget.h>
#include <gtkmm/window.h>

#include <giomm/file.h>

#include <glibmm/objectbase.h>
#include <glibmm/refptr.h>
#include <glibmm/signalproxy.h>
#include <glibmm/ustring.h>
#include <glibmm/variant.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/listview.h>
#endif

#include <sigc++/connection.h>

#include <fmt/format.h>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

struct tr_error;

/***
****
***/

void gtr_message(std::string const& message);
void gtr_warning(std::string const& message);

// Runs `func` on the GTK thread, from the main loop's idle queue.
// Safe to call from any thread, e.g. from a libtransmission callback.
// `func` runs after its caller has moved on, or never if the loop stops first,
// so it must keep alive whatever it dereferences.
void gtr_run_on_ui_thread(std::function<void()> func);

/***
****
***/

/* return a human-readable string for the size given in bytes. */
[[nodiscard]] Glib::ustring tr_strlsize(guint64 size_in_bytes);
[[nodiscard]] Glib::ustring tr_strlsize(tr::Values::Storage const& storage);

// The desktop's activation token for this launch, from wherever the toolkit left it.
// The GTK client calls this rather than tr::interop::activation_token(). GTK4 moves
// the token out of the environment before main() runs, and this knows where it went.
[[nodiscard]] std::string gtr_activation_token();

// Builds a D-Bus argument list. Parameters are always a tuple,
// even when there is one of them or none.
// The vector is spelled out because an empty braced list matches two create_tuple() overloads.
template<typename... Ts>
[[nodiscard]] Glib::VariantContainerBase gtr_variant_tuple(Ts&&... args)
{
    return Glib::VariantContainerBase::create_tuple(
        std::vector<Glib::VariantBase>{ Glib::Variant<std::remove_cvref_t<Ts>>::create(std::forward<Ts>(args))... });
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

/***
****
***/

using TrObjectSignalNotifyCallback = void(Glib::RefPtr<Glib::ObjectBase const> const&);

[[nodiscard]] Glib::SignalProxy<TrObjectSignalNotifyCallback> gtr_object_signal_notify(Glib::ObjectBase& object);
void gtr_object_notify_emit(Glib::ObjectBase& object);

template<typename T>
[[nodiscard]] inline GParamSpec* gtr_get_param_spec(char const* name, char const* nick, char const* blurb)
{
    auto dummy_value = Glib::Value<T>();
    dummy_value.init(decltype(dummy_value)::value_type());

    return dummy_value.create_param_spec(name, nick, blurb, TR_GLIB_PARAM_FLAGS(READABLE));
}

void gtr_open_file(std::string_view filename);
void gtr_open_uri(std::string_view uri);

/***
****
***/

/* backwards-compatible wrapper around gtk_widget_set_visible() */
void gtr_widget_set_visible(Gtk::Widget& widget, bool is_visible);

[[nodiscard]] Gtk::Window& gtr_widget_get_window(Gtk::Widget& widget);

// runs `callback` whenever keyboard focus leaves `widget`
void gtr_widget_on_focus_leave(Gtk::Widget& widget, std::function<void()> const& callback);

using TrDroppedFiles = std::function<bool(std::vector<Glib::RefPtr<Gio::File>> const&)>;
using TrDroppedText = std::function<bool(Glib::ustring const&)>;

// Hands what is dropped on `widget` to `on_files`, or, given `on_text`, a drop of text, such as a link
// from a browser, to that. Each returns whether it took the drop.
void gtr_widget_on_drop(Gtk::Widget& widget, TrDroppedFiles on_files, TrDroppedText on_text = {});

// The number a spin's text shows, or nullopt unless all of the text is one.
// Reads the locale's decimal point and digits, as GTK's own parser does;
// that parser would take 3 from "3o", and 0 from "abc" or from empty text.
[[nodiscard]] std::optional<double> gtr_spin_parse_number(Glib::ustring const& text);

// `value` rounded to the digits `spin` shows
[[nodiscard]] double gtr_spin_round(Gtk::SpinButton const& spin, double value) noexcept;

using TrSpinTextParser = std::function<std::optional<double>(Glib::ustring const&)>;

// Makes `spin` read its text with `parse`, as GTK does on Enter, on focus-out, and before an arrow steps it.
// A number is rounded to the digits the spin shows. Text that `parse` rejects is no edit:
// the spin keeps its value and shows it again.
sigc::connection gtr_spin_on_input(Gtk::SpinButton& spin, TrSpinTextParser parse = gtr_spin_parse_number);

void gtr_window_set_skip_taskbar_hint(Gtk::Window& window, bool value);
void gtr_window_set_urgency_hint(Gtk::Window& window, bool value);
void gtr_window_raise(Gtk::Window& window);

// Closes `window` at once, as its close button does. GTK 3's `close()` queues the close,
// then drops it if another window holds a modal grab by then, e.g. a dialog just opened.
void gtr_window_close_now(Gtk::Window& window);

/***
****
***/

void gtr_priority_combo_init(Gtk::ComboBox& combo);

void gtr_combo_box_set_enum(Gtk::ComboBox& combo, std::vector<std::pair<Glib::ustring, int>> const& items);
[[nodiscard]] int gtr_combo_box_get_active_enum(Gtk::ComboBox const& combo);
void gtr_combo_box_set_active_enum(Gtk::ComboBox& combo, int value);

/***
****
***/

// Selects the URL in `view` that `error` names, ready to fix, and says what is wrong with it.
// `error` is from parsing the view's text.
void gtr_show_tracker_text_error(Gtk::TextView& view, tr_announce_list::ParseError const& error);

// a modal error box on `parent`; `secondary` may be empty
void gtr_show_error(Gtk::Window& parent, Glib::ustring const& primary, Glib::ustring const& secondary = {});

// the key for `tr::app::AddData` that names `file`: its path, or else its URI, e.g. a link given on the command line
[[nodiscard]] std::string gtr_add_key(Glib::RefPtr<Gio::File> const& file);

/* pop up the context menu if a user right-clicks.
   if the row they right-click on isn't selected, select it. */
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

/* if the click didn't specify a row, clear the selection */
bool on_item_view_button_released(Gtk::TreeView& view, double event_x, double event_y);
#if GTKMM_CHECK_VERSION(4, 0, 0)
bool on_item_view_button_released(Gtk::ListView& view, double event_x, double event_y);
#endif

using TrGdkModifierType = IF_GTKMM4(Gdk::ModifierType, guint);

void setup_item_view_button_event_handling(
    Gtk::TreeView& view,
    std::function<bool(guint, TrGdkModifierType, double, double, bool)> const& press_callback,
    std::function<bool(double, double)> const& release_callback);
#if GTKMM_CHECK_VERSION(4, 0, 0)
void setup_item_view_button_event_handling(
    Gtk::ListView& view,
    std::function<bool(guint, TrGdkModifierType, double, double, bool)> const& press_callback,
    std::function<bool(double, double)> const& release_callback);
#endif

/* move a file or folder to the trash can, or delete it when the trash can refuses */
bool gtr_file_trash_or_remove(std::string_view filename, tr_error* error);

// Reads the primary selection's text, then the clipboard's, and calls `on_read` with both.
// One that holds no text reads as empty.
void gtr_read_clipboard_text(
    std::function<void(Glib::ustring const& selection, Glib::ustring const& clipboard)> const& on_read);

// fills `buffer` with a tracker announce URL from the primary selection or the clipboard, if either holds one
void gtr_paste_clipboard_tracker_into_buffer(Glib::RefPtr<Gtk::TextBuffer> const& buffer);

/* Only call gtk_label_set_text() if the new text differs from the old.
 * This prevents the label from having to recalculate its size
 * and prevents selected text in the label from being deselected */
void gtr_label_set_text(Gtk::Label& lb, Glib::ustring const& text);

[[nodiscard]] std::string gtr_get_full_resource_path(std::string const& rel_path);

// Fills in the {appname} field of an already-translated string, such as one from a .ui file.
[[nodiscard]] Glib::ustring gtr_with_app_name(Glib::ustring const& text);

/***
****
***/

class Session;

template<typename T, typename U>
[[nodiscard]] inline Glib::RefPtr<T> gtr_ptr_static_cast(Glib::RefPtr<U> const& ptr)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    return std::static_pointer_cast<T>(ptr);
#else
    return Glib::RefPtr<T>::cast_static(ptr);
#endif
}

template<typename T, typename U>
[[nodiscard]] inline Glib::RefPtr<T> gtr_ptr_dynamic_cast(Glib::RefPtr<U> const& ptr)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    return std::dynamic_pointer_cast<T>(ptr);
#else
    return Glib::RefPtr<T>::cast_dynamic(ptr);
#endif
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
