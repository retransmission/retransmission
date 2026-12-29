// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "OptionsDialog.h"

#include "FileList.h"
#include "FreeSpaceLabel.h"
#include "GtkCompat.h"
#include "PathButton.h"
#include "Prefs.h"
#include "Utils.h"

#include <libtransmission-app/add-data.h>
#include <libtransmission-app/add-prompt.h>
#include <libtransmission-app/session.h>

#include <libtransmission/log.h>
#include <libtransmission/quark.h>
#include <libtransmission/types.h>

#include <gtkmm/checkbutton.h>
#include <gtkmm/combobox.h>
#include <gtkmm/filefilter.h>

#include <giomm/file.h>

#include <glibmm/error.h>
#include <glibmm/i18n.h>

#include <sigc++/functors/mem_fun.h>
#include <sigc++/trackable.h>

#if !GTKMM_CHECK_VERSION(4, 0, 0)
#include <sigc++/adaptors/hide.h>
#endif

#include <fmt/format.h>
#include <sigslot/signal.hpp>

#include <memory>
#include <string>
#include <tuple> // std::ignore
#include <utility>

namespace
{

auto constexpr* ShowOptionsDialogChoice = "show_options_dialog";

[[nodiscard]] bool is_widget_or_descendant(Gtk::Widget const* const widget, Gtk::Widget* const ancestor)
{
    return widget != nullptr && ancestor != nullptr && (widget == ancestor || widget->is_ancestor(*ancestor));
}

} // namespace

class OptionsDialog::Impl : public sigc::trackable
{
public:
    Impl(
        OptionsDialog& dialog,
        Glib::RefPtr<Gtk::Builder> const& builder,
        tr::app::Session& core,
        tr::app::AddData add,
        tr::app::AddOptions const& preset);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

private:
    void on_prompt_changed();
    void on_source_chosen();
    void on_source_edited();
    void on_focus_widget_changed();
    void update_accept();
    void downloadDirChanged();

    void addResponseCB(int response);

private:
    OptionsDialog& dialog_;
    tr::app::Session& core_;
    tr::app::AddPrompt prompt_;

    PathButton* source_chooser_ = nullptr;
    PathButton* destination_chooser_ = nullptr;
    FileList* file_list_ = nullptr;
    Gtk::CheckButton* run_check_ = nullptr;
    Gtk::CheckButton* trash_check_ = nullptr;
    Gtk::ComboBox* priority_combo_ = nullptr;
    FreeSpaceLabel* freespace_label_ = nullptr;
    bool source_edited_ = false;
    sigslot::scoped_connection recent_paths_tag_;
    sigslot::scoped_connection prompt_changed_tag_;
    sigslot::scoped_connection prompt_ended_tag_;
};

void OptionsDialog::Impl::addResponseCB(int const response)
{
    source_edited_ = false;

    if (response == TR_GTK_RESPONSE_TYPE(ACCEPT)) {
        auto options = tr::app::AddOptions{};
        options.download_dir = destination_chooser_->get_filename();
        options.paused = !run_check_->get_active();
        options.bandwidth_priority = static_cast<tr_priority_t>(gtr_combo_box_get_active_enum(*priority_combo_));

        if (!prompt_.accept(std::move(options), trash_check_->get_active())) {
            return;
        }
    } else {
        prompt_.end();
    }

    dialog_.close();
}

void OptionsDialog::Impl::on_prompt_changed()
{
    if (prompt_.should_clear_source_field()) {
        source_chooser_->set_filename({});
    }

    trash_check_->set_sensitive(prompt_.can_trash_source());
    update_accept();

    file_list_->set_sensitive(!std::empty(prompt_.files().files()));
}

void OptionsDialog::Impl::on_source_chosen()
{
    prompt_.set_source(source_chooser_->get_filename());
}

void OptionsDialog::Impl::on_source_edited()
{
    source_edited_ = true;
    prompt_.edit_source(source_chooser_->get_filename());
    update_accept();
}

void OptionsDialog::Impl::on_focus_widget_changed()
{
    if (!source_edited_) {
        return;
    }

    // Commit typed text when focus moves to another control in the dialog, not on Open/Cancel
    // (where mouse-down would resize or error before the click lands) or when the dialog unfocuses.
    auto const* const focus = dialog_.get_focus();
    if (focus == nullptr || is_widget_or_descendant(focus, source_chooser_) ||
        is_widget_or_descendant(focus, dialog_.get_widget_for_response(TR_GTK_RESPONSE_TYPE(ACCEPT))) ||
        is_widget_or_descendant(focus, dialog_.get_widget_for_response(TR_GTK_RESPONSE_TYPE(CANCEL)))) {
        return;
    }

    source_edited_ = false;
    prompt_.set_source(source_chooser_->get_filename());
}
void OptionsDialog::Impl::update_accept()
{
    dialog_.set_response_sensitive(TR_GTK_RESPONSE_TYPE(ACCEPT), prompt_.can_accept());
}

void OptionsDialog::Impl::downloadDirChanged()
{
    freespace_label_->set_dir(destination_chooser_->get_filename());
}

namespace
{

template<typename FileChooserT>
void addTorrentFilters(FileChooserT* chooser)
{
    auto filter = Gtk::FileFilter::create();
    filter->set_name(_("Torrent files"));
    filter->add_pattern("*.torrent");
    chooser->add_filter(filter);

    filter = Gtk::FileFilter::create();
    filter->set_name(_("All files"));
    filter->add_pattern("*");
    chooser->add_filter(filter);
}

} // namespace

OptionsDialog::OptionsDialog(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Window& parent,
    tr::app::Session& core,
    tr::app::AddData add,
    tr::app::AddOptions const& preset)
    : Gtk::Dialog(cast_item)
    , impl_(std::make_unique<Impl>(*this, builder, core, std::move(add), preset))
{
    set_transient_for(parent);
}

OptionsDialog::~OptionsDialog() = default;

std::unique_ptr<OptionsDialog> OptionsDialog::create(
    Gtk::Window& parent,
    tr::app::Session& core,
    tr::app::AddData add,
    tr::app::AddOptions const& preset)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("OptionsDialog.ui"));
    return std::unique_ptr<OptionsDialog>(
        gtr_get_widget_derived<OptionsDialog>(builder, "OptionsDialog", parent, core, std::move(add), preset));
}

OptionsDialog::Impl::Impl(
    OptionsDialog& dialog,
    Glib::RefPtr<Gtk::Builder> const& builder,
    tr::app::Session& core,
    tr::app::AddData add,
    tr::app::AddOptions const& preset)
    : dialog_(dialog)
    , core_(core)
    , prompt_{ core, std::move(add) }
    , source_chooser_(gtr_get_widget_derived<PathButton>(builder, "source_button"))
    , destination_chooser_(gtr_get_widget_derived<PathButton>(builder, "destination_button"))
    , file_list_(gtr_get_widget_derived<FileList>(builder, "files_view_scroll", "files_view", prompt_.files()))
    , run_check_(gtr_get_widget<Gtk::CheckButton>(builder, "start_check"))
    , trash_check_(gtr_get_widget<Gtk::CheckButton>(builder, "trash_check"))
    , priority_combo_(gtr_get_widget<Gtk::ComboBox>(builder, "priority_combo"))
    , freespace_label_(gtr_get_widget_derived<FreeSpaceLabel>(builder, "free_space_label", core_, preset.download_dir))
{
    dialog_.set_default_response(TR_GTK_RESPONSE_TYPE(ACCEPT));
    dialog.signal_response().connect(sigc::mem_fun(*this, &Impl::addResponseCB));
    prompt_changed_tag_ = prompt_.changed.connect_scoped([this] { on_prompt_changed(); });
    prompt_ended_tag_ = prompt_.ended.connect_scoped([this] { gtr_window_close_now(dialog_); });

    gtr_priority_combo_init(*priority_combo_);
    gtr_combo_box_set_active_enum(*priority_combo_, preset.bandwidth_priority.value_or(TR_PRI_NORMAL));

    auto const browse_source = prompt_.source_field() == tr::app::AddPrompt::SourceField::File;
    addTorrentFilters(source_chooser_);
    source_chooser_->set_browsable(browse_source);
    source_chooser_->set_activates_default(true);
    source_chooser_->set_filename(prompt_.source_text());
    // tracked: the field commits typed text as it unmaps, which may be after this is gone
    if (browse_source) {
        source_chooser_->signal_selection_changed().connect(sigc::mem_fun(*this, &Impl::on_source_chosen));
    } else {
        source_chooser_->signal_text_edited().connect(sigc::mem_fun(*this, &Impl::on_source_edited));
#if GTKMM_CHECK_VERSION(4, 0, 0)
        dialog_.property_focus_widget().signal_changed().connect(sigc::mem_fun(*this, &Impl::on_focus_widget_changed));
#else
        dialog_.signal_set_focus().connect(sigc::hide<0>(sigc::mem_fun(*this, &Impl::on_focus_widget_changed)), true);
#endif
    }

    destination_chooser_->set_recent_paths(core_.recent_download_paths());
    recent_paths_tag_ = core_.recent_download_paths_changed.connect_scoped(
        [this] { destination_chooser_->set_recent_paths(core_.recent_download_paths()); });
    destination_chooser_->set_session(core_);
    destination_chooser_->set_activates_default(true);
    destination_chooser_->set_filename(preset.download_dir);
    destination_chooser_->signal_selection_changed().connect(sigc::mem_fun(*this, &Impl::downloadDirChanged));

    run_check_->set_active(!preset.paused.value_or(false));
    trash_check_->set_active(prompt_.add().trash_source);

    on_prompt_changed();

    // a typed source is the user's to fill in or confirm
    if (browse_source) {
        dialog_.get_widget_for_response(TR_GTK_RESPONSE_TYPE(ACCEPT))->grab_focus();
    } else {
        std::ignore = source_chooser_->mnemonic_activate(false);
    }
}

void TorrentFileChooserDialog::onOpenDialogResponse(int const response)
{
    if (response == TR_GTK_RESPONSE_TYPE(ACCEPT)) {
        bool const do_prompt = get_choice(ShowOptionsDialogChoice) == "true";
        auto const prompt = do_prompt ? tr::app::Session::AddPrompt::Always : tr::app::Session::AddPrompt::Never;

        auto const files = IF_GTKMM4(get_files2, get_files)();
        if (files.empty()) {
            return;
        }

        tr::app::remember_open_dialog_dir(prefs_, files.front()->get_path());

        for (auto const& file : files) {
            core_.request_add_key(gtr_add_key(file), prompt);
        }
    }
}

std::unique_ptr<TorrentFileChooserDialog> TorrentFileChooserDialog::create(
    Gtk::Window& parent,
    tr::app::Session& core,
    tr::app::Prefs& prefs)
{
    return std::unique_ptr<TorrentFileChooserDialog>(new TorrentFileChooserDialog(parent, core, prefs));
}

TorrentFileChooserDialog::TorrentFileChooserDialog(Gtk::Window& parent, tr::app::Session& core, tr::app::Prefs& prefs)
    : Gtk::FileChooserNative(_("Open a Torrent"), parent, TR_GTK_FILE_CHOOSER_ACTION(OPEN), _("_Open"), _("_Cancel"))
    , core_(core)
    , prefs_(prefs)
{
    set_modal(true);

    set_select_multiple(true);
    addTorrentFilters(this);
    signal_response().connect(sigc::mem_fun(*this, &TorrentFileChooserDialog::onOpenDialogResponse));

    if (auto const folder = tr::app::open_dialog_dir(prefs_); !folder.empty()) {
        try {
            IF_GTKMM4(set_current_folder, set_current_folder_file)(Gio::File::create_for_path(folder));
        } catch (Glib::Error const& e) {
            tr_logAddDebug(fmt::format("Couldn't set open dialog folder '{}': {}", folder, TR_GLIB_EXCEPTION_WHAT(e)));
        }
    }

    add_choice(ShowOptionsDialogChoice, _("Show options dialog"));
    set_choice(ShowOptionsDialogChoice, prefs_.get<bool>(TR_KEY_show_options_window) ? "true" : "false");
}
