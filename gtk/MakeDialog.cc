// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "MakeDialog.h"

#include "GtkCompat.h"
#include "PathButton.h"
#include "Session.h"
#include "Timer.h"
#include "Utils.h"

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/torrent-creator.h>

#include <libtransmission/announce-list.h>
#include <libtransmission/values.h>

#include <gtkmm/adjustment.h>
#include <gtkmm/checkbutton.h>
#include <gtkmm/entry.h>
#include <gtkmm/label.h>
#include <gtkmm/messagedialog.h>
#include <gtkmm/progressbar.h>
#include <gtkmm/scale.h>
#include <gtkmm/textbuffer.h>
#include <gtkmm/textview.h>

#include <giomm/file.h>

#include <glibmm/i18n.h>
#include <glibmm/miscutils.h>
#include <glibmm/ustring.h>
#include <glibmm/value.h>
#include <glibmm/vectorutils.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/droptarget.h>
#else
#include <gdkmm/dragcontext.h>
#include <gtkmm/selectiondata.h>
#endif

#include <fmt/format.h>
#include <sigslot/signal.hpp>

#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

using namespace std::literals;
using namespace tr::Values;

using tr::app::TorrentCreator;

#if GTKMM_CHECK_VERSION(4, 0, 0)
using FileListValue = Glib::Value<GSList*>;
using FileListHandler = Glib::SListHandler<Glib::RefPtr<Gio::File>>;
#endif

namespace
{

class MakeProgressDialog : public Gtk::Dialog
{
public:
    MakeProgressDialog(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        TorrentCreator& creator,
        Glib::RefPtr<Session> const& core);
    MakeProgressDialog(MakeProgressDialog&&) = delete;
    MakeProgressDialog(MakeProgressDialog const&) = delete;
    MakeProgressDialog& operator=(MakeProgressDialog&&) = delete;
    MakeProgressDialog& operator=(MakeProgressDialog const&) = delete;
    ~MakeProgressDialog() override;

    [[nodiscard]] static std::unique_ptr<MakeProgressDialog> create(TorrentCreator& creator, Glib::RefPtr<Session> const& core);

private:
    void onProgressDialogRefresh();
    void onProgressDialogResponse(int response);

private:
    TorrentCreator& creator_;
    Glib::RefPtr<Session> const core_;

    Gtk::Label* progress_label_ = nullptr;
    Gtk::ProgressBar* progress_bar_ = nullptr;
    sigslot::scoped_connection progress_connection_;
    sigslot::scoped_connection type_changed_connection_;
};

} // namespace

class MakeDialog::Impl
{
public:
    Impl(
        MakeDialog& dialog,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs& prefs);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

private:
    void onSourceToggled(Gtk::CheckButton* tb, PathButton* chooser);
    void onChooserChosen(PathButton* chooser);
    void onResponse(int response);

#if GTKMM_CHECK_VERSION(4, 0, 0)
    bool on_drag_data_received(Glib::ValueBase const& value, double x, double y);
#else
    void on_drag_data_received(
        Glib::RefPtr<Gdk::DragContext> const& drag_context,
        int x,
        int y,
        Gtk::SelectionData const& selection_data,
        guint info,
        guint time_);
#endif

    bool set_dropped_source_path(std::string const& filename);

    void show_trackers_error(tr_announce_list::ParseError const& error) const;

    void updatePiecesLabel() const;

    void setFilename(std::string_view filename);

    void onPieceSizeUpdated();

private:
    MakeDialog& dialog_;
    Glib::RefPtr<Session> const core_;
    tr::app::Prefs& prefs_;

    Gtk::CheckButton* file_radio_ = nullptr;
    PathButton* file_chooser_ = nullptr;
    Gtk::CheckButton* folder_radio_ = nullptr;
    PathButton* folder_chooser_ = nullptr;
    Gtk::Label* pieces_lb_ = nullptr;
    Gtk::Scale* piece_size_scale_ = nullptr;
    PathButton* destination_chooser_ = nullptr;
    Gtk::CheckButton* comment_check_ = nullptr;
    Gtk::Entry* comment_entry_ = nullptr;
    Gtk::CheckButton* private_check_ = nullptr;
    Gtk::CheckButton* source_check_ = nullptr;
    Gtk::Entry* source_entry_ = nullptr;
    Gtk::TextView* trackers_view_ = nullptr;

    // `timer_maker_` outlives `creator_`; both outlive `progress_dialog_`, which shows the creator's progress
    GlibTimerMaker timer_maker_;
    std::optional<TorrentCreator> creator_;
    std::unique_ptr<MakeProgressDialog> progress_dialog_;
};

void MakeProgressDialog::onProgressDialogRefresh()
{
    using ProgressState = TorrentCreator::Progress::State;

    auto const& progress = creator_.progress();
    auto const is_done = progress.state != ProgressState::Hashing;

    // progress text
    auto str = std::string{};
    auto const name = creator_.builder().name();
    switch (progress.state) {
    case ProgressState::Idle:
        break;

    case ProgressState::Hashing:
        str = fmt::format(fmt::runtime(_("Creating '{path}'")), fmt::arg("path", name));
        break;

    case ProgressState::Saved:
        str = fmt::format(fmt::runtime(_("Created '{path}'")), fmt::arg("path", name));
        break;

    case ProgressState::Failed:
        str = fmt::format(
            fmt::runtime(_("Couldn't create '{path}': {error} ({error_code})")),
            fmt::arg("path", name),
            fmt::arg("error", progress.error.message()),
            fmt::arg("error_code", progress.error.code()));
        break;
    }

    gtr_label_set_text(*progress_label_, str);

    /* progress bar */
    if (is_done || progress.bytes_hashed == 0U) {
        str.clear();
    } else {
        /* how much data we've scanned through to generate checksums */
        str = fmt::format(fmt::runtime(_("Scanned {file_size}")), fmt::arg("file_size", tr_strlsize(progress.bytes_hashed)));
    }

    progress_bar_->set_fraction(progress.percent.to_fraction());
    progress_bar_->set_text(str);

    /* buttons */
    set_response_sensitive(TR_GTK_RESPONSE_TYPE(CANCEL), !is_done);
    set_response_sensitive(TR_GTK_RESPONSE_TYPE(CLOSE), is_done);
    set_response_sensitive(TR_GTK_RESPONSE_TYPE(ACCEPT), creator_.can_seed(*core_));
}

MakeProgressDialog::~MakeProgressDialog()
{
    progress_connection_.disconnect();
    creator_.cancel();
}

void MakeProgressDialog::onProgressDialogResponse(int const response)
{
    switch (response) {
    case TR_GTK_RESPONSE_TYPE(CANCEL):
    case TR_GTK_RESPONSE_TYPE(DELETE_EVENT):
        progress_connection_.disconnect();
        creator_.cancel();
        close();
        break;

    case TR_GTK_RESPONSE_TYPE(ACCEPT):
        set_response_sensitive(TR_GTK_RESPONSE_TYPE(ACCEPT), false);
        creator_.seed(*core_);
        [[fallthrough]];

    case TR_GTK_RESPONSE_TYPE(CLOSE):
        close();
        break;

    default:
        g_assert(0 && "unhandled response");
    }
}

MakeProgressDialog::MakeProgressDialog(
    BaseObjectType* const cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    TorrentCreator& creator,
    Glib::RefPtr<Session> const& core)
    : Gtk::Dialog(cast_item)
    , creator_(creator)
    , core_(core)
    , progress_label_(gtr_get_widget<Gtk::Label>(builder, "progress_label"))
    , progress_bar_(gtr_get_widget<Gtk::ProgressBar>(builder, "progress_bar"))
{
    signal_response().connect(sigc::mem_fun(*this, &MakeProgressDialog::onProgressDialogResponse));

    progress_connection_ = creator_.progress_changed.connect_scoped(&MakeProgressDialog::onProgressDialogRefresh, this);
    // whether the torrent can be seeded also depends on the session's type
    type_changed_connection_ = core_->type_changed.connect_scoped(&MakeProgressDialog::onProgressDialogRefresh, this);
    onProgressDialogRefresh();
}

std::unique_ptr<MakeProgressDialog> MakeProgressDialog::create(TorrentCreator& creator, Glib::RefPtr<Session> const& core)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("MakeProgressDialog.ui"));
    return std::unique_ptr<MakeProgressDialog>(
        gtr_get_widget_derived<MakeProgressDialog>(builder, "MakeProgressDialog", creator, core));
}

void MakeDialog::Impl::onResponse(int const response)
{
    if (response == TR_GTK_RESPONSE_TYPE(CLOSE) || response == TR_GTK_RESPONSE_TYPE(DELETE_EVENT)) {
        dialog_.close();
        return;
    }

    if (response != TR_GTK_RESPONSE_TYPE(ACCEPT) || !creator_.has_value() || progress_dialog_) {
        return;
    }

    auto choices = TorrentCreator::Choices{};
    choices.destination_dir = destination_chooser_->get_filename();
    if (std::empty(choices.destination_dir)) {
        return; // a folder with no local path, which the button shows as "(None)"
    }
    choices.trackers = trackers_view_->get_buffer()->get_text(false).raw();
    if (comment_check_->get_active()) {
        choices.comment = comment_entry_->get_text().raw();
    }
    if (source_check_->get_active()) {
        choices.source = source_entry_->get_text().raw();
    }
    choices.is_private = private_check_->get_active();

    if (auto const error = creator_->start(choices, prefs_)) {
        show_trackers_error(*error);
        return;
    }

    // show the .torrent's progress
    dialog_.set_sensitive(false);
    progress_dialog_ = MakeProgressDialog::create(*creator_, core_);
    progress_dialog_->set_transient_for(dialog_);
    gtr_window_on_close(*progress_dialog_, [this] {
        progress_dialog_.reset();
        if (creator_->should_close_dialog()) {
            dialog_.close();
        } else {
            dialog_.set_sensitive(true);
        }
    });
    progress_dialog_->show();
}

/***
****
***/

void MakeDialog::Impl::show_trackers_error(tr_announce_list::ParseError const& error) const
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

    // select the line, ready to fix; count `\n` directly so bare `\r` and U+2029 match `parse()`
    auto const buffer = trackers_view_->get_buffer();
    auto begin = buffer->begin();
    for (auto line = size_t{ 1U }; line < error.line && !begin.is_end(); ++begin) {
        if (*begin == '\n') {
            ++line;
        }
    }
    auto end = begin;
    while (!end.is_end() && *end != '\n') {
        ++end;
    }
    if (!end.is_end() && end != begin) {
        auto prev = end;
        if (*--prev == '\r') {
            end = prev;
        }
    }
    buffer->select_range(begin, end);
    trackers_view_->scroll_to(buffer->get_insert());
    trackers_view_->grab_focus();

    auto w = std::make_shared<Gtk::MessageDialog>(
        dialog_,
        text,
        false,
        TR_GTK_MESSAGE_TYPE(ERROR),
        TR_GTK_BUTTONS_TYPE(CLOSE),
        true);
    w->signal_response().connect([w](int /*response*/) mutable { w.reset(); });
    w->show();
}

void MakeDialog::Impl::updatePiecesLabel() const
{
    auto gstr = Glib::ustring();

    if (!creator_.has_value()) {
        gstr += _("No source selected");
    } else {
        auto const& builder = creator_->builder();
        gstr += fmt::format(
            fmt::runtime(
                ngettext("{total_size} in {file_count:L} file", "{total_size} in {file_count:L} files", builder.file_count())),
            fmt::arg("total_size", tr_strlsize(builder.total_size())),
            fmt::arg("file_count", builder.file_count()));
        gstr += ' ';
        gstr += fmt::format(
            fmt::runtime(ngettext(
                "({piece_count:L} BitTorrent piece @ {piece_size})",
                "({piece_count:L} BitTorrent pieces @ {piece_size})",
                builder.piece_count())),
            fmt::arg("piece_count", builder.piece_count()),
            fmt::arg("piece_size", Memory{ builder.piece_size(), Memory::Units::Bytes }.to_string()));
    }

    pieces_lb_->set_text(gstr);
    piece_size_scale_->set_visible(creator_.has_value());
}

void MakeDialog::Impl::setFilename(std::string_view const filename)
{
    if (progress_dialog_) {
        return;
    }

    creator_.reset();

    if (!filename.empty()) {
        piece_size_scale_->set_value(creator_.emplace(filename, timer_maker_).piece_size_exponent());
    }

    updatePiecesLabel();
}

void MakeDialog::Impl::onChooserChosen(PathButton* chooser)
{
    setFilename(chooser->get_filename());
}

void MakeDialog::Impl::onSourceToggled(Gtk::CheckButton* tb, PathButton* chooser)
{
    if (tb->get_active()) {
        onChooserChosen(chooser);
    }
}

bool MakeDialog::Impl::set_dropped_source_path(std::string const& filename)
{
    auto const kind = TorrentCreator::data_kind(filename);
    if (!kind) {
        return false;
    }

    if (*kind == TorrentCreator::DataKind::Folder) {
        folder_radio_->set_active(true);
        folder_chooser_->set_filename(filename);
    } else {
        file_radio_->set_active(true);
        file_chooser_->set_filename(filename);
    }

    return true;
}

#if GTKMM_CHECK_VERSION(4, 0, 0)

bool MakeDialog::Impl::on_drag_data_received(Glib::ValueBase const& value, double /*x*/, double /*y*/)
{
    if (G_VALUE_HOLDS(value.gobj(), GDK_TYPE_FILE_LIST)) {
        FileListValue files_value;
        files_value.init(value.gobj());
        if (auto const files = FileListHandler::slist_to_vector(files_value.get(), Glib::OwnershipType::OWNERSHIP_NONE);
            !files.empty()) {
            return set_dropped_source_path(files.front()->get_path());
        }
    }

    return false;
}

#else

void MakeDialog::Impl::on_drag_data_received(
    Glib::RefPtr<Gdk::DragContext> const& drag_context,
    int /*x*/,
    int /*y*/,
    Gtk::SelectionData const& selection_data,
    guint /*info*/,
    guint time_)
{
    bool success = false;

    if (auto const uris = selection_data.get_uris(); !uris.empty()) {
        // a URI that names no local file has no path
        success = set_dropped_source_path(Gio::File::create_for_uri(uris.front())->get_path());
    }

    drag_context->drag_finish(success, false, time_);
}

#endif

MakeDialog::MakeDialog(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Window& parent,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs& prefs)
    : Gtk::Dialog(cast_item)
    , impl_(std::make_unique<Impl>(*this, builder, core, prefs))
{
    set_transient_for(parent);
}

MakeDialog::~MakeDialog() = default;

std::unique_ptr<MakeDialog> MakeDialog::create(Gtk::Window& parent, Glib::RefPtr<Session> const& core, tr::app::Prefs& prefs)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("MakeDialog.ui"));
    return std::unique_ptr<MakeDialog>(gtr_get_widget_derived<MakeDialog>(builder, "MakeDialog", parent, core, prefs));
}

MakeDialog::Impl::Impl(
    MakeDialog& dialog,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs& prefs)
    : dialog_(dialog)
    , core_(core)
    , prefs_(prefs)
    , file_radio_(gtr_get_widget<Gtk::CheckButton>(builder, "source_file_radio"))
    , file_chooser_(gtr_get_widget_derived<PathButton>(builder, "source_file_button"))
    , folder_radio_(gtr_get_widget<Gtk::CheckButton>(builder, "source_folder_radio"))
    , folder_chooser_(gtr_get_widget_derived<PathButton>(builder, "source_folder_button"))
    , pieces_lb_(gtr_get_widget<Gtk::Label>(builder, "source_size_label"))
    , piece_size_scale_(gtr_get_widget<Gtk::Scale>(builder, "piece_size_scale"))
    , destination_chooser_(gtr_get_widget_derived<PathButton>(builder, "destination_button"))
    , comment_check_(gtr_get_widget<Gtk::CheckButton>(builder, "comment_check"))
    , comment_entry_(gtr_get_widget<Gtk::Entry>(builder, "comment_entry"))
    , private_check_(gtr_get_widget<Gtk::CheckButton>(builder, "private_check"))
    , source_check_(gtr_get_widget<Gtk::CheckButton>(builder, "source_check"))
    , source_entry_(gtr_get_widget<Gtk::Entry>(builder, "source_entry"))
    , trackers_view_(gtr_get_widget<Gtk::TextView>(builder, "trackers_view"))
{
    dialog_.signal_response().connect(sigc::mem_fun(*this, &Impl::onResponse));

    destination_chooser_->set_filename(
        TorrentCreator::destination_dir(prefs_, Glib::get_user_special_dir(TR_GLIB_USER_DIRECTORY(DESKTOP))));

    folder_radio_->signal_toggled().connect([this] { onSourceToggled(folder_radio_, folder_chooser_); });
    folder_chooser_->signal_selection_changed().connect([this] { onChooserChosen(folder_chooser_); });

    file_radio_->signal_toggled().connect([this] { onSourceToggled(file_radio_, file_chooser_); });
    file_chooser_->signal_selection_changed().connect([this] { onChooserChosen(file_chooser_); });

    pieces_lb_->set_markup(fmt::format("<i>{:s}</i>", _("No source selected")));

    piece_size_scale_->set_adjustment(
        Gtk::Adjustment::create(
            TorrentCreator::MinPieceSizeExponent,
            TorrentCreator::MinPieceSizeExponent,
            TorrentCreator::MaxPieceSizeExponent,
            1.0,
            1.0));
    piece_size_scale_->set_round_digits(0);
    piece_size_scale_->set_visible(false);
    piece_size_scale_->signal_value_changed().connect([this] { onPieceSizeUpdated(); });

#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto const drop_controller = Gtk::DropTarget::create(GDK_TYPE_FILE_LIST, Gdk::DragAction::COPY);
    drop_controller->signal_drop().connect(sigc::mem_fun(*this, &Impl::on_drag_data_received), false);
    dialog_.add_controller(drop_controller);
#else
    dialog_.drag_dest_set(Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_COPY);
    dialog_.drag_dest_add_uri_targets();
    dialog_.signal_drag_data_received().connect(sigc::mem_fun(*this, &Impl::on_drag_data_received));
#endif
}

void MakeDialog::Impl::onPieceSizeUpdated()
{
    if (creator_) {
        auto const exponent = static_cast<int>(std::lround(piece_size_scale_->get_value()));
        if (exponent != creator_->piece_size_exponent()) {
            creator_->set_piece_size_exponent(exponent);
            updatePiecesLabel();
        }
    }
}
