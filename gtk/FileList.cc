// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "FileList.h"

#include "GtkCompat.h"
#include "HigWorkarea.h" // GUI_PAD, GUI_PAD_BIG
#include "IconCache.h"
#include "Session.h"
#include "Utils.h"

#include <libtransmission-app/file-tree.h>
#include <libtransmission-app/open-path.h>
#include <libtransmission-app/torrent-details.h>
#include <libtransmission-app/torrent.h>

#include <libtransmission/types.h>
#include <libtransmission/utils.h>
#include <libtransmission/values.h>

#include <gtkmm/cellrendererpixbuf.h>
#include <gtkmm/cellrendererprogress.h>
#include <gtkmm/cellrenderertext.h>
#include <gtkmm/cellrenderertoggle.h>
#include <gtkmm/treemodel.h>
#include <gtkmm/treemodelcolumn.h>
#include <gtkmm/treerowreference.h>
#include <gtkmm/treeselection.h>
#include <gtkmm/treestore.h>
#include <gtkmm/treeview.h>

#include <giomm/icon.h>

#include <glibmm/i18n.h>
#include <glibmm/markup.h>

#include <fmt/format.h>

#include <algorithm>
#include <cmath> // std::lround()
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace std::literals;

namespace
{

using tr::app::FileTree;

class FileModelColumns : public Gtk::TreeModelColumnRecord
{
public:
    FileModelColumns() noexcept
    {
        add(icon);
        add(label);
        add(label_esc);
        add(prog);
        add(prog_str);
        add(prog_key);
        add(id);
        add(size);
        add(size_str);
        add(priority);
        add(enabled);
    }

    Gtk::TreeModelColumn<Glib::RefPtr<Gio::Icon>> icon;
    Gtk::TreeModelColumn<Glib::ustring> label;
    Gtk::TreeModelColumn<Glib::ustring> label_esc;
    Gtk::TreeModelColumn<int> prog;
    Gtk::TreeModelColumn<Glib::ustring> prog_str;
    Gtk::TreeModelColumn<int> prog_key; // progress in 0.01% steps, for sorting and change checks
    Gtk::TreeModelColumn<FileTree::Id> id; // the row's `FileTree` node
    Gtk::TreeModelColumn<uint64_t> size;
    Gtk::TreeModelColumn<Glib::ustring> size_str;
    Gtk::TreeModelColumn<int> priority; // `FileTree::priority_rank()`
    Gtk::TreeModelColumn<int> enabled; // `FileTree::wanted_rank()`
};

FileModelColumns const file_cols;

// shows `node`'s name in `iter`'s row; a file's icon follows its name's type
void show_row_name(Gtk::TreeModel::iterator const& iter, FileTree::Node const& node)
{
    auto const label = Glib::ustring{ node.name };
    auto const mime_type = node.is_folder() ? DirectoryMimeType : tr_get_mime_type_for_filename(node.name);
    (*iter)[file_cols.label] = label;
    (*iter)[file_cols.label_esc] = Glib::Markup::escape_text(label);
    (*iter)[file_cols.icon] = gtr_get_mime_type_icon(mime_type);
}

// a row's size, progress, wanted and priority, as its sortable columns hold them
struct RowValues {
    uint64_t size = 0U;
    int prog_key = 0;
    int enabled = 0;
    int priority = 0;

    [[nodiscard]] static RowValues of(FileTree::Node const& node) noexcept
    {
        return {
            .size = node.size,
            // Percent compares at 0.01%, so equal keys display the same
            .prog_key = static_cast<int>(std::lround(node.progress().to_fraction() * 10'000)),
            .enabled = FileTree::wanted_rank(node.wanted),
            .priority = FileTree::priority_rank(node.priority),
        };
    }

    [[nodiscard]] static RowValues of(Gtk::TreeModel::iterator const& iter)
    {
        return {
            .size = iter->get_value(file_cols.size),
            .prog_key = iter->get_value(file_cols.prog_key),
            .enabled = iter->get_value(file_cols.enabled),
            .priority = iter->get_value(file_cols.priority),
        };
    }

    // whether `that` has another value in the column that sorts the rows
    [[nodiscard]] bool sorts_apart_from(RowValues const& that, int const sort_column_id) const noexcept
    {
        return (sort_column_id == file_cols.size.index() && size != that.size) ||
            (sort_column_id == file_cols.prog_key.index() && prog_key != that.prog_key) ||
            (sort_column_id == file_cols.enabled.index() && enabled != that.enabled) ||
            (sort_column_id == file_cols.priority.index() && priority != that.priority);
    }
};

// Shows `node`'s size, progress, wanted and priority in `iter`'s row. With `old`,
// what the row shows now, sets only the columns that change: each set redraws the row.
void show_row_values(Gtk::TreeModel::iterator const& iter, FileTree::Node const& node, RowValues const* const old)
{
    auto const now = RowValues::of(node);

    if (old == nullptr || now.size != old->size) {
        (*iter)[file_cols.size] = now.size;
        (*iter)[file_cols.size_str] = tr_strlsize(now.size);
    }

    if (old == nullptr || now.prog_key != old->prog_key) {
        auto const progress = node.progress();
        (*iter)[file_cols.prog] = static_cast<int>(100 * progress.to_fraction());
        (*iter)[file_cols.prog_str] = fmt::format(
            fmt::runtime(_("{percent}%")),
            fmt::arg("percent", progress.to_whole_string()));
        (*iter)[file_cols.prog_key] = now.prog_key;
    }

    if (old == nullptr || now.enabled != old->enabled) {
        (*iter)[file_cols.enabled] = now.enabled;
    }

    if (old == nullptr || now.priority != old->priority) {
        (*iter)[file_cols.priority] = now.priority;
    }
}

} // namespace

class FileList::Impl
{
public:
    Impl(
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::ustring const& view_name,
        Glib::RefPtr<Session> const& core,
        tr::app::TorrentDetails* details);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

    void update();
    void set_preview(std::vector<tr::app::TorrentFile> files);
    void clear();

    [[nodiscard]] std::span<tr::app::TorrentFile const> preview_files() const noexcept
    {
        if (details_ != nullptr) {
            return {};
        }

        return tree_.files();
    }

private:
    // shows `tree_`'s new values in the rows that `ids` name
    void show_values(std::span<FileTree::Id const> ids);

    // rebuilds the model from `tree_`
    void build_store();

    void set_wanted(std::vector<tr_file_index_t> const& files, bool wanted);
    void set_priority(std::vector<tr_file_index_t> const& files, tr_priority_t priority);

    // the details dialog's one torrent; nullptr while it shows several, or in a preview
    [[nodiscard]] tr::app::Torrent const* torrent() const noexcept
    {
        return details_ != nullptr ? details_->single_torrent() : nullptr;
    }

    bool getAndSelectEventPath(double view_x, double view_y, Gtk::TreeViewColumn*& col, Gtk::TreeModel::Path& path);

    [[nodiscard]] std::vector<tr_file_index_t> getActiveFilesForPath(Gtk::TreeModel::Path const& path) const;

    bool onViewButtonPressed(guint button, TrGdkModifierType state, double view_x, double view_y);
    bool onViewPathToggled(Gtk::TreeViewColumn* col, Gtk::TreeModel::Path const& path);
    void onRowActivated(Gtk::TreeModel::Path const& path, Gtk::TreeViewColumn* col);
    void cell_edited_callback(Glib::ustring const& newname);

private:
    Glib::RefPtr<Session> const core_;

    // the details dialog's, which sends a live torrent's edits; nullptr in an add
    // dialog, whose list previews a torrent that the session doesn't have yet
    tr::app::TorrentDetails* const details_;

    Gtk::TreeView* view_ = nullptr;
    Glib::RefPtr<Gtk::TreeStore> store_;
    std::vector<Gtk::TreeModel::iterator> rows_; // `store_`'s rows, by `FileTree` Id; a re-sort keeps them valid

    // The row whose name the user is editing. It follows the row as a resort moves it,
    // e.g. when a rename's re-fetch relabels another row; the edit's path would not.
    Gtk::TreeRowReference editing_row_;

    // The shown files: a preview's, which hold the user's choices, or a copy of a
    // live torrent's, which shows the user's edits before the session answers them.
    FileTree tree_;
};

void FileList::Impl::show_values(std::span<FileTree::Id const> const ids)
{
    auto order = TR_GTK_SORT_TYPE(ASCENDING);
    int sort_column_id = 0;
    store_->get_sort_column_id(sort_column_id, order);

    auto const resort = std::ranges::any_of(ids, [this, sort_column_id](FileTree::Id const id) {
        return RowValues::of(tree_.node(id)).sorts_apart_from(RowValues::of(rows_[id]), sort_column_id);
    });

    // A new value in the sort column moves its row with a scan of its
    // siblings, so the rows sort once instead.
    if (resort) {
        store_->set_sort_column(GTK_TREE_SORTABLE_UNSORTED_SORT_COLUMN_ID, TR_GTK_SORT_TYPE(ASCENDING));
    }

    for (auto const id : ids) {
        auto const old = RowValues::of(rows_[id]);
        show_row_values(rows_[id], tree_.node(id), &old);
    }

    if (resort) {
        store_->set_sort_column(sort_column_id, order);
    }
}

// If `path` is a selected row, the files at or below each selected row;
// else the files at or below `path`. A click edits the selection as a batch.
std::vector<tr_file_index_t> FileList::Impl::getActiveFilesForPath(Gtk::TreeModel::Path const& path) const
{
    auto paths = std::vector<Gtk::TreeModel::Path>{ path };
    if (auto const sel = view_->get_selection(); sel->is_selected(path)) {
        paths = sel->get_selected_rows();
    }

    auto rows = std::vector<FileTree::Id>{};
    for (auto const& row_path : paths) {
        if (auto const iter = store_->get_iter(row_path); iter) {
            rows.push_back(iter->get_value(file_cols.id));
        }
    }

    return tree_.files_under(rows);
}

void FileList::update()
{
    impl_->update();
}

void FileList::set_preview(std::vector<tr::app::TorrentFile> files)
{
    impl_->set_preview(std::move(files));
}

void FileList::clear()
{
    impl_->clear();
}

std::span<tr::app::TorrentFile const> FileList::preview_files() const noexcept
{
    return impl_->preview_files();
}

void FileList::Impl::update()
{
    // a preview has no torrent to follow
    if (details_ == nullptr) {
        return;
    }

    auto const* const tor = torrent();
    auto const files = tor != nullptr ? std::span<tr::app::TorrentFile const>{ tor->files() } :
                                        std::span<tr::app::TorrentFile const>{};

    // until `clear()`, the rows follow the same torrent's files,
    // keeping the user's edits until the session answers them
    if (auto const changes = tree_.update(files, details_->edits_pending()); changes) {
        for (auto const id : changes->names) {
            show_row_name(rows_[id], tree_.node(id));
        }

        show_values(changes->values);
        return;
    }

    tree_ = FileTree{ { std::begin(files), std::end(files) } };
    build_store();
}

void FileList::Impl::set_preview(std::vector<tr::app::TorrentFile> files)
{
    tree_ = FileTree{ std::move(files) };
    build_store();
}

void FileList::Impl::clear()
{
    tree_ = FileTree{};
    build_store();
}

void FileList::Impl::build_store()
{
    store_ = Gtk::TreeStore::create(file_cols);
    editing_row_ = {};

    // A row's parent has a lower Id, so its row is added first. Each row goes
    // first among its siblings, where adding it and setting its columns skip
    // a walk over them; the sort below orders the rows.
    rows_.assign(tree_.size(), {});
    for (auto id = FileTree::Id{ FileTree::Root + 1U }, n = static_cast<FileTree::Id>(tree_.size()); id < n; ++id) {
        auto const& node = tree_.node(id);
        auto const iter = node.parent == FileTree::Root ? store_->prepend() : store_->prepend(rows_[node.parent]->children());
        (*iter)[file_cols.id] = id;
        show_row_name(iter, node);
        show_row_values(iter, node, nullptr);
        rows_[id] = iter;
    }

    view_->set_model(store_);

    /* set default sort by label */
    store_->set_sort_column(file_cols.label, TR_GTK_SORT_TYPE(ASCENDING));

    view_->expand_row(Gtk::TreeModel::Path("0"), false);
}

/***
****
***/

namespace
{

// whether a click in `col` edits a row's wanted or priority
[[nodiscard]] bool is_choice_column(Gtk::TreeViewColumn const& col)
{
    auto const id = col.get_sort_column_id();
    return id == file_cols.enabled.index() || id == file_cols.priority.index();
}

void renderDownload(Gtk::CellRenderer* renderer, Gtk::TreeModel::const_iterator const& iter)
{
    auto* const toggle_renderer = dynamic_cast<Gtk::CellRendererToggle*>(renderer);
    g_assert(toggle_renderer != nullptr);
    if (toggle_renderer == nullptr) {
        return;
    }

    auto const enabled = iter->get_value(file_cols.enabled);
    toggle_renderer->property_inconsistent() = enabled == FileTree::wanted_rank(std::nullopt);
    toggle_renderer->property_active() = enabled == FileTree::wanted_rank(true);
}

void renderPriority(Gtk::CellRenderer* renderer, Gtk::TreeModel::const_iterator const& iter)
{
    auto* const text_renderer = dynamic_cast<Gtk::CellRendererText*>(renderer);
    g_assert(text_renderer != nullptr);
    if (text_renderer == nullptr) {
        return;
    }

    Glib::ustring text;

    switch (iter->get_value(file_cols.priority)) {
    case FileTree::priority_rank(TR_PRI_HIGH):
        text = _("High");
        break;

    case FileTree::priority_rank(TR_PRI_NORMAL):
        text = _("Normal");
        break;

    case FileTree::priority_rank(TR_PRI_LOW):
        text = _("Low");
        break;

    default:
        text = _("Mixed");
        break;
    }

    text_renderer->property_text() = text;
}

} // namespace

// a folder opens, as a file does
void FileList::Impl::onRowActivated(Gtk::TreeModel::Path const& path, Gtk::TreeViewColumn* const col)
{
    // a click in the wanted or priority column edits the row
    if (col != nullptr && is_choice_column(*col)) {
        return;
    }

    auto const* const tor = torrent();
    auto const iter = store_->get_iter(path);
    if (tor == nullptr || !iter) {
        return;
    }

    auto const id = iter->get_value(file_cols.id);
    if (auto const filename = tr::app::open_path(*core_, *tor, tree_.path(id), tree_.path_kind(id)); filename) {
        gtr_open_file(*filename);
    }
}

bool FileList::Impl::onViewPathToggled(Gtk::TreeViewColumn* col, Gtk::TreeModel::Path const& path)
{
    if (col == nullptr || path.empty() || !is_choice_column(*col) || (details_ != nullptr && torrent() == nullptr)) {
        return false;
    }

    auto const iter = store_->get_iter(path);
    if (!iter) {
        return false;
    }

    auto const& node = tree_.node(iter->get_value(file_cols.id));
    auto const files = getActiveFilesForPath(path);

    if (col->get_sort_column_id() == file_cols.priority.index()) {
        set_priority(files, FileTree::next_priority(node.priority));
    } else {
        set_wanted(files, FileTree::toggled_wanted(node.wanted));
    }

    return true;
}

/**
 * @note 'col' and 'path' are assumed not to be nullptr.
 */
bool FileList::Impl::getAndSelectEventPath(double view_x, double view_y, Gtk::TreeViewColumn*& col, Gtk::TreeModel::Path& path)
{
    int cell_x = 0;
    int cell_y = 0;

    if (view_->get_path_at_pos(static_cast<int>(view_x), static_cast<int>(view_y), path, col, cell_x, cell_y)) {
        if (auto const sel = view_->get_selection(); !sel->is_selected(path)) {
            sel->unselect_all();
            sel->select(path);
        }

        return true;
    }

    return false;
}

bool FileList::Impl::onViewButtonPressed(guint button, TrGdkModifierType state, double view_x, double view_y)
{
    Gtk::TreeViewColumn* col = nullptr;
    Gtk::TreeModel::Path path;
    bool handled = false;

    if (button == GDK_BUTTON_PRIMARY &&
        (state & (TR_GDK_MODIFIED_TYPE(SHIFT_MASK) | TR_GDK_MODIFIED_TYPE(CONTROL_MASK))) == TrGdkModifierType{} &&
        getAndSelectEventPath(view_x, view_y, col, path)) {
        handled = onViewPathToggled(col, path);
    }

    return handled;
}

void FileList::Impl::set_wanted(std::vector<tr_file_index_t> const& files, bool const wanted)
{
    if (auto const edit = tree_.set_wanted(files, wanted); !std::empty(edit.files)) {
        if (details_ != nullptr) {
            details_->set_files_wanted(edit.files, wanted);
        }

        show_values(edit.rows);
    }
}

void FileList::Impl::set_priority(std::vector<tr_file_index_t> const& files, tr_priority_t const priority)
{
    if (auto const edit = tree_.set_priority(files, priority); !std::empty(edit.files)) {
        if (details_ != nullptr) {
            details_->set_files_priority(edit.files, priority);
        }

        show_values(edit.rows);
    }
}

// On success the session's re-fetch brings the new name, and `update()` shows it;
// `Application` reports a failure.
void FileList::Impl::cell_edited_callback(Glib::ustring const& newname)
{
    auto const row = std::exchange(editing_row_, {});
    if (torrent() == nullptr || !row.is_valid()) {
        return;
    }

    if (auto const iter = store_->get_iter(row.get_path()); iter) {
        core_->rename_torrent_path(details_->ids(), tree_.path(iter->get_value(file_cols.id)), newname.raw());
    }
}

FileList::FileList(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::ustring const& view_name,
    Glib::RefPtr<Session> const& core,
    tr::app::TorrentDetails* const details)
    : Gtk::ScrolledWindow(cast_item)
    , impl_(std::make_unique<Impl>(builder, view_name, core, details))
{
}

FileList::Impl::Impl(
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::ustring const& view_name,
    Glib::RefPtr<Session> const& core,
    tr::app::TorrentDetails* const details)
    : core_(core)
    , details_(details)
    , view_(gtr_get_widget<Gtk::TreeView>(builder, view_name))
{
    static constexpr auto FileAndSizeScale = 0.8;

    /* create the view */
    view_->signal_row_activated().connect(sigc::mem_fun(*this, &Impl::onRowActivated));
    setup_item_view_button_event_handling(
        *view_,
        [this](guint button, TrGdkModifierType state, double view_x, double view_y, bool /*context_menu_requested*/) {
            return onViewButtonPressed(button, state, view_x, view_y);
        },
        [this](double view_x, double view_y) { return on_item_view_button_released(*view_, view_x, view_y); });

    /* set up view */
    auto const sel = view_->get_selection();
    sel->set_mode(TR_GTK_SELECTION_MODE(MULTIPLE));
    view_->expand_all();
    view_->set_search_column(file_cols.label);

    {
        /* add file column */
        auto* col = Gtk::make_managed<Gtk::TreeViewColumn>();
        col->set_expand(true);
        col->set_title(_("Name"));
        col->set_resizable(true);
        auto* icon_rend = Gtk::make_managed<Gtk::CellRendererPixbuf>();
        col->pack_start(*icon_rend, false);
        col->add_attribute(icon_rend->property_gicon(), file_cols.icon);
#if GTKMM_CHECK_VERSION(4, 0, 0)
        icon_rend->property_icon_size() = Gtk::IconSize::NORMAL;
#else
        icon_rend->property_stock_size() = Gtk::ICON_SIZE_MENU;
#endif
        /* add text renderer */
        auto* text_rend = Gtk::make_managed<Gtk::CellRendererText>();
        text_rend->property_editable() = details_ != nullptr; // a preview's names are the torrent's own
        text_rend->property_ellipsize() = TR_PANGO_ELLIPSIZE_MODE(END);
        text_rend->property_scale() = FileAndSizeScale;
        text_rend->signal_editing_started().connect([this](Gtk::CellEditable* /*editable*/, Glib::ustring const& path) {
            editing_row_ = Gtk::TreeRowReference{ store_, Gtk::TreeModel::Path{ path } };
        });
        text_rend->signal_edited().connect(sigc::hide<0>(sigc::mem_fun(*this, &Impl::cell_edited_callback)));
        col->pack_start(*text_rend, true);
        col->set_spacing(GUI_PAD_SMALL);
        col->add_attribute(text_rend->property_text(), file_cols.label);
        col->set_sort_column(file_cols.label);
        view_->append_column(*col);
    }

    {
        /* add "size" column */
        auto* rend = Gtk::make_managed<Gtk::CellRendererText>();
        rend->property_alignment() = TR_PANGO_ALIGNMENT(RIGHT);
        rend->property_scale() = FileAndSizeScale;
        rend->property_xpad() = GUI_PAD;
        rend->property_xalign() = 1.0F;
        auto* col = Gtk::make_managed<Gtk::TreeViewColumn>(_("Size"), *rend);
        col->set_sizing(TR_GTK_TREE_VIEW_COLUMN_SIZING(GROW_ONLY));
        col->set_sort_column(file_cols.size);
        col->add_attribute(rend->property_text(), file_cols.size_str);
        view_->append_column(*col);
    }

    {
        /* add "progress" column */
        auto* rend = Gtk::make_managed<Gtk::CellRendererProgress>();
        auto* col = Gtk::make_managed<Gtk::TreeViewColumn>(_("Progress"), *rend);
        col->add_attribute(rend->property_text(), file_cols.prog_str);
        col->add_attribute(rend->property_value(), file_cols.prog);
        col->set_sizing(TR_GTK_TREE_VIEW_COLUMN_SIZING(FIXED));
        col->set_sort_column(file_cols.prog_key);
        col->set_visible(details_ != nullptr); // a preview has no progress
        view_->append_column(*col);
    }

    {
        /* add "enabled" column */
        auto* rend = Gtk::make_managed<Gtk::CellRendererToggle>();
        auto* col = Gtk::make_managed<Gtk::TreeViewColumn>(_("Download"), *rend);
        col->set_sizing(TR_GTK_TREE_VIEW_COLUMN_SIZING(FIXED));
        col->set_cell_data_func(*rend, sigc::ptr_fun(&renderDownload));
        col->set_sort_column(file_cols.enabled);
        view_->append_column(*col);
    }

    {
        /* add priority column */
        auto* rend = Gtk::make_managed<Gtk::CellRendererText>();
        rend->property_xalign() = 0.5F;
        auto* col = Gtk::make_managed<Gtk::TreeViewColumn>(_("Priority"), *rend);
        col->set_sizing(TR_GTK_TREE_VIEW_COLUMN_SIZING(FIXED));
        col->set_sort_column(file_cols.priority);
        col->set_cell_data_func(*rend, sigc::ptr_fun(&renderPriority));
        view_->append_column(*col);
    }

    /* add tooltip to tree */
    view_->set_tooltip_column(file_cols.label_esc.index());

    build_store();
}

FileList::~FileList() = default;
