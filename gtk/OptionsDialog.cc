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
#include "Session.h"
#include "Utils.h"

#include <libtransmission-app/add-data.h>
#include <libtransmission-app/add-prompt.h>
#include <libtransmission-app/session.h>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>

#include <gtkmm/checkbutton.h>
#include <gtkmm/combobox.h>
#include <gtkmm/filefilter.h>

#include <giomm/file.h>

#include <glibmm/i18n.h>

#include <sigc++/trackable.h>

#include <sigslot/signal.hpp>

#include <memory>
#include <string>
#include <tuple> // std::ignore
#include <utility>

using namespace std::literals;

/****
*****
****/

namespace
{

auto const ShowOptionsDialogChoice = "show_options_dialog"sv; // TODO(C++20): Use ""s

} // namespace

/****
*****
****/

class OptionsDialog::Impl : public sigc::trackable
{
public:
    Impl(
        OptionsDialog& dialog,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::AddData add,
        tr::app::AddOptions const& preset);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

private:
    void on_prompt_changed();
    void update_accept();
    void downloadDirChanged();

    void addResponseCB(int response);

private:
    OptionsDialog& dialog_;
    Glib::RefPtr<Session> const core_;
    tr::app::AddPrompt prompt_;

    PathButton* source_chooser_ = nullptr;
    PathButton* destination_chooser_ = nullptr;
    FileList* file_list_ = nullptr;
    Gtk::CheckButton* run_check_ = nullptr;
    Gtk::CheckButton* trash_check_ = nullptr;
    Gtk::ComboBox* priority_combo_ = nullptr;
    FreeSpaceLabel* freespace_label_ = nullptr;
    sigslot::scoped_connection recent_paths_tag_;
    sigslot::scoped_connection prompt_changed_tag_;
    sigslot::scoped_connection prompt_ended_tag_;
};

void OptionsDialog::Impl::addResponseCB(int const response)
{
    if (response == TR_GTK_RESPONSE_TYPE(ACCEPT)) {
        auto options = tr::app::AddOptions{};
        options.download_dir = destination_chooser_->get_filename();
        options.paused = !run_check_->get_active();
        options.bandwidth_priority = static_cast<tr_priority_t>(gtr_combo_box_get_active_enum(*priority_combo_));
        options.set_file_choices(file_list_->preview_files());

        if (!prompt_.accept(std::move(options), trash_check_->get_active())) {
            return;
        }
    } else {
        prompt_.cancel();
    }

    dialog_.close();
}

void OptionsDialog::Impl::on_prompt_changed()
{
    // a dropped source
    if (prompt_.add().type == tr::app::AddData::Type::None) {
        source_chooser_->set_filename({});
    }

    trash_check_->set_sensitive(prompt_.can_trash_source());
    update_accept();

    auto files = prompt_.add().files();
    file_list_->set_sensitive(!std::empty(files));
    file_list_->set_preview(std::move(files));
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

/****
*****
****/

OptionsDialog::OptionsDialog(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Window& parent,
    Glib::RefPtr<Session> const& core,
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
    Glib::RefPtr<Session> const& core,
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
    Glib::RefPtr<Session> const& core,
    tr::app::AddData add,
    tr::app::AddOptions const& preset)
    : dialog_(dialog)
    , core_(core)
    , prompt_{ *core, std::move(add) }
    , source_chooser_(gtr_get_widget_derived<PathButton>(builder, "source_button"))
    , destination_chooser_(gtr_get_widget_derived<PathButton>(builder, "destination_button"))
    , file_list_(gtr_get_widget_derived<FileList>(builder, "files_view_scroll", "files_view", core_, nullptr))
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
    source_chooser_->signal_selection_changed().connect([this] { prompt_.set_source(source_chooser_->get_filename()); });
    source_chooser_->signal_text_edited().connect([this] {
        prompt_.edit_source(source_chooser_->get_filename());
        update_accept();
    });

    destination_chooser_->set_recent_paths(core_->recent_download_paths());
    recent_paths_tag_ = core_->recent_download_paths_changed.connect_scoped(
        [this] { destination_chooser_->set_recent_paths(core_->recent_download_paths()); });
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

/****
*****
****/

void TorrentFileChooserDialog::onOpenDialogResponse(int response, Glib::RefPtr<Session> const& core)
{
    if (response == TR_GTK_RESPONSE_TYPE(ACCEPT)) {
        bool const do_prompt = get_choice(std::string(ShowOptionsDialogChoice)) == "true";
        auto const prompt = do_prompt ? tr::app::Session::AddPrompt::Always : tr::app::Session::AddPrompt::Never;

        auto const files = IF_GTKMM4(get_files2, get_files)();
        g_assert(!files.empty());

        tr::app::remember_open_dialog_dir(prefs_, files.front()->get_path());

        for (auto const& file : files) {
            core->request_add(tr::app::AddData{ gtr_add_key(file) }, prompt);
        }
    }
}

std::unique_ptr<TorrentFileChooserDialog> TorrentFileChooserDialog::create(
    Gtk::Window& parent,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs& prefs)
{
    return std::unique_ptr<TorrentFileChooserDialog>(new TorrentFileChooserDialog(parent, core, prefs));
}

TorrentFileChooserDialog::TorrentFileChooserDialog(
    Gtk::Window& parent,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs& prefs)
    : Gtk::FileChooserNative(_("Open a Torrent"), parent, TR_GTK_FILE_CHOOSER_ACTION(OPEN), _("_Open"), _("_Cancel"))
    , prefs_(prefs)
{
    set_modal(true);

    set_select_multiple(true);
    addTorrentFilters(this);
    signal_response().connect([this, core](int response) { onOpenDialogResponse(response, core); });

    if (auto const folder = tr::app::open_dialog_dir(prefs_); !folder.empty()) {
        IF_GTKMM4(set_current_folder, set_current_folder_file)(Gio::File::create_for_path(folder));
    }

    add_choice(std::string(ShowOptionsDialogChoice), _("Show options dialog"));
    set_choice(std::string(ShowOptionsDialogChoice), prefs_.get<bool>(TR_KEY_show_options_window) ? "true" : "false");
}
