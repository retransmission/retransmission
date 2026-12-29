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
#include <gtkmm/dialog.h>
#include <gtkmm/filechoosernative.h>
#include <gtkmm/liststore.h>
#include <gtkmm/treemodel.h>
#include <gtkmm/treemodelcolumn.h>
#include <gtkmm/treemodelfilter.h>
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

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef> // size_t, ptrdiff_t
#include <iterator>
#include <memory>
#include <optional>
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

class MessageLogWindow::Impl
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

    void onSaveRequest();
    void onSaveDialogResponse(int response);
    void doSave(Glib::RefPtr<Gio::File> const& file);

    void onClearRequest();
    void onPauseToggled(Gio::SimpleAction& action);

    // where the user is in the log, as indices into `log_messages()`, which the store's rows match one to one
    struct Place {
        std::optional<int> top; // the first row in view
        std::optional<int> selected;
    };

    [[nodiscard]] Place get_place() const;
    // after the `n_evicted` oldest messages went
    void restore_place(Place const& place, int n_evicted);

    void rebuild_model();
    void scroll_to_bottom();
    void level_combo_changed_cb(Gtk::ComboBox* combo_box);
    static void level_combo_init(Gtk::ComboBox* level_combo, tr_log_level pref_level);

    [[nodiscard]] bool is_pinned_to_new() const;
    [[nodiscard]] bool isRowVisible(Gtk::TreeModel::const_iterator const& iter) const;

private:
    MessageLogWindow& window_;
    tr::app::Prefs& prefs_;

    Gtk::TreeView* view_ = nullptr;
    Glib::RefPtr<Gtk::ListStore> store_;
    Glib::RefPtr<Gtk::TreeModelFilter> filter_;
    tr_log_level maxLevel_ = TR_LOG_INFO;
    bool isPaused_ = false;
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

/* is the user looking at the latest messages? */
bool MessageLogWindow::Impl::is_pinned_to_new() const
{
    auto const row_count = filter_->children().size();
    if (row_count == 0U) {
        return true;
    }

    Gtk::TreeModel::Path first_visible;
    Gtk::TreeModel::Path last_visible;
    if (!view_->get_visible_range(first_visible, last_visible)) {
        return false;
    }

    auto const iter = filter_->children()[row_count - 1U];
    return iter && last_visible == filter_->get_path(TR_GTK_TREE_MODEL_CHILD_ITER(iter));
}

void MessageLogWindow::Impl::scroll_to_bottom()
{
    auto const row_count = filter_->children().size();
    if (row_count == 0U) {
        return;
    }

    if (auto const iter = filter_->children()[row_count - 1U]; iter) {
        view_->scroll_to_row(filter_->get_path(TR_GTK_TREE_MODEL_CHILD_ITER(iter)), 1);
    }
}

MessageLogWindow::Impl::Place MessageLogWindow::Impl::get_place() const
{
    auto const to_index = [this](Gtk::TreeModel::Path const& path) {
        return filter_->convert_path_to_child_path(path).front();
    };

    auto place = Place{};

    // not get_visible_range(), which can give the row above when a row starts right at the top
    if (Gtk::TreeModel::Path path; view_->get_path_at_pos(1, 1, path)) {
        place.top = to_index(path);
    }

    if (auto const iter = view_->get_selection()->get_selected(); iter) {
        place.selected = to_index(filter_->get_path(iter));
    }

    return place;
}

void MessageLogWindow::Impl::restore_place(Place const& place, int const n_evicted)
{
    auto const to_path = [this, n_evicted](int const old_index) {
        auto path = Gtk::TreeModel::Path{};
        path.push_back(old_index - n_evicted);
        return filter_->convert_child_path_to_path(path);
    };

    // the cursor, not only the selection, so that the arrow keys go on from this row
    if (place.selected && *place.selected >= n_evicted) {
        view_->set_cursor(to_path(*place.selected));
    }

    // last, since set_cursor() scrolls to its row
    if (place.top && !filter_->children().empty()) {
        view_->scroll_to_row(*place.top >= n_evicted ? to_path(*place.top) : Gtk::TreeModel::Path{ "0" }, 0.0F);
    }
}

// static
void MessageLogWindow::Impl::level_combo_init(Gtk::ComboBox* const level_combo, tr_log_level const pref_level)
{
    auto const default_level = TR_LOG_INFO;

    auto has_pref_level = false;
    auto items = std::vector<std::pair<Glib::ustring, int>>{};
    items.reserve(std::size(LevelNames));
    for (auto const& [level, name] : LevelNames) {
        items.emplace_back(g_dpgettext2(nullptr, "Logging level", name), level);
        has_pref_level |= level == pref_level;
    }

    gtr_combo_box_set_enum(*level_combo, items);
    gtr_combo_box_set_active_enum(*level_combo, has_pref_level ? pref_level : default_level);
}

void MessageLogWindow::Impl::level_combo_changed_cb(Gtk::ComboBox* combo_box)
{
    auto const level = static_cast<tr_log_level>(gtr_combo_box_get_active_enum(*combo_box));
    bool const pinned_to_new = is_pinned_to_new();

    tr_logSetLevel(level);
    prefs_.set(TR_KEY_message_level, level);
    maxLevel_ = level;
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

        auto const iter = std::ranges::find_if(LevelNames, [key = node->level](auto const& item) {
            return item.first == key;
        });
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
    store_->clear();
    log_messages().clear();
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

void appendMessageRow(Gtk::ListStore& store, tr_log_message const& message, Glib::ustring const& default_name)
{
    auto const row_it = store.append();
    auto& row = *row_it;
    row[message_log_cols.tr_msg] = &message;
    row[message_log_cols.name] = !std::empty(message.name) ? message.name.c_str() : default_name.c_str();
    row[message_log_cols.message] = message.message;
}

void addLatestMessagesToStore(Gtk::ListStore& store, tr_log_messages const& messages, size_t const n_messages)
{
    auto const default_name = Glib::get_application_name();
    auto const total = std::size(messages);

    for (auto i = total - std::min(total, n_messages); i < total; ++i) {
        appendMessageRow(store, messages[i], default_name);
    }
}

[[nodiscard]] size_t trimAndComputeExcess(tr_log_messages const& messages, tr_log_messages& queued)
{
    if (std::size(queued) > MaxLogMessages) {
        queued.erase(queued.begin(), queued.end() - static_cast<std::ptrdiff_t>(MaxLogMessages));
    }

    return std::size(messages) + std::size(queued) > MaxLogMessages ? std::size(messages) + std::size(queued) - MaxLogMessages :
                                                                      size_t{ 0U };
}

void evictAndPushQueuedMessages(tr_log_messages& messages, tr_log_messages& queued, size_t const excess)
{
    for (size_t i = 0U; i < excess; ++i) {
        messages.pop_front();
    }

    for (auto& msg : queued) {
        warnForError(msg);
        messages.push_back(std::move(msg));
    }
}

} // namespace

void MessageLogWindow::Impl::rebuild_model()
{
    // Populate the store before wrapping it in a filter and attaching it to the view, avoiding per-row signals.
    auto const& messages = log_messages();
    store_ = Gtk::ListStore::create(message_log_cols);
    addLatestMessagesToStore(*store_, messages, std::size(messages));

    filter_ = Gtk::TreeModelFilter::create(store_);
    filter_->set_visible_func(sigc::mem_fun(*this, &Impl::isRowVisible));
    view_->set_model(filter_);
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

    bool const pinned_to_new = is_pinned_to_new();
    auto& messages = log_messages();
    auto const excess = trimAndComputeExcess(messages, new_messages);

    // Front-erasing or appending many rows on a TreeModelFilter-wrapped ListStore triggers quadratic
    // filter offset updates and per-row signals; rebuild off-view in O(N) on large bursts.
    auto constexpr RebuildThreshold = size_t{ 64U };
    if (excess > RebuildThreshold || std::size(new_messages) > RebuildThreshold) {
        auto const place = get_place();
        view_->unset_model();
        filter_ = {};
        store_ = {};

        evictAndPushQueuedMessages(messages, new_messages, excess);
        rebuild_model();
        restore_place(place, static_cast<int>(excess));
    } else {
        for (size_t i = 0U; i < excess; ++i) {
            // Erase from the store before popping so row `tr_msg` pointers stay valid during erase signals.
            if (auto const first = store_->children().begin(); first != store_->children().end()) {
                store_->erase(first);
            }
            messages.pop_front();
        }

        auto const n_messages = std::size(new_messages);
        evictAndPushQueuedMessages(messages, new_messages, 0U);
        addLatestMessagesToStore(*store_, messages, n_messages);
    }

    if (pinned_to_new) {
        scroll_to_bottom();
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

    auto* const level_combo = gtr_get_widget<Gtk::ComboBox>(builder, "level_combo");
    level_combo_init(level_combo, maxLevel_);
    maxLevel_ = static_cast<tr_log_level>(gtr_combo_box_get_active_enum(*level_combo));
    tr_logSetLevel(maxLevel_);
    prefs_.set(TR_KEY_message_level, maxLevel_);
    level_combo->signal_changed().connect([this, level_combo] { level_combo_changed_cb(level_combo); });

    window_.insert_action_group("win", action_group);

    // Drain any queued log messages before building the model so the initial populate runs once with no listeners.
    auto& messages = log_messages();
    auto queued = tr_logGetQueue();
    auto const excess = trimAndComputeExcess(messages, queued);
    evictAndPushQueuedMessages(messages, queued, excess);

    rebuild_model();

    setup_item_view_button_event_handling(*view_);
    appendTimeColumn(*view_);
    appendTextColumn(*view_, _("Name"), message_log_cols.name, 200);
    appendTextColumn(*view_, _("Message"), message_log_cols.message, 500);

    scroll_to_bottom();
}
