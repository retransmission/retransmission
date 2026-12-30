// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "MessageLogWindow.h"

#include "GtkCompat.h"
#include "Prefs.h"
#include "Utils.h"

#include <libtransmission/log.h>

#include <gtkmm/cellrenderertext.h>
#include <gtkmm/combobox.h>
#include <gtkmm/filechoosernative.h>
#include <gtkmm/liststore.h>
#include <gtkmm/treemodel.h>
#include <gtkmm/treemodelcolumn.h>
#include <gtkmm/treemodelfilter.h>
#include <gtkmm/treerowreference.h>
#include <gtkmm/treeview.h>

#include <giomm/application.h>
#include <giomm/asyncresult.h>
#include <giomm/file.h>
#include <giomm/simpleaction.h>
#include <giomm/simpleactiongroup.h>

#include <glibmm/error.h>
#include <glibmm/i18n.h>
#include <glibmm/main.h>
#include <glibmm/miscutils.h>
#include <glibmm/ustring.h>
#include <glibmm/variant.h>

#include <sigc++/functors/mem_fun.h>
#include <sigc++/trackable.h>

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef> // ptrdiff_t, size_t
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <variant> // std::monostate
#include <vector>

namespace
{
auto constexpr RefreshIntervalSeconds = 2;
// Matches libtransmission/log.cc's tr_log_queue::MaxQueueLength.
auto constexpr MaxLogMessages = size_t{ 10000U };

class MessageLogColumnsModel : public Gtk::TreeModelColumnRecord
{
public:
    MessageLogColumnsModel() noexcept
    {
        add(name);
        add(message);
        add(tr_msg);
    }

    Gtk::TreeModelColumn<Glib::ustring> name;
    Gtk::TreeModelColumn<Glib::ustring> message;
    Gtk::TreeModelColumn<tr_log_message const*> tr_msg;
};

MessageLogColumnsModel const message_log_cols;

} // namespace

class MessageLogWindow::Impl : public sigc::trackable
{
public:
    Impl(MessageLogWindow& window, Glib::RefPtr<Gtk::Builder> const& builder, tr::app::Prefs& prefs);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl();

private:
    bool onRefresh();
    bool add_messages(tr_log_messages new_messages);
    void reset_store();
    void rebuild_store();

    void onSaveRequest();
    void onSaveDialogResponse(int response);
    void doSave(Glib::RefPtr<Gio::File> const& file);

    void onClearRequest();
    void onPauseToggled(Gio::SimpleAction& action);

    void on_view_mapped();
    void snapshot_pinned_to_new();
    void scroll_to_bottom();
    void apply_level(tr_log_level level);
    void on_level_combo_changed();
    [[nodiscard]] static tr_log_level level_combo_init(Gtk::ComboBox& level_combo, tr_log_level pref_level);

    [[nodiscard]] bool update_pinned_to_new();
    [[nodiscard]] bool isRowVisible(Gtk::TreeModel::const_iterator const& iter) const;

private:
    MessageLogWindow& window_;
    tr::app::Prefs& prefs_;

    Gtk::TreeView* view_ = nullptr;
    Gtk::ComboBox* level_combo_ = nullptr;
    Glib::RefPtr<Gtk::ListStore> store_;
    Glib::RefPtr<Gtk::TreeModelFilter> filter_;
    tr_log_level maxLevel_ = TR_LOG_INFO;
    bool isPaused_ = false;
    bool pinned_to_new_ = true;
    sigc::connection refresh_tag_;

    // its response handler calls into this Impl, so ~Impl destroys it unanswered
    Glib::RefPtr<Gtk::FileChooserNative> save_dialog_;
    // expires with this Impl, which a save can outlive
    std::shared_ptr<std::monostate const> const alive_ = std::make_shared<std::monostate const>();

    static auto constexpr LevelNames = std::to_array<std::pair<tr_log_level, char const*>>({
        { TR_LOG_CRITICAL, NC_("Logging level", "Critical") },
        { TR_LOG_ERROR, NC_("Logging level", "Error") },
        { TR_LOG_WARN, NC_("Logging level", "Warning") },
        { TR_LOG_INFO, NC_("Logging level", "Information") },
        { TR_LOG_DEBUG, NC_("Logging level", "Debug") },
    });
};

namespace
{

[[nodiscard]] auto& log_messages()
{
    static auto msgs = tr_log_messages{};
    return msgs;
}

} // namespace

void MessageLogWindow::Impl::on_view_mapped()
{
    if (pinned_to_new_) {
        scroll_to_bottom();
    }
}

void MessageLogWindow::Impl::snapshot_pinned_to_new()
{
    auto const row_count = filter_->children().size();
    if (row_count == 0U) {
        pinned_to_new_ = true;
        return;
    }

    Gtk::TreeModel::Path first_visible;
    Gtk::TreeModel::Path last_visible;
    if (view_->get_visible_range(first_visible, last_visible)) {
        pinned_to_new_ = std::cmp_equal(last_visible.front() + 1, row_count);
    }
}

/* is the user looking at the latest messages? */
bool MessageLogWindow::Impl::update_pinned_to_new()
{
    if (view_->get_mapped()) {
        snapshot_pinned_to_new();
    }

    return pinned_to_new_;
}

void MessageLogWindow::Impl::scroll_to_bottom()
{
    pinned_to_new_ = true;
    if (auto const row_count = filter_->children().size(); row_count != 0U) {
        view_->scroll_to_row(Gtk::TreeModel::Path(1U, static_cast<int>(row_count) - 1), 1);
    }
}

// static
tr_log_level MessageLogWindow::Impl::level_combo_init(Gtk::ComboBox& level_combo, tr_log_level const pref_level)
{
    auto const default_level = TR_LOG_INFO;

    auto has_pref_level = false;
    auto items = std::vector<std::pair<Glib::ustring, int>>{};
    items.reserve(std::size(LevelNames));
    for (auto const& [level, name] : LevelNames) {
        items.emplace_back(g_dpgettext2(nullptr, "Logging level", name), level);
        has_pref_level |= level == pref_level;
    }

    auto const active_level = has_pref_level ? pref_level : default_level;
    gtr_combo_box_set_enum(level_combo, items);
    gtr_combo_box_set_active_enum(level_combo, active_level);
    return active_level;
}

void MessageLogWindow::Impl::apply_level(tr_log_level const level)
{
    maxLevel_ = level;
    tr_logSetLevel(level);
    prefs_.set(TR_KEY_message_level, level);
}

void MessageLogWindow::Impl::on_level_combo_changed()
{
    bool const pinned_to_new = update_pinned_to_new();

    apply_level(static_cast<tr_log_level>(gtr_combo_box_get_active_enum(*level_combo_)));
    filter_->refilter();

    if (pinned_to_new) {
        scroll_to_bottom();
    }
}

namespace
{
using std::chrono::system_clock;

/* similar to asctime, but is utf8-clean */
[[nodiscard]] Glib::ustring gtr_asctime(system_clock::time_point const t)
{
    return gtr_format_local_time(system_clock::to_time_t(t), "%a %b %e %T %Y").value_or(Glib::ustring{});
}

} // namespace

void MessageLogWindow::Impl::doSave(Glib::RefPtr<Gio::File> const& file)
{
    auto content = std::make_shared<std::string>();

    for (auto const& row : store_->children()) {
        auto const* const node = row.get_value(message_log_cols.tr_msg);
        auto const date = gtr_asctime(node->when);

        auto const iter = std::ranges::find_if(LevelNames, [key = node->level](auto const& item) { return item.first == key; });
        auto const level_str = iter != std::ranges::end(LevelNames) ?
            Glib::ustring(g_dpgettext2(nullptr, "Logging level", iter->second)) :
            Glib::ustring("???");

        fmt::format_to(std::back_inserter(*content), "{}\t{}\t{}\t{}\n", date, level_str, node->name.sv(), node->message);
    }

    // the write outlives this window, and a quit waits for it
    auto const app = Gio::Application::get_default();
    if (app) {
        app->hold();
    }

    auto const* const data = content->data();
    auto const size = content->size();
    file->replace_contents_async(
        [this, alive = std::weak_ptr{ alive_ }, app, file, content = std::move(content)](
            Glib::RefPtr<Gio::AsyncResult> const& res) {
            try {
                file->replace_contents_finish(res);
            } catch (Glib::Error const& e) {
                auto const text = fmt::format(
                    fmt::runtime(_("Couldn't save '{path}': {error} ({error_code})")),
                    fmt::arg("path", file->get_parse_name()),
                    fmt::arg("error", TR_GLIB_EXCEPTION_WHAT(e)),
                    fmt::arg("error_code", e.code()));
                if (alive.expired()) {
                    gtr_warning(text);
                } else {
                    gtr_show_error(window_, text);
                }
            }

            if (app) {
                app->release();
            }
        },
        data,
        size,
        {});
}

void MessageLogWindow::Impl::onSaveDialogResponse(int const response)
{
    auto const file = response == TR_GTK_RESPONSE_TYPE(ACCEPT) ? save_dialog_->get_file() : Glib::RefPtr<Gio::File>{};

    save_dialog_.reset();

    if (file) {
        doSave(file);
    }
}

void MessageLogWindow::Impl::onSaveRequest()
{
    if (!save_dialog_) {
        save_dialog_ = Gtk::FileChooserNative::create(
            _("Save Log"),
            window_,
            TR_GTK_FILE_CHOOSER_ACTION(SAVE),
            _("_Save"),
            _("_Cancel"));
        save_dialog_->signal_response().connect([this](int const response) { onSaveDialogResponse(response); });
    }

    save_dialog_->show();
}

void MessageLogWindow::Impl::onClearRequest()
{
    reset_store();
    log_messages().clear();
    rebuild_store();
    pinned_to_new_ = true;
}

void MessageLogWindow::Impl::onPauseToggled(Gio::SimpleAction& action)
{
    bool value = false;
    action.get_state(value);

    action.set_state(Glib::Variant<bool>::create(!value));

    isPaused_ = !value;
}

namespace
{

void setForegroundColor(Gtk::CellRendererText* renderer, tr_log_level level)
{
    switch (level) {
    case TR_LOG_CRITICAL:
    case TR_LOG_ERROR:
    case TR_LOG_WARN:
        renderer->property_foreground() = "red";
        break;

    case TR_LOG_DEBUG:
    case TR_LOG_TRACE:
        renderer->property_foreground() = "forestgreen";
        break;

    default:
        renderer->property_foreground_set() = false;
        break;
    }
}

void renderText(
    Gtk::CellRendererText* renderer,
    Gtk::TreeModel::const_iterator const& iter,
    Gtk::TreeModelColumn<Glib::ustring> const& col)
{
    auto const* const node = iter->get_value(message_log_cols.tr_msg);
    renderer->property_text() = iter->get_value(col);
    renderer->property_ellipsize() = TR_PANGO_ELLIPSIZE_MODE(END);
    setForegroundColor(renderer, node->level);
}

void renderTime(Gtk::CellRendererText* renderer, Gtk::TreeModel::const_iterator const& iter)
{
    auto const* const node = iter->get_value(message_log_cols.tr_msg);
    renderer->property_text() = gtr_format_local_time(std::chrono::system_clock::to_time_t(node->when), "%T")
                                    .value_or(Glib::ustring{});
    setForegroundColor(renderer, node->level);
}

void appendTimeColumn(Gtk::TreeView& view)
{
    auto* const r = Gtk::make_managed<Gtk::CellRendererText>();
    auto* const c = Gtk::make_managed<Gtk::TreeViewColumn>(_("Time"), *r);
    c->set_cell_data_func(*r, [r](auto* /*renderer*/, auto const& iter) { renderTime(r, iter); });
    c->set_resizable(true);
    view.append_column(*c);
}

void appendTextColumn(
    Gtk::TreeView& view,
    Glib::ustring const& title,
    Gtk::TreeModelColumn<Glib::ustring> const& col,
    int const width)
{
    auto* const r = Gtk::make_managed<Gtk::CellRendererText>();
    auto* const c = Gtk::make_managed<Gtk::TreeViewColumn>(title, *r);
    c->set_cell_data_func(*r, [r, &col](auto* /*renderer*/, auto const& iter) { renderText(r, iter, col); });
    c->set_sizing(TR_GTK_TREE_VIEW_COLUMN_SIZING(FIXED));
    c->set_fixed_width(width);
    c->set_resizable(true);
    view.append_column(*c);
}

} // namespace

bool MessageLogWindow::Impl::isRowVisible(Gtk::TreeModel::const_iterator const& iter) const
{
    auto const* const node = iter->get_value(message_log_cols.tr_msg);
    return node != nullptr && node->level <= maxLevel_;
}

MessageLogWindow::Impl::~Impl()
{
    notify_callbacks();
    refresh_tag_.disconnect();

    if (save_dialog_) {
        gtr_native_dialog_destroy(*save_dialog_); // hides it, with no response
    }
}

namespace
{

void warnForError(tr_log_message const& message)
{
    if (message.level != TR_LOG_CRITICAL && message.level != TR_LOG_ERROR) {
        return;
    }

    auto gstr = fmt::format("{}:{} {}", message.file, message.line, message.message);
    if (!std::empty(message.name)) {
        gstr += fmt::format(" ({})", message.name.c_str());
    }

    gtr_warning(gstr);
}

void append_row(Gtk::ListStore& store, tr_log_message const& message)
{
    auto const row_it = store.append();
    auto& row = *row_it;
    row[message_log_cols.tr_msg] = &message;
    row[message_log_cols.name] = !std::empty(message.name) ? message.name.c_str() : Glib::get_application_name();
    row[message_log_cols.message] = message.message;
}

} // namespace

void MessageLogWindow::Impl::reset_store()
{
    view_->unset_model();
    filter_.reset();
    store_.reset();
}

void MessageLogWindow::Impl::rebuild_store()
{
    // filled before the view and the filter follow it, which would handle each row on its own
    auto store = Gtk::ListStore::create(message_log_cols);
    for (auto const& message : log_messages()) {
        append_row(*store, message);
    }

    auto filter = Gtk::TreeModelFilter::create(store);
    filter->set_visible_func(sigc::mem_fun(*this, &Impl::isRowVisible));
    view_->set_model(filter);
    filter_ = std::move(filter);
    store_ = std::move(store);
}

// moves `new_messages` to `log_messages()` and `store_`, whose rows match one to one; true if older ones made room
bool MessageLogWindow::Impl::add_messages(tr_log_messages new_messages)
{
    for (auto const& message : new_messages) {
        warnForError(message);
    }

    auto& messages = log_messages();
    auto const old_count = std::size(messages);
    auto const new_count = std::size(new_messages);
    auto const rebuild = !store_ || new_count >= MaxLogMessages;
    auto const evicted = old_count + new_count > MaxLogMessages;

    if (rebuild && store_) {
        reset_store();
    }

    if (new_count >= MaxLogMessages) {
        messages.clear();
    } else if (evicted) {
        for (auto drop = (old_count + new_count) - MaxLogMessages; drop > 0U; --drop) {
            if (store_) {
                store_->erase(store_->children().begin()); // the row first, since it points to the message
            }
            messages.pop_front();
        }
    }

    auto first_to_keep = std::begin(new_messages);
    if (new_count > MaxLogMessages) {
        std::advance(first_to_keep, static_cast<std::ptrdiff_t>(new_count - MaxLogMessages));
    }
    for (auto it = first_to_keep; it != std::end(new_messages); ++it) {
        auto const& saved = messages.emplace_back(std::move(*it));
        if (store_) {
            append_row(*store_, saved);
        }
    }

    if (rebuild) {
        rebuild_store();
    }

    return evicted;
}

bool MessageLogWindow::Impl::onRefresh()
{
    if (isPaused_) {
        return true;
    }

    auto new_messages = tr_logGetQueue();
    if (new_messages.empty()) {
        return true;
    }

    bool const pinned_to_new = update_pinned_to_new();

    // the first row in view; get_visible_range() can give the one above when a row starts right at the top
    auto top = Gtk::TreeRowReference{};
    if (!pinned_to_new && view_->get_mapped() && std::size(new_messages) < MaxLogMessages &&
        std::size(log_messages()) + std::size(new_messages) > MaxLogMessages) {
        if (Gtk::TreeModel::Path path; view_->get_path_at_pos(1, 1, path)) {
            top = Gtk::TreeRowReference{ filter_, path };
        }
    }

    bool const evicted = add_messages(std::move(new_messages));

    if (pinned_to_new) {
        scroll_to_bottom();
    } else if (evicted && view_->get_mapped() && !filter_->children().empty()) {
        // the view scrolls as the rows above it go
        view_->scroll_to_row(top.is_valid() ? top.get_path() : Gtk::TreeModel::Path{ "0" }, 0.0F);
    }

    return true;
}

std::unique_ptr<MessageLogWindow> MessageLogWindow::create(Gtk::Window& parent, tr::app::Prefs& prefs)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("MessageLogWindow.ui"));
    return std::unique_ptr<MessageLogWindow>(
        gtr_get_widget_derived<MessageLogWindow>(builder, "MessageLogWindow", parent, prefs));
}

MessageLogWindow::MessageLogWindow(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Window& parent,
    tr::app::Prefs& prefs)
    : Gtk::Window(cast_item)
    , impl_(std::make_unique<Impl>(*this, builder, prefs))
{
    set_transient_for(parent);
}

MessageLogWindow::~MessageLogWindow() = default;

MessageLogWindow::Impl::Impl(MessageLogWindow& window, Glib::RefPtr<Gtk::Builder> const& builder, tr::app::Prefs& prefs)
    : window_(window)
    , prefs_(prefs)
    , view_(gtr_get_widget<Gtk::TreeView>(builder, "messages_view"))
    , level_combo_(gtr_get_widget<Gtk::ComboBox>(builder, "level_combo"))
    , maxLevel_{ prefs.get<tr_log_level>(TR_KEY_message_level) }
    , refresh_tag_(Glib::signal_timeout().connect_seconds(sigc::mem_fun(*this, &Impl::onRefresh), RefreshIntervalSeconds))
{
    auto const action_group = Gio::SimpleActionGroup::create();

    auto const save_action = Gio::SimpleAction::create("save-message-log");
    save_action->signal_activate().connect([this](auto const& /*value*/) { onSaveRequest(); });
    action_group->add_action(save_action);

    auto const clear_action = Gio::SimpleAction::create("clear-message-log");
    clear_action->signal_activate().connect([this](auto const& /*value*/) { onClearRequest(); });
    action_group->add_action(clear_action);

    auto const pause_action = Gio::SimpleAction::create_bool("pause-message-log");
    pause_action->signal_activate().connect([this, &action = *pause_action](auto const& /*value*/) { onPauseToggled(action); });
    action_group->add_action(pause_action);

    apply_level(level_combo_init(*level_combo_, maxLevel_));
    level_combo_->signal_changed().connect(sigc::mem_fun(*this, &Impl::on_level_combo_changed));

    window_.insert_action_group("win", action_group);

    add_messages(tr_logGetQueue());

    setup_item_view_button_event_handling(*view_);
    appendTimeColumn(*view_);
    appendTextColumn(*view_, _("Name"), message_log_cols.name, 200);
    appendTextColumn(*view_, _("Message"), message_log_cols.message, 500);
    view_->signal_map().connect(sigc::mem_fun(*this, &Impl::on_view_mapped));
    view_->signal_unmap().connect(sigc::mem_fun(*this, &Impl::snapshot_pinned_to_new));

    scroll_to_bottom();
}
