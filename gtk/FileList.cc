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

#include <libtransmission-app/torrent-details.h>
#include <libtransmission-app/torrent.h>

#include <libtransmission/string-utils.h>
#include <libtransmission/types.h>
#include <libtransmission/utils.h>
#include <libtransmission/values.h>

#include <gtkmm/cellrendererpixbuf.h>
#include <gtkmm/cellrendererprogress.h>
#include <gtkmm/cellrenderertext.h>
#include <gtkmm/cellrenderertoggle.h>
#include <gtkmm/treemodel.h>
#include <gtkmm/treemodelcolumn.h>
#include <gtkmm/treeselection.h>
#include <gtkmm/treestore.h>
#include <gtkmm/treeview.h>

#include <giomm/icon.h>

#include <glibmm/i18n.h>
#include <glibmm/markup.h>
#include <glibmm/miscutils.h>
#include <glibmm/nodetree.h>

#include <fmt/format.h>

#include <algorithm>
#include <cmath> // std::lround()
#include <cstddef> // size_t
#include <memory>
#include <optional>
#include <span>
#include <stack>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace std::literals;

namespace
{

enum : uint16_t {
    /* these two fields could be any number at all so long as they're not
     * TR_PRI_LOW, TR_PRI_NORMAL, TR_PRI_HIGH, true, or false */
    NOT_SET = 1000,
    MIXED = 1001,
};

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
        add(index);
        add(size);
        add(size_str);
        add(have);
        add(priority);
        add(enabled);
    }

    Gtk::TreeModelColumn<Glib::RefPtr<Gio::Icon>> icon;
    Gtk::TreeModelColumn<Glib::ustring> label;
    Gtk::TreeModelColumn<Glib::ustring> label_esc;
    Gtk::TreeModelColumn<int> prog;
    Gtk::TreeModelColumn<Glib::ustring> prog_str;
    Gtk::TreeModelColumn<int> prog_key; // progress in 0.01% steps for sorting and change checks; -1 before the first refresh
    Gtk::TreeModelColumn<unsigned int> index;
    Gtk::TreeModelColumn<uint64_t> size;
    Gtk::TreeModelColumn<Glib::ustring> size_str;
    Gtk::TreeModelColumn<uint64_t> have;
    Gtk::TreeModelColumn<int> priority;
    Gtk::TreeModelColumn<int> enabled;
};

FileModelColumns const file_cols;

// shows `name` in a row; a file's icon follows its name's type
void set_row_name(Gtk::TreeModel::iterator const& iter, Glib::ustring const& name, bool const is_file)
{
    auto const mime_type = is_file ? tr_get_mime_type_for_filename(name.raw()) : DirectoryMimeType;
    (*iter)[file_cols.label] = name;
    (*iter)[file_cols.label_esc] = Glib::Markup::escape_text(name);
    (*iter)[file_cols.icon] = gtr_get_mime_type_icon(mime_type);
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

    [[nodiscard]] std::span<tr::app::TorrentFile const> preview_files() const
    {
        return details_ == nullptr ? std::span<tr::app::TorrentFile const>{ files_ } : std::span<tr::app::TorrentFile const>{};
    }

private:
    // copies `files`, the shown torrent's as last fetched, into `files_` and shows them
    void sync_from_session(std::span<tr::app::TorrentFile const> files);

    // shows `files_` in the model's rows
    void refresh();

    // rebuilds the model from `files_`
    void build_store();

    [[nodiscard]] bool relabel(std::span<tr_file_index_t const> renamed);

    void set_wanted(std::vector<tr_file_index_t> const& indices, bool wanted);
    void set_priority(std::vector<tr_file_index_t> const& indices, tr_priority_t priority);

    bool getAndSelectEventPath(double view_x, double view_y, Gtk::TreeViewColumn*& col, Gtk::TreeModel::Path& path);

    [[nodiscard]] std::vector<tr_file_index_t> getActiveFilesForPath(Gtk::TreeModel::Path const& path) const;
    [[nodiscard]] std::vector<tr_file_index_t> getSelectedFilesAndDescendants() const;
    [[nodiscard]] std::vector<tr_file_index_t> getSubtree(Gtk::TreeModel::Path const& path) const;

    bool onViewButtonPressed(guint button, TrGdkModifierType state, double view_x, double view_y);
    bool onViewPathToggled(Gtk::TreeViewColumn* col, Gtk::TreeModel::Path const& path);
    void onRowActivated(Gtk::TreeModel::Path const& path, Gtk::TreeViewColumn* col);
    void cell_edited_callback(Glib::ustring const& path_string, Glib::ustring const& newname);

private:
    Glib::RefPtr<Session> const core_;

    // the details dialog's, which sends a live torrent's edits; nullptr in an add
    // dialog, whose list previews a torrent that the session doesn't have yet
    tr::app::TorrentDetails* const details_;

    Gtk::TreeView* view_ = nullptr;
    Glib::RefPtr<Gtk::TreeStore> store_;
    tr_torrent_id_t torrent_id_ = -1; // whose files the rows show; -1 for none, or a preview's

    // The shown files: a preview's, which hold the user's choices, or a copy of a
    // live torrent's, which shows the user's edits before the session answers them.
    std::vector<tr::app::TorrentFile> files_;
};

/***
****
***/

namespace
{

struct RefreshData {
    int sort_column_id = 0;
    bool resort_needed = false;
    std::span<tr::app::TorrentFile const> files;
};

bool refreshFilesForeach(
    Glib::RefPtr<Gtk::TreeStore> const& store,
    Gtk::TreeModel::iterator const& iter,
    RefreshData& refresh_data)
{
    bool const is_file = iter->children().empty();

    auto const old_enabled = iter->get_value(file_cols.enabled);
    auto const old_have = iter->get_value(file_cols.have);
    auto const old_priority = iter->get_value(file_cols.priority);
    auto const old_prog_key = iter->get_value(file_cols.prog_key);
    auto const old_size = iter->get_value(file_cols.size);

    auto new_enabled = int{};
    auto new_have = decltype(old_have){};
    auto new_priority = int{};
    auto new_percent = tr::Values::Percent{};
    auto new_size = decltype(old_size){};

    if (is_file) {
        auto const& file = refresh_data.files[iter->get_value(file_cols.index)];

        new_enabled = static_cast<int>(file.wanted);
        new_priority = int{ file.priority };
        new_have = file.have;
        new_size = file.size;
        new_percent = file.progress();
    } else {
        new_enabled = NOT_SET;
        new_priority = NOT_SET;

        /* since gtk_tree_model_foreach() is depth-first, we can
         * get the `sub' info by walking the immediate children */

        for (auto const& child : iter->children()) {
            auto const child_size = child[file_cols.size];
            auto const child_have = child[file_cols.have];
            auto const child_priority = child[file_cols.priority];
            auto const child_enabled = child[file_cols.enabled];

            if (child_enabled != static_cast<int>(false) && (child_enabled != NOT_SET)) {
                new_size += child_size;
                new_have += child_have;
            }

            if (new_enabled == NOT_SET) {
                new_enabled = child_enabled;
            } else if (new_enabled != child_enabled) {
                new_enabled = MIXED;
            }

            if (new_priority == NOT_SET) {
                new_priority = child_priority;
            } else if (new_priority != child_priority) {
                new_priority = MIXED;
            }
        }

        new_percent = tr::Values::Percent{ new_have, new_size };
    }

    // Percent compares at 0.01%, so equal keys display the same
    auto const new_prog_key = static_cast<int>(std::lround(new_percent.to_fraction() * 10'000));

    if (!refresh_data.resort_needed &&
        ((refresh_data.sort_column_id == file_cols.priority.index() && new_priority != old_priority) ||
         (refresh_data.sort_column_id == file_cols.enabled.index() && new_enabled != old_enabled) ||
         (refresh_data.sort_column_id == file_cols.prog_key.index() && new_prog_key != old_prog_key))) {
        /* Changing a value in the sort column can trigger a resort
         * which breaks this foreach () call. (See #3529)
         * As a workaround: if that's about to happen, temporarily disable
         * sorting until we finish walking the tree. */
        refresh_data.resort_needed = true;

        store->set_sort_column(GTK_TREE_SORTABLE_UNSORTED_SORT_COLUMN_ID, TR_GTK_SORT_TYPE(ASCENDING));
    }

    if (new_enabled != old_enabled) {
        (*iter)[file_cols.enabled] = new_enabled;
    }

    if (new_priority != old_priority) {
        (*iter)[file_cols.priority] = new_priority;
    }

    if (new_size != old_size) {
        (*iter)[file_cols.size] = new_size;
        (*iter)[file_cols.size_str] = tr_strlsize(new_size);
    }

    if (new_have != old_have) {
        (*iter)[file_cols.have] = new_have;
    }

    if (new_prog_key != old_prog_key) {
        (*iter)[file_cols.prog] = static_cast<int>(100 * new_percent.to_fraction());
        (*iter)[file_cols.prog_str] = fmt::format(
            fmt::runtime(_("{percent}%")),
            fmt::arg("percent", new_percent.to_whole_string()));
        (*iter)[file_cols.prog_key] = new_prog_key;
    }

    return false; /* keep walking */
}

void gtr_tree_model_foreach_postorder(Glib::RefPtr<Gtk::TreeModel> const& model, Gtk::TreeModel::SlotForeachIter const& func)
{
    auto items = std::stack<Gtk::TreeModel::iterator>();
    if (auto const root_child_it = model->children().begin(); root_child_it) {
        items.push(root_child_it);
    }

    while (!items.empty()) {
        while (items.top()) {
            if (auto const child_it = items.top()->children().begin(); child_it) {
                items.push(child_it);
            } else {
                func(items.top()++);
            }
        }

        items.pop();

        if (!items.empty()) {
            func(items.top()++);
        }
    }
}

// `tor`'s files as last fetched; empty until the session has sent their names
[[nodiscard]] std::span<tr::app::TorrentFile const> session_files(tr::app::Torrent const* const tor)
{
    if (tor == nullptr) {
        return {};
    }

    // a `file_stats` row sizes the list before a `files` row names its entries
    auto const& files = tor->files();
    if (std::ranges::any_of(files, [](tr::app::TorrentFile const& file) { return std::empty(file.name); })) {
        return {};
    }

    return files;
}

} // namespace

void FileList::Impl::sync_from_session(std::span<tr::app::TorrentFile const> const files)
{
    if (std::ranges::equal(files, files_)) {
        return;
    }

    auto const same_files = std::size(files) == std::size(files_);
    auto renamed = std::vector<tr_file_index_t>{};
    for (size_t i = 0, n = same_files ? std::size(files) : 0U; i < n; ++i) {
        if (files[i].name != files_[i].name) {
            renamed.push_back(static_cast<tr_file_index_t>(i));
        }
    }

    files_.assign(std::begin(files), std::end(files));

    if (same_files && relabel(renamed)) {
        refresh();
    } else {
        build_store();
    }
}

void FileList::Impl::refresh()
{
    Gtk::SortType order = TR_GTK_SORT_TYPE(ASCENDING);
    int sort_column_id = 0;
    store_->get_sort_column_id(sort_column_id, order);

    RefreshData refresh_data{ .sort_column_id = sort_column_id, .resort_needed = false, .files = files_ };
    gtr_tree_model_foreach_postorder(store_, [this, &refresh_data](Gtk::TreeModel::iterator const& iter) {
        return refreshFilesForeach(store_, iter, refresh_data);
    });

    if (refresh_data.resort_needed) {
        store_->set_sort_column(sort_column_id, order);
    }
}

// Shows the files' new names in place, keeping the view's expanded and selected rows.
// Returns false if a name doesn't fit the tree's folders, so only a rebuild can show it.
bool FileList::Impl::relabel(std::span<tr_file_index_t const> const renamed)
{
    if (std::empty(renamed)) {
        return true;
    }

    // find the files' rows before renaming any: a new label can re-sort the rows mid-walk
    auto leaves = std::vector<Gtk::TreeModel::iterator>{};
    store_->foreach_iter([&renamed, &leaves](Gtk::TreeModel::iterator const& iter) {
        if (iter->children().empty() && std::ranges::binary_search(renamed, iter->get_value(file_cols.index))) {
            leaves.push_back(iter);
        }
        return false; // keep walking
    });

    if (std::size(leaves) != std::size(renamed)) {
        return false;
    }

    for (auto const& leaf : leaves) {
        // walk up from the file's row, naming each row from the end of the file's path
        auto path = std::string_view{ files_[leaf->get_value(file_cols.index)].name };
        auto row = leaf;
        for (auto has_parent = true; has_parent; row = row->parent()) {
            if (!row) {
                return false; // the path has more folders than the tree
            }

            auto name = path;
            if (auto const slash = path.rfind('/'); slash != std::string_view::npos) {
                name = path.substr(slash + 1U);
                path = path.substr(0U, slash);
            } else {
                has_parent = false;
            }

            if (row->get_value(file_cols.label).raw() != name) {
                set_row_name(row, std::string{ name }, row == leaf);
            }
        }

        if (row) {
            return false; // the path has fewer folders than the tree
        }
    }

    return true;
}

/***
****
***/

namespace
{

bool getSelectedFilesForeach(
    Gtk::TreeModel::iterator const& iter,
    Glib::RefPtr<Gtk::TreeSelection> const& sel,
    std::vector<tr_file_index_t>& indexBuf)
{
    if (bool const is_file = iter->children().empty(); is_file) {
        /* active means: if it's selected or any ancestor is selected */
        bool is_active = sel->is_selected(iter);

        if (!is_active) {
            for (auto walk = iter->parent(); !is_active && walk; walk = walk->parent()) {
                is_active = sel->is_selected(walk);
            }
        }

        if (is_active) {
            indexBuf.push_back(iter->get_value(file_cols.index));
        }
    }

    return false; /* keep walking */
}

} // namespace

std::vector<tr_file_index_t> FileList::Impl::getSelectedFilesAndDescendants() const
{
    auto const sel = view_->get_selection();
    std::vector<tr_file_index_t> indexBuf;
    store_->foreach_iter(
        [&sel, &indexBuf](Gtk::TreeModel::iterator const& iter) { return getSelectedFilesForeach(iter, sel, indexBuf); });
    return indexBuf;
}

namespace
{

bool getSubtreeForeach(
    Gtk::TreeModel::Path const& path,
    Gtk::TreeModel::iterator const& iter,
    Gtk::TreeModel::Path const& subtree_path,
    std::vector<tr_file_index_t>& indexBuf)
{
    if (bool const is_file = iter->children().empty(); is_file && (path == subtree_path || path.is_descendant(subtree_path))) {
        indexBuf.push_back(iter->get_value(file_cols.index));
    }

    return false; /* keep walking */
}

} // namespace

std::vector<tr_file_index_t> FileList::Impl::getSubtree(Gtk::TreeModel::Path const& subtree_path) const
{
    std::vector<tr_file_index_t> indexBuf;
    store_->foreach ([&subtree_path, &indexBuf](Gtk::TreeModel::Path const& path, Gtk::TreeModel::iterator const& iter) {
        return getSubtreeForeach(path, iter, subtree_path, indexBuf);
    });
    return indexBuf;
}

/* if `path' is a selected row, all selected rows are returned.
 * otherwise, only the row indicated by `path' is returned.
 * this is for toggling all the selected rows' states in a batch.
 *
 * indexBuf should be large enough to hold tr_inf.fileCount files.
 */
std::vector<tr_file_index_t> FileList::Impl::getActiveFilesForPath(Gtk::TreeModel::Path const& path) const
{
    if (view_->get_selection()->is_selected(path)) {
        /* clicked in a selected row... use the current selection */
        return getSelectedFilesAndDescendants();
    }

    /* clicked OUTSIDE of the selected row... just use the clicked row */
    return getSubtree(path);
}

/***
****
***/

namespace
{

struct build_data {
    std::span<tr::app::TorrentFile const> files;
    Gtk::TreeStore::iterator iter;
    Glib::RefPtr<Gtk::TreeStore> store;
};

struct row_struct {
    uint64_t length = 0;
    Glib::ustring name;
    int index = 0;
};

using FileRowNode = Glib::NodeTree<row_struct>;

// NOLINTNEXTLINE(misc-const-correctness)
void buildTree(FileRowNode& node, build_data& build)
{
    auto const& child_data = node.data();
    bool const isLeaf = node.child_count() == 0;

    auto const* const file = isLeaf ? &build.files[child_data.index] : nullptr;
    int const priority = file != nullptr ? file->priority : 0;
    bool const enabled = file != nullptr ? file->wanted : true;

    auto const child_iter = build.store->prepend(build.iter->children());
    set_row_name(child_iter, child_data.name, isLeaf);
    (*child_iter)[file_cols.index] = child_data.index;
    (*child_iter)[file_cols.size] = child_data.length;
    (*child_iter)[file_cols.size_str] = tr_strlsize(child_data.length);
    (*child_iter)[file_cols.priority] = priority;
    (*child_iter)[file_cols.enabled] = static_cast<int>(enabled);
    (*child_iter)[file_cols.prog_key] = -1;

    if (!isLeaf) {
        build_data b = build;
        b.iter = child_iter;
        node.foreach ([&b](auto& child_node) { buildTree(child_node, b); }, TR_GLIB_NODE_TREE_TRAVERSE_FLAGS(FileRowNode, ALL));
    }
}

} // namespace

void FileList::update()
{
    impl_->update();
}

void FileList::set_preview(std::vector<tr::app::TorrentFile> files)
{
    impl_->set_preview(std::move(files));
}

std::span<tr::app::TorrentFile const> FileList::preview_files() const
{
    return impl_->preview_files();
}

namespace
{
struct PairHash {
    template<typename T1, typename T2>
    auto operator()(std::pair<T1, T2> const& pair) const
    {
        return std::hash<T1>{}(pair.first) ^ std::hash<T2>{}(pair.second);
    }
};
} // namespace

void FileList::Impl::update()
{
    // a preview has no torrent to follow
    if (details_ == nullptr) {
        return;
    }

    auto const* const tor = details_->single_torrent();
    auto const files = session_files(tor);

    // another torrent's rows are built anew
    if (auto const torrent_id = tor != nullptr ? tor->id() : tr_torrent_id_t{ -1 }; torrent_id != torrent_id_) {
        torrent_id_ = torrent_id;
        files_.assign(std::begin(files), std::end(files));
        build_store();
        return;
    }

    // the same torrent's rows follow its changes once the session has answered the user's edits
    if (!details_->edits_pending()) {
        sync_from_session(files);
    }
}

void FileList::Impl::set_preview(std::vector<tr::app::TorrentFile> files)
{
    files_ = std::move(files);
    build_store();
}

void FileList::Impl::build_store()
{
    /* instantiate the model */
    store_ = Gtk::TreeStore::create(file_cols);

    /* populate the model */
    if (!std::empty(files_)) {
        // build a GNode tree of the files
        auto root = FileRowNode{};

        auto nodes = std::unordered_map<std::pair<FileRowNode* /*parent*/, std::string_view>, FileRowNode*, PairHash>{};

        for (size_t i = 0, n_files = std::size(files_); i < n_files; ++i) {
            auto* parent = &root;
            auto const& file = files_[i];

            auto path = std::string_view{ file.name };
            auto token = std::string_view{};
            while (tr_strv_sep(&path, &token, '/')) {
                auto*& node = nodes[std::make_pair(parent, token)];

                if (node == nullptr) {
                    auto const is_leaf = std::empty(path);

                    node = parent->prepend_data({});
                    auto& node_data = node->data();
                    node_data.name = std::string{ token };
                    node_data.index = is_leaf ? static_cast<int>(i) : -1;
                    node_data.length = is_leaf ? file.size : 0;
                }

                parent = node;
            }
        }

        // now, add them to the model
        struct build_data build;
        build.files = files_;
        build.store = store_;
        root.foreach (
            [&build](auto& child_node) { buildTree(child_node, build); },
            TR_GLIB_NODE_TREE_TRAVERSE_FLAGS(FileRowNode, ALL));

        refresh();
    }

    view_->set_model(store_);

    /* set default sort by label */
    store_->set_sort_column(file_cols.label, TR_GTK_SORT_TYPE(ASCENDING));

    view_->expand_row(Gtk::TreeModel::Path("0"), false);
    // view_->expand_all();
}

/***
****
***/

namespace
{

void renderDownload(Gtk::CellRenderer* renderer, Gtk::TreeModel::const_iterator const& iter)
{
    auto* const toggle_renderer = dynamic_cast<Gtk::CellRendererToggle*>(renderer);
    g_assert(toggle_renderer != nullptr);
    if (toggle_renderer == nullptr) {
        return;
    }

    auto const enabled = iter->get_value(file_cols.enabled);
    toggle_renderer->property_inconsistent() = enabled == MIXED;
    toggle_renderer->property_active() = enabled == static_cast<int>(true);
}

void renderPriority(Gtk::CellRenderer* renderer, Gtk::TreeModel::const_iterator const& iter)
{
    auto* const text_renderer = dynamic_cast<Gtk::CellRendererText*>(renderer);
    g_assert(text_renderer != nullptr);
    if (text_renderer == nullptr) {
        return;
    }

    Glib::ustring text;

    switch (auto const priority = iter->get_value(file_cols.priority); priority) {
    case TR_PRI_HIGH:
        text = _("High");
        break;

    case TR_PRI_NORMAL:
        text = _("Normal");
        break;

    case TR_PRI_LOW:
        text = _("Low");
        break;

    default:
        text = _("Mixed");
        break;
    }

    text_renderer->property_text() = text;
}

// the torrent's current dir, then the labels of `iter`'s row and its ancestors
[[nodiscard]] std::string build_filename(std::string_view const current_dir, Gtk::TreeModel::iterator const& iter)
{
    std::vector<std::string> tokens;
    for (auto child = iter; child; child = child->parent()) {
        tokens.push_back(child->get_value(file_cols.label));
    }

    tokens.emplace_back(current_dir);
    std::ranges::reverse(tokens);
    return Glib::build_filename(tokens);
}

[[nodiscard]] std::optional<std::string> get_filename_to_open(
    std::string_view const current_dir,
    Gtk::TreeModel::iterator const& iter)
{
    auto file = Gio::File::create_for_path(build_filename(current_dir, iter));

    // if the selected file is complete, use it
    if (iter->get_value(file_cols.prog) == 100 && file->query_exists()) {
        return file->get_path();
    }

    // use nearest existing ancestor instead
    for (;;) {
        file = file->get_parent();

        if (!file) {
            return {};
        }

        if (file->query_exists()) {
            return file->get_path();
        }
    }
}
} // namespace

void FileList::Impl::onRowActivated(Gtk::TreeModel::Path const& path, Gtk::TreeViewColumn* /*col*/)
{
    // the files are on the session's machine
    if (!core_->is_local_filesystem()) {
        return;
    }

    auto const* const tor = core_->torrents().find(torrent_id_);
    if (tor == nullptr) {
        return;
    }

    auto const iter = store_->get_iter(path);
    if (!iter) {
        return;
    }

    if (auto const filename = get_filename_to_open(tor->current_dir().sv(), iter); filename) {
        gtr_open_file(*filename);
    }
}

bool FileList::Impl::onViewPathToggled(Gtk::TreeViewColumn* col, Gtk::TreeModel::Path const& path)
{
    if (col == nullptr || path.empty()) {
        return false;
    }

    bool handled = false;

    auto const cid = col->get_sort_column_id();

    if (cid == file_cols.priority.index() || cid == file_cols.enabled.index()) {
        auto const indexBuf = getActiveFilesForPath(path);

        auto const iter = store_->get_iter(path);

        if (cid == file_cols.priority.index()) {
            auto const old_priority = iter->get_value(file_cols.priority);
            auto new_priority = TR_PRI_NORMAL;

            switch (old_priority) {
            case TR_PRI_NORMAL:
                new_priority = TR_PRI_HIGH;
                break;

            case TR_PRI_HIGH:
                new_priority = TR_PRI_LOW;
                break;

            default:
                new_priority = TR_PRI_NORMAL;
                break;
            }

            set_priority(indexBuf, new_priority);
        } else {
            auto const enabled = iter->get_value(file_cols.enabled);
            set_wanted(indexBuf, enabled == static_cast<int>(false));
        }

        handled = true;
    }

    return handled;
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

void FileList::Impl::set_wanted(std::vector<tr_file_index_t> const& indices, bool const wanted)
{
    for (auto const index : indices) {
        files_[index].wanted = wanted;
    }

    if (details_ != nullptr) {
        details_->set_files_wanted(indices, wanted);
    }

    refresh();
}

void FileList::Impl::set_priority(std::vector<tr_file_index_t> const& indices, tr_priority_t const priority)
{
    for (auto const index : indices) {
        files_[index].priority = priority;
    }

    if (details_ != nullptr) {
        details_->set_files_priority(indices, priority);
    }

    refresh();
}

// On success the session's re-fetch brings the new name, and `sync_from_session()` shows it;
// `Application` reports a failure.
void FileList::Impl::cell_edited_callback(Glib::ustring const& path_string, Glib::ustring const& newname)
{
    auto iter = store_->get_iter(path_string);
    if (!iter) {
        return;
    }

    /* build oldpath, relative to the torrent's top as the session names it */
    Glib::ustring oldpath;

    for (;;) {
        oldpath.insert(0, iter->get_value(file_cols.label));

        iter = iter->parent();
        if (!iter) {
            break;
        }

        oldpath.insert(0, 1, '/');
    }

    core_->rename_torrent_path({ torrent_id_ }, oldpath.raw(), newname.raw());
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
        text_rend->signal_edited().connect(sigc::mem_fun(*this, &Impl::cell_edited_callback));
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
