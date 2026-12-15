// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "RelocateDialog.h"

#include "GtkCompat.h"
#include "PathButton.h"
#include "Utils.h"

#include <libtransmission-app/session.h>

#include <gtkmm/checkbutton.h>

#include <sigslot/signal.hpp>

#include <memory>
#include <vector>

class RelocateDialog::Impl : public sigc::trackable
{
public:
    Impl(
        RelocateDialog& dialog,
        Glib::RefPtr<Gtk::Builder> const& builder,
        tr::app::Session& core,
        std::vector<tr_torrent_id_t> const& torrent_ids);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

private:
    void onResponse(int response);

    RelocateDialog& dialog_;
    tr::app::Session& core_;
    std::vector<tr_torrent_id_t> const torrent_ids_;

    PathButton* chooser_ = nullptr;
    Gtk::CheckButton* move_tb_ = nullptr;

    sigslot::scoped_connection stopped_tag_;
    sigslot::scoped_connection renumbered_tag_;
};

void RelocateDialog::Impl::onResponse(int const response)
{
    if (response == TR_GTK_RESPONSE_TYPE(APPLY)) {
        core_.set_torrent_location(torrent_ids_, chooser_->get_filename(), move_tb_->get_active());
    }

    dialog_.close();
}

RelocateDialog::RelocateDialog(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Window& parent,
    tr::app::Session& core,
    std::vector<int> const& torrent_ids)
    : Gtk::Dialog(cast_item)
    , impl_(std::make_unique<Impl>(*this, builder, core, torrent_ids))
{
    set_transient_for(parent);
}

RelocateDialog::~RelocateDialog() = default;

std::unique_ptr<RelocateDialog> RelocateDialog::create(
    Gtk::Window& parent,
    tr::app::Session& core,
    std::vector<tr_torrent_id_t> const& torrent_ids)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("RelocateDialog.ui"));
    return std::unique_ptr<RelocateDialog>(
        gtr_get_widget_derived<RelocateDialog>(builder, "RelocateDialog", parent, core, torrent_ids));
}

RelocateDialog::Impl::Impl(
    RelocateDialog& dialog,
    Glib::RefPtr<Gtk::Builder> const& builder,
    tr::app::Session& core,
    std::vector<tr_torrent_id_t> const& torrent_ids)
    : dialog_(dialog)
    , core_(core)
    , torrent_ids_(torrent_ids)
    , chooser_(gtr_get_widget_derived<PathButton>(builder, "new_location_button"))
    , move_tb_(gtr_get_widget<Gtk::CheckButton>(builder, "move_data_radio"))
{
    dialog_.set_default_response(TR_GTK_RESPONSE_TYPE(CANCEL));
    dialog_.signal_response().connect(sigc::mem_fun(*this, &Impl::onResponse));
    // the ids name torrents in this session's current numbering only
    auto const close = [this] {
        gtr_window_close_now(dialog_);
    };
    stopped_tag_ = core_.stopped.connect_scoped(close);
    renumbered_tag_ = core_.renumbered.connect_scoped(close);

    auto const choices = core_.location_choices(torrent_ids_);
    chooser_->set_recent_paths(choices.recent_paths);
    chooser_->set_session(core_);
    chooser_->set_filename(choices.location);
    (choices.move ? move_tb_ : gtr_get_widget<Gtk::CheckButton>(builder, "find_data_radio"))->set_active(true);
}
