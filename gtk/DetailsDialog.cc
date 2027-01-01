// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "DetailsDialog.h"

#include "Actions.h"
#include "FileList.h"
#include "GtkCompat.h"
#include "HigWorkarea.h"
#include "Prefs.h"
#include "Timer.h"
#include "Torrent.h"
#include "TorrentListModel.h"
#include "Utils.h"

#include <libtransmission-app/keyed-rows.h>
#include <libtransmission-app/option-field.h>
#include <libtransmission-app/option-ranges.h>
#include <libtransmission-app/peer-list.h>
#include <libtransmission-app/rpc-client.h> // RequestError
#include <libtransmission-app/session.h>
#include <libtransmission-app/torrent-details.h>
#include <libtransmission-app/torrent-info.h>
#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/torrent.h>
#include <libtransmission-app/tracker-edits.h>
#include <libtransmission-app/tracker-status.h>

#include <libtransmission/announce-list.h>
#include <libtransmission/quark.h>
#include <libtransmission/types.h>
#include <libtransmission/values.h>

#include <gdkmm/pixbuf.h>
#include <gtkmm/adjustment.h>
#include <gtkmm/button.h>
#include <gtkmm/cellrendererpixbuf.h>
#include <gtkmm/cellrendererprogress.h>
#include <gtkmm/cellrenderertext.h>
#include <gtkmm/checkbutton.h>
#include <gtkmm/combobox.h>
#include <gtkmm/entry.h>
#include <gtkmm/label.h>
#include <gtkmm/liststore.h>
#include <gtkmm/notebook.h>
#include <gtkmm/scrolledwindow.h>
#include <gtkmm/spinbutton.h>
#include <gtkmm/textbuffer.h>
#include <gtkmm/textview.h>
#include <gtkmm/tooltip.h>
#include <gtkmm/treemodel.h>
#include <gtkmm/treerowreference.h>
#include <gtkmm/treeview.h>

#include <glibmm/datetime.h>
#include <glibmm/i18n.h>
#include <glibmm/markup.h>
#include <glibmm/quark.h>
#include <glibmm/ustring.h>
#include <glibmm/value.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/accessible.h>
#else
#include <atkmm/object.h>
#endif

#include <sigc++/trackable.h>

#include <fmt/format.h>
#include <sigslot/signal.hpp>

#include <algorithm> // std::clamp()
#include <array>
#include <compare>
#include <cstddef>
#include <cstdlib> // abort()
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits> // std::is_floating_point_v
#include <utility> // std::pair
#include <variant>

using namespace std::literals;

using namespace tr::Values;

namespace
{

void set_accessible_description(Gtk::Widget& widget, Glib::ustring const& description)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    if (description.empty()) {
        widget.reset_property(Gtk::Accessible::Property::DESCRIPTION);
    } else {
        auto value = Glib::Value<Glib::ustring>{};
        value.init(Glib::Value<Glib::ustring>::value_type());
        value.set(description);
        widget.update_property(Gtk::Accessible::Property::DESCRIPTION, value);
    }
#else
    if (auto const accessible = widget.get_accessible()) {
        accessible->set_description(description);
    }
#endif
}

// blank while the torrents differ, with an accessible description that says so
// GTK commits each change: every arrow step, and typed text on Enter or focus-out
template<typename T>
class OptionSpin
{
public:
    OptionSpin(Gtk::SpinButton& spin, tr::app::OptionRange const& range, tr::app::TorrentDetails& details, tr_quark const key)
        : spin_{ spin }
        , details_{ details }
        , key_{ key }
        , input_tag_{ gtr_spin_on_input(spin, [this](Glib::ustring const& text) { return on_input(text); }) }
    {
        spin_.set_adjustment(Gtk::Adjustment::create(range.min, range.min, range.max, range.step));
        spin_.set_digits(static_cast<guint>(range.decimals));

        output_tag_ = spin_.signal_output().connect([this] { return on_output(); }, false);
        value_changed_tag_ = spin_.signal_value_changed().connect([this] { on_value_changed(); });
    }

    OptionSpin(OptionSpin&&) = delete;
    OptionSpin(OptionSpin const&) = delete;
    OptionSpin& operator=(OptionSpin&&) = delete;
    OptionSpin& operator=(OptionSpin const&) = delete;

    // The spin outlives this: a dialog destroys its Impl before its widgets,
    // and a spin that loses focus meanwhile still runs `input`.
    ~OptionSpin()
    {
        output_tag_.disconnect();
        input_tag_.disconnect();
        value_changed_tag_.disconnect();
    }

    [[nodiscard]] constexpr Gtk::SpinButton& widget() const noexcept
    {
        return spin_;
    }

    // Shows `number`, unless the spin already shows it: a refresh leaves the user's typing alone.
    void show(tr::app::OptionNumber<T> const& number)
    {
        if (field_.show({ .value = held(number.value), .mixed = number.mixed })) {
            redraw();
        }
    }

    // Shows the field's number again, dropping any text typed into the spin.
    void drop_typing()
    {
        redraw();
    }

private:
    // `value` as the spin holds it: in range, and rounded to the digits it shows.
    // The field holds the same, so focus passing through the spin sends nothing.
    [[nodiscard]] T held(double const value) const
    {
        auto const adjustment = spin_.get_adjustment();
        auto const in_range = std::clamp(value, adjustment->get_lower(), adjustment->get_upper());
        return static_cast<T>(gtr_spin_round(spin_, in_range));
    }

    void redraw()
    {
        value_changed_tag_.block();
        spin_.set_value(field_.value()); // emits `output` even for an unchanged value, so a blank redraws
        value_changed_tag_.unblock();
        describe();
    }

    [[nodiscard]] bool on_output()
    {
        if (!field_.mixed()) {
            return false; // GTK formats the value
        }

        spin_.set_text({});
        return true;
    }

    // Text that isn't a number, a blank spin's empty text included, is no edit.
    [[nodiscard]] std::optional<double> on_input(Glib::ustring const& text)
    {
        auto const typed = gtr_spin_parse_number(text);

        // Typed into a blank spin. Commit here: when the number is the first torrent's,
        // the spin's value doesn't change, so `value_changed` never fires.
        if (typed && field_.mixed()) {
            return commit(*typed);
        }

        return typed;
    }

    void on_value_changed()
    {
        // Shows what was committed: `output` may have run while the spin was blank.
        spin_.set_value(commit(spin_.get_value()));
    }

    // sends `edit` as the spin holds it, if that changes the torrents' number; returns the held value
    [[nodiscard]] T commit(double const edit)
    {
        auto const value = held(edit);
        if (auto const sent = field_.commit(value)) {
            details_.set_torrents(key_, *sent);
            describe(); // only an edit that is sent changes whether the torrents differ
        }
        return value;
    }

    void describe()
    {
        set_accessible_description(spin_, field_.mixed() ? _("Mixed") : "");
    }

    Gtk::SpinButton& spin_;
    tr::app::TorrentDetails& details_;
    tr_quark const key_;
    tr::app::OptionField<T> field_;
    sigc::connection output_tag_;
    sigc::connection input_tag_;
    sigc::connection value_changed_tag_;
};

} // namespace

class DetailsDialog::Impl : public sigc::trackable
{
public:
    Impl(
        DetailsDialog& dialog,
        Glib::RefPtr<Gtk::Builder> const& builder,
        tr::app::Session& core,
        TorrentListModel& model,
        tr::app::Prefs& prefs);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;

    // The dialog destroys this before its widgets, which may switch pages then.
    ~Impl()
    {
        page_switch_tag_.disconnect();
    }

    void set_torrents(std::vector<tr_torrent_id_t> torrent_ids);

    // redraws `parts`; with no torrent shown, they show none
    void refresh(tr::app::DetailsParts const& parts = tr::app::AllDetailsParts);

private:
    // redraws everything for torrents other than the ones shown until now
    void reset();

    void info_page_init(Glib::RefPtr<Gtk::Builder> const& builder);
    void peer_page_init(Glib::RefPtr<Gtk::Builder> const& builder);
    void tracker_page_init(Glib::RefPtr<Gtk::Builder> const& builder);
    void options_page_init(Glib::RefPtr<Gtk::Builder> const& builder);

    void on_details_window_size_allocated();

    bool onPeerViewQueryTooltip(int x, int y, bool keyboard_tip, Glib::RefPtr<Gtk::Tooltip> const& tooltip);
    void onMorePeerInfoToggled();
    void onNotConnectedPeersToggled();

    [[nodiscard]] Gtk::TreeModel::iterator tracker_iter(size_t row) const;
    void show_tracker_row(Gtk::TreeModel::iterator const& iter, size_t row);
    void refresh_tracker_buttons();

    void on_tracker_list_add_button_clicked();
    void on_edit_trackers();
    void on_tracker_list_remove_button_clicked();
    void on_trackers_removed(std::optional<tr::app::RequestError> const& error);
    void onScrapeToggled();
    void onBackupToggled();

    void refreshTitle(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshInfo(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshLabels();
    void commitLabels();
    void refreshPeers(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshTracker(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshFiles(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshOptions(std::vector<tr::app::Torrent const*> const& torrents);
    void drop_spin_typing();

    void refreshPeerList(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshWebseedList(std::vector<tr::app::Torrent const*> const& torrents);

    [[nodiscard]] std::vector<size_t> selected_tracker_rows() const;

private:
    DetailsDialog& dialog_;
    tr::app::Session& core_;
    TorrentListModel& model_;
    tr::app::Prefs& prefs_;

    GlibTimerMaker timer_maker_;
    tr::app::TorrentDetails details_{ core_, timer_maker_ };

    Gtk::CheckButton* honor_limits_check_ = nullptr;
    Gtk::CheckButton* up_limited_check_ = nullptr;
    OptionSpin<int> up_limit_spin_;
    Gtk::CheckButton* down_limited_check_ = nullptr;
    OptionSpin<int> down_limit_spin_;
    Gtk::ComboBox* bandwidth_combo_ = nullptr;

    Gtk::ComboBox* ratio_combo_ = nullptr;
    OptionSpin<double> ratio_spin_;
    Gtk::ComboBox* idle_combo_ = nullptr;
    OptionSpin<int> idle_spin_;
    OptionSpin<int> max_peers_spin_;

    sigc::connection honor_limits_check_tag_;
    sigc::connection up_limited_check_tag_;
    sigc::connection down_limited_check_tag_;
    sigc::connection bandwidth_combo_tag_;
    sigc::connection ratio_combo_tag_;
    sigc::connection idle_combo_tag_;

    Gtk::Label* added_lb_ = nullptr;
    Gtk::Label* size_lb_ = nullptr;
    Gtk::Label* state_lb_ = nullptr;
    Gtk::Label* have_lb_ = nullptr;
    Gtk::Label* dl_lb_ = nullptr;
    Gtk::Label* ul_lb_ = nullptr;
    Gtk::Label* error_lb_ = nullptr;
    Gtk::Label* date_started_lb_ = nullptr;
    Gtk::Label* eta_lb_ = nullptr;
    Gtk::Label* last_activity_lb_ = nullptr;

    Gtk::Label* hash_lb_ = nullptr;
    Gtk::Label* privacy_lb_ = nullptr;
    Gtk::Label* origin_lb_ = nullptr;
    Gtk::Label* destination_lb_ = nullptr;
    Glib::RefPtr<Gtk::TextBuffer> comment_buffer_;
    Gtk::Entry* labels_entry_ = nullptr;

    // a peer's row, and the item that its sort and tooltip read
    struct PeerRow {
        Gtk::TreeRowReference ref;
        std::unique_ptr<tr::app::PeerListItem> item;
    };

    tr::app::KeyedRows<tr::app::PeerKey, PeerRow> peer_rows_;
    tr::app::KeyedRows<std::pair<tr_torrent_id_t, std::string>, Gtk::TreeRowReference> webseed_rows_;
    Glib::RefPtr<Gtk::ListStore> peer_store_;
    Glib::RefPtr<Gtk::ListStore> webseed_store_;
    Gtk::ScrolledWindow* webseed_view_ = nullptr;
    Gtk::TreeView* peer_view_ = nullptr;
    Gtk::CheckButton* more_peer_details_check_ = nullptr;
    Gtk::CheckButton* not_connected_peers_check_ = nullptr;

    Glib::RefPtr<Gtk::ListStore> tracker_store_; // follows `trackers_.rows()`
    Gtk::Button* add_tracker_button_ = nullptr;
    Gtk::Button* edit_trackers_button_ = nullptr;
    Gtk::Button* remove_tracker_button_ = nullptr;
    Gtk::TreeView* tracker_view_ = nullptr;
    Gtk::CheckButton* scrape_check_ = nullptr;
    Gtk::CheckButton* all_check_ = nullptr;
    tr::app::TrackerRows trackers_{ core_, details_, prefs_ };
    bool name_tracker_rows_ = false; // with several torrents, each row names its own
    std::array<sigslot::scoped_connection, 4U> tracker_tags_;

    FileList* file_list_ = nullptr;
    Gtk::Label* file_label_ = nullptr;

    Gtk::Widget* options_page_ = nullptr;

    sigslot::scoped_connection details_changed_tag_;
    sigslot::scoped_connection details_ids_tag_;
    sigc::connection page_switch_tag_;

    static guint last_page;
};

guint DetailsDialog::Impl::last_page = 0;

namespace
{

void set_check(Gtk::CheckButton* const check, sigc::connection& tag, std::optional<bool> const value)
{
    tag.block();
    check->set_inconsistent(!value);
    check->set_active(value.value_or(false));
    tag.unblock();
}

void set_combo_enum(Gtk::ComboBox* const combobox, sigc::connection& tag, std::optional<int> const value)
{
    tag.block();
    if (value) {
        gtr_combo_box_set_active_enum(*combobox, *value);
    } else {
        combobox->set_active(-1);
    }
    tag.unblock();
}

} // namespace

void DetailsDialog::Impl::drop_spin_typing()
{
    up_limit_spin_.drop_typing();
    down_limit_spin_.drop_typing();
    ratio_spin_.drop_typing();
    idle_spin_.drop_typing();
    max_peers_spin_.drop_typing();
}

void DetailsDialog::Impl::refreshOptions(std::vector<tr::app::Torrent const*> const& torrents)
{
    // Nothing to edit while no torrent is shown, e.g. while nothing is selected or after the session stops.
    // Each spin first drops text typed for the torrents shown before: disabling the page takes focus
    // from the spin, which would then read that text and keep showing it, though no torrent gets it.
    if (std::empty(torrents)) {
        if (options_page_->get_sensitive()) {
            drop_spin_typing();
            options_page_->set_sensitive(false);
        }
        return;
    }
    options_page_->set_sensitive(true);

    auto const opts = details_.options();
    if (!opts) {
        return;
    }

    // When the torrents differ, a check shows the mixed state, a combo shows no choice,
    // and a spin shows blank; an edit applies to them all.
    set_check(honor_limits_check_, honor_limits_check_tag_, opts->honors_session_limits);

    auto const set_limit_check =
        [](Gtk::CheckButton* const check, sigc::connection& tag, std::optional<bool> const value, auto& spin) {
            if (!value.value_or(false) && spin.widget().get_sensitive()) {
                spin.drop_typing();
            }
            set_check(check, tag, value);
        };

    set_limit_check(down_limited_check_, down_limited_check_tag_, opts->download_limited, down_limit_spin_);
    down_limit_spin_.show(opts->download_limit);

    set_limit_check(up_limited_check_, up_limited_check_tag_, opts->upload_limited, up_limit_spin_);
    up_limit_spin_.show(opts->upload_limit);

    set_combo_enum(bandwidth_combo_, bandwidth_combo_tag_, opts->bandwidth_priority);

    auto const show_spin = [](auto& spin, auto const& number, bool const visible) {
        if (!visible && spin.widget().get_visible()) {
            spin.drop_typing();
        }
        spin.show(number);
        gtr_widget_set_visible(spin.widget(), visible);
    };

    set_combo_enum(ratio_combo_, ratio_combo_tag_, opts->seed_ratio_mode);
    show_spin(ratio_spin_, opts->seed_ratio_limit, opts->seed_ratio_mode == TR_RATIOLIMIT_SINGLE);

    set_combo_enum(idle_combo_, idle_combo_tag_, opts->seed_idle_mode);
    show_spin(idle_spin_, opts->seed_idle_limit, opts->seed_idle_mode == TR_IDLELIMIT_SINGLE);

    max_peers_spin_.show(opts->peer_limit);
}

void DetailsDialog::Impl::options_page_init(Glib::RefPtr<Gtk::Builder> const& /*builder*/)
{
    auto const speed_units_kbyps_str = Speed::units().display_name(Speed::Units::KByps);

    // a click on a mixed check sets it for every torrent
    auto const bind_check = [this](Gtk::CheckButton* const check, tr_quark const key) {
        return check->signal_toggled().connect([this, check, key] {
            check->set_inconsistent(false);
            details_.set_torrents(key, check->get_active());
        });
    };

    honor_limits_check_tag_ = bind_check(honor_limits_check_, TR_KEY_honors_session_limits);

    down_limited_check_->set_label(
        fmt::format(fmt::runtime(down_limited_check_->get_label().raw()), fmt::arg("speed_units", speed_units_kbyps_str)));
    down_limited_check_tag_ = bind_check(down_limited_check_, TR_KEY_download_limited);

    up_limited_check_->set_label(
        fmt::format(fmt::runtime(up_limited_check_->get_label().raw()), fmt::arg("speed_units", speed_units_kbyps_str)));
    up_limited_check_tag_ = bind_check(up_limited_check_, TR_KEY_upload_limited);

    gtr_priority_combo_init(*bandwidth_combo_);
    bandwidth_combo_tag_ = bandwidth_combo_->signal_changed().connect(
        [this] { details_.set_torrents(TR_KEY_bandwidth_priority, gtr_combo_box_get_active_enum(*bandwidth_combo_)); });

    gtr_combo_box_set_enum(
        *ratio_combo_,
        {
            { _("Use global settings"), TR_RATIOLIMIT_GLOBAL },
            { _("Seed regardless of ratio"), TR_RATIOLIMIT_UNLIMITED },
            { _("Stop seeding at ratio:"), TR_RATIOLIMIT_SINGLE },
        });
    ratio_combo_tag_ = ratio_combo_->signal_changed().connect([this] {
        auto const mode = gtr_combo_box_get_active_enum(*ratio_combo_);
        details_.set_torrents(TR_KEY_seed_ratio_mode, mode);
        gtr_widget_set_visible(ratio_spin_.widget(), mode == TR_RATIOLIMIT_SINGLE);
    });
    ratio_spin_.widget().set_width_chars(7);

    gtr_combo_box_set_enum(
        *idle_combo_,
        {
            { _("Use global settings"), TR_IDLELIMIT_GLOBAL },
            { _("Seed regardless of activity"), TR_IDLELIMIT_UNLIMITED },
            { _("Stop seeding if idle for N minutes:"), TR_IDLELIMIT_SINGLE },
        });
    idle_combo_tag_ = idle_combo_->signal_changed().connect([this] {
        auto const mode = gtr_combo_box_get_active_enum(*idle_combo_);
        details_.set_torrents(TR_KEY_seed_idle_mode, mode);
        gtr_widget_set_visible(idle_spin_.widget(), mode == TR_IDLELIMIT_SINGLE);
    });
}

namespace
{

// setting the same text would still deselect the user's selection
void gtr_text_buffer_set_text(Glib::RefPtr<Gtk::TextBuffer> const& b, Glib::ustring const& str)
{
    if (b->get_text() != str) {
        b->set_text(str);
    }
}

[[nodiscard]] std::optional<Glib::ustring> format_local_time(time_t const t, char const* const format)
{
    if (t > 0) {
        if (auto const dt = Glib::DateTime::create_now_local(t); dt.gobj() != nullptr) {
            if (auto formatted = dt.format(format); !formatted.empty()) {
                return formatted;
            }
        }
    }

    return {};
}

[[nodiscard]] Glib::ustring errorString(tr::app::TorrentInfo::Error const& error)
{
    return error.status ? ::Torrent::get_status_text(*error.status) : Glib::ustring{ _("No errors") };
}

[[nodiscard]] Glib::ustring haveString(tr::app::TorrentInfo::Have const& have)
{
    using Phrase = tr::app::TorrentInfo::Have::Phrase;

    auto const current_size = tr_strlsize(have.have);
    auto const percent_done = have.done.to_string();
    auto const percent_available = have.available.to_string();

    switch (have.phrase) {
    case Phrase::Done:
        return fmt::format(
            fmt::runtime(_("{current_size} ({percent_done}%)")),
            fmt::arg("current_size", current_size),
            fmt::arg("percent_done", percent_done));

    case Phrase::Partial:
        return fmt::format(
            // xgettext:no-c-format
            fmt::runtime(_("{current_size} ({percent_done}% of {percent_available}% available)")),
            fmt::arg("current_size", current_size),
            fmt::arg("percent_done", percent_done),
            fmt::arg("percent_available", percent_available));

    case Phrase::Unverified:
        return fmt::format(
            // xgettext:no-c-format
            fmt::runtime(_("{current_size} ({percent_done}% of {percent_available}% available; {unverified_size} unverified)")),
            fmt::arg("current_size", current_size),
            fmt::arg("percent_done", percent_done),
            fmt::arg("percent_available", percent_available),
            fmt::arg("unverified_size", tr_strlsize(have.unverified)));
    }

    return {};
}

[[nodiscard]] Glib::ustring sizeString(tr::app::TorrentInfo::Size const& size)
{
    auto str = tr_strlsize(size.total);
    if (size.total.is_zero()) {
        return str;
    }

    if (size.file_count > 0U) {
        str = fmt::format(
            fmt::runtime(ngettext(
                "{total_size} in {file_count:L} file",
                "{total_size} in {file_count:L} files",
                gtr_plural_count(size.file_count))),
            fmt::arg("total_size", str),
            fmt::arg("file_count", size.file_count));
    }

    if (size.piece_count == 0U) {
        return str;
    }

    str += ' ';

    if (size.piece_size) {
        str += fmt::format(
            fmt::runtime(ngettext(
                "({piece_count:L} BitTorrent piece @ {piece_size})",
                "({piece_count:L} BitTorrent pieces @ {piece_size})",
                gtr_plural_count(size.piece_count))),
            fmt::arg("piece_count", size.piece_count),
            fmt::arg("piece_size", Memory{ *size.piece_size, Memory::Units::Bytes }.to_string()));
    } else {
        str += fmt::format(
            fmt::runtime(ngettext(
                "({piece_count:L} BitTorrent piece)",
                "({piece_count:L} BitTorrent pieces)",
                gtr_plural_count(size.piece_count))),
            fmt::arg("piece_count", size.piece_count));
    }

    return str;
}

[[nodiscard]] Glib::ustring originString(tr::app::TorrentInfo::Origin const& origin)
{
    auto const has_creator = !std::empty(origin.creator);
    auto const date = format_local_time(origin.date, "%x");

    if (has_creator && date) {
        return fmt::format(
            fmt::runtime(_("Created by {creator} on {date}")),
            fmt::arg("creator", origin.creator),
            fmt::arg("date", *date));
    }

    if (has_creator) {
        return fmt::format(fmt::runtime(_("Created by {creator}")), fmt::arg("creator", origin.creator));
    }

    if (date) {
        return fmt::format(fmt::runtime(_("Created on {date}")), fmt::arg("date", *date));
    }

    return _("N/A");
}

[[nodiscard]] Glib::ustring lastActivityString(tr::app::TorrentInfo::LastActivity const& last_activity)
{
    using Phrase = tr::app::TorrentInfo::LastActivity::Phrase;

    switch (last_activity.phrase) {
    case Phrase::Never:
        return _("Never");

    case Phrase::Now:
        return _("Active now");

    case Phrase::Ago:
        return tr_format_time_ago(last_activity.seconds);
    }

    return {};
}

} // namespace

void DetailsDialog::Impl::refreshInfo(std::vector<tr::app::Torrent const*> const& torrents)
{
    using tr::app::TorrentInfo;

    auto const info = tr::app::torrent_info(torrents, time(nullptr));
    if (!info) {
        Glib::ustring const none = _("None");
        for (
            auto* const label : { privacy_lb_,
                                  added_lb_,
                                  origin_lb_,
                                  destination_lb_,
                                  state_lb_,
                                  date_started_lb_,
                                  eta_lb_,
                                  size_lb_,
                                  have_lb_,
                                  dl_lb_,
                                  ul_lb_,
                                  hash_lb_,
                                  error_lb_,
                                  last_activity_lb_ }) {
            gtr_label_set_text(*label, none);
        }

        gtr_text_buffer_set_text(comment_buffer_, none);
        return;
    }

    Glib::ustring const mixed = _("Mixed");
    Glib::ustring const unknown = _("Unknown");

    if (!info->is_private) {
        gtr_label_set_text(*privacy_lb_, mixed);
    } else {
        gtr_label_set_text(
            *privacy_lb_,
            *info->is_private ? _("Private to this tracker -- DHT and PEX disabled") : _("Public torrent"));
    }

    gtr_label_set_text(*added_lb_, info->added ? format_local_time(*info->added, "%c").value_or(_("N/A")) : mixed);
    gtr_label_set_text(*origin_lb_, info->origin ? originString(*info->origin) : mixed);
    gtr_text_buffer_set_text(comment_buffer_, info->comment ? Glib::ustring{ std::string{ *info->comment } } : mixed);
    gtr_label_set_text(*destination_lb_, info->location ? Glib::ustring{ std::string{ *info->location } } : mixed);

    auto const state_string = info->state ? ::Torrent::get_status_text(*info->state) : mixed;
    gtr_label_set_text(*state_lb_, state_string);

    if (auto const& running = info->running_time; !running) {
        gtr_label_set_text(*date_started_lb_, mixed);
    } else if (running->phrase == TorrentInfo::RunningTime::Phrase::State) {
        gtr_label_set_text(*date_started_lb_, state_string);
    } else {
        gtr_label_set_text(*date_started_lb_, tr_format_time(running->seconds));
    }

    if (auto const& eta = info->eta; !eta) {
        gtr_label_set_text(*eta_lb_, mixed);
    } else {
        gtr_label_set_text(*eta_lb_, *eta ? Glib::ustring{ tr_format_time_left(**eta) } : unknown);
    }

    gtr_label_set_text(*size_lb_, info->size ? sizeString(*info->size) : unknown);
    gtr_label_set_text(*have_lb_, info->have ? haveString(*info->have) : unknown);

    if (info->discarded.is_zero()) {
        gtr_label_set_text(*dl_lb_, tr_strlsize(info->downloaded));
    } else {
        gtr_label_set_text(
            *dl_lb_,
            fmt::format(
                fmt::runtime(_("{downloaded_size} (+{discarded_size} discarded after failed checksum)")),
                fmt::arg("downloaded_size", tr_strlsize(info->downloaded)),
                fmt::arg("discarded_size", tr_strlsize(info->discarded))));
    }

    gtr_label_set_text(
        *ul_lb_,
        fmt::format(
            fmt::runtime(_("{uploaded_size} (Ratio: {ratio})")),
            fmt::arg("uploaded_size", tr_strlsize(info->uploaded)),
            fmt::arg("ratio", info->ratio.to_string())));

    gtr_label_set_text(*hash_lb_, info->hash ? Glib::ustring{ std::string{ info->hash->sv() } } : mixed);
    gtr_label_set_text(*error_lb_, info->error ? errorString(*info->error) : mixed);
    gtr_label_set_text(*last_activity_lb_, lastActivityString(info->last_activity));
}

void DetailsDialog::Impl::refreshLabels()
{
    if (!details_.show_labels(labels_entry_->get_text().raw())) {
        return;
    }

    auto const& field = details_.labels_field();
    auto const mixed = field.mixed();
    labels_entry_->set_text(field.text());
    labels_entry_->set_placeholder_text(mixed ? _("Mixed") : _("None"));
    set_accessible_description(*labels_entry_, mixed ? _("Mixed") : "");
    labels_entry_->set_editable(field.editable());
    labels_entry_->set_sensitive(!mixed);
}

void DetailsDialog::Impl::commitLabels()
{
    details_.set_labels(labels_entry_->get_text().raw());
    refreshLabels(); // the typed text may have held back a redraw
}

void DetailsDialog::Impl::info_page_init(Glib::RefPtr<Gtk::Builder> const& builder)
{
    comment_buffer_ = Gtk::TextBuffer::create();
    auto* tw = gtr_get_widget<Gtk::TextView>(builder, "comment_value_view");
    tw->set_buffer(comment_buffer_);

    labels_entry_ = gtr_get_widget<Gtk::Entry>(builder, "labels_entry");
    labels_entry_->signal_activate().connect(sigc::mem_fun(*this, &Impl::commitLabels));
    gtr_widget_on_focus_leave(*labels_entry_, sigc::mem_fun(*this, &Impl::commitLabels));
    refreshLabels();
}

namespace
{

using tr::app::PeerColumn;
using tr::app::PeerFlag;
using tr::app::PeerState;
using tr::app::PeerStatusLine;

class WebseedModelColumns : public Gtk::TreeModelColumnRecord
{
public:
    WebseedModelColumns() noexcept
    {
        add(url);
        add(download_rate_speed);
        add(download_rate_string);
    }

    Gtk::TreeModelColumn<Glib::ustring> url;
    Gtk::TreeModelColumn<Speed> download_rate_speed;
    Gtk::TreeModelColumn<Glib::ustring> download_rate_string;
};

WebseedModelColumns const webseed_cols;

class PeerModelColumns : public Gtk::TreeModelColumnRecord
{
public:
    PeerModelColumns() noexcept
    {
        add(item);
        add(address);
        add(download_rate_string);
        add(upload_rate_string);
        add(client);
        add(progress_string);
        add(upload_request_count_string);
        add(download_request_count_string);
        add(encryption_stock_id);
        add(flags);
        add(is_connected);
        add(state);
        add(source);
        add(fails);
    }

    // what the sort and the tooltip read; null only while a new row is being filled
    Gtk::TreeModelColumn<tr::app::PeerListItem const*> item;
    Gtk::TreeModelColumn<Glib::ustring> address;
    Gtk::TreeModelColumn<Glib::ustring> download_rate_string;
    Gtk::TreeModelColumn<Glib::ustring> upload_rate_string;
    Gtk::TreeModelColumn<Glib::ustring> client;
    Gtk::TreeModelColumn<Glib::ustring> progress_string;
    Gtk::TreeModelColumn<Glib::ustring> upload_request_count_string;
    Gtk::TreeModelColumn<Glib::ustring> download_request_count_string;
    Gtk::TreeModelColumn<Glib::ustring> encryption_stock_id;
    Gtk::TreeModelColumn<Glib::ustring> flags;
    Gtk::TreeModelColumn<bool> is_connected;
    Gtk::TreeModelColumn<Glib::ustring> state;
    Gtk::TreeModelColumn<Glib::ustring> source;
    Gtk::TreeModelColumn<Glib::ustring> fails;
};

PeerModelColumns const peer_cols;

[[nodiscard]] constexpr int col(PeerColumn const column) noexcept
{
    return static_cast<int>(column);
}

using SortIter = IF_GTKMM4(Gtk::TreeModel::const_iterator, Gtk::TreeModel::iterator);

[[nodiscard]] constexpr int to_sort_result(std::weak_ordering const val) noexcept
{
    if (val < 0) {
        return -1;
    }
    return val > 0 ? 1 : 0;
}

[[nodiscard]] char const* peer_state_name(PeerState const state)
{
    switch (state) {
    case PeerState::Connected:
        return _("Connected");
    case PeerState::Connecting:
        return _("Connecting");
    case PeerState::Waiting:
        return _("Waiting");
    case PeerState::Backoff:
        return _("Backoff");
    case PeerState::Idle:
        return _("Idle");
    case PeerState::Banned:
        return _("Banned");
    case PeerState::Blocked:
        return _("Blocked");
    }

    return "";
}

// who told the session about a peer, or "" if unknown
[[nodiscard]] char const* peer_source_name(std::string_view const from)
{
    switch (tr::app::peer_source(from).value_or(TR_PEER_FROM_N_TYPES)) {
    case TR_PEER_FROM_INCOMING:
        return _("Incoming");
    case TR_PEER_FROM_LPD:
        return _("Local network");
    case TR_PEER_FROM_TRACKER:
        return _("Tracker");
    case TR_PEER_FROM_DHT:
        return _("DHT");
    case TR_PEER_FROM_PEX:
        return _("Peer exchange");
    case TR_PEER_FROM_RESUME:
        return _("Earlier session");
    case TR_PEER_FROM_LTEP:
        return _("Peer's own report");
    case TR_PEER_FROM_HOLEPUNCH:
        return _("Holepunch");
    case TR_PEER_FROM_N_TYPES:
        break;
    }

    return "";
}

// `item` must outlive the row: the row keeps a pointer to it
void set_peer_row(Gtk::TreeModel::iterator const& iter, tr::app::PeerListItem const& item)
{
    auto const& peer = item.peer();
    auto const cells = item.cells();

    auto const count_string = [](std::optional<size_t> const count) {
        return count ? std::to_string(*count) : std::string{};
    };
    auto const speed_string = [](std::optional<Speed> const& speed) {
        return speed ? speed->to_string() : std::string{};
    };

    (*iter)[peer_cols.item] = &item;
    (*iter)[peer_cols.address] = peer.address;
    (*iter)[peer_cols.client] = std::string{ peer.client_name.sv() };
    (*iter)[peer_cols.encryption_stock_id] = peer.is_encrypted ? "lock" : "";
    (*iter)[peer_cols.progress_string] = cells.progress ? cells.progress->to_whole_string() : std::string{};
    (*iter)[peer_cols.upload_request_count_string] = count_string(cells.upload_requests);
    (*iter)[peer_cols.download_request_count_string] = count_string(cells.download_requests);
    (*iter)[peer_cols.download_rate_string] = speed_string(cells.download_speed);
    (*iter)[peer_cols.upload_rate_string] = speed_string(cells.upload_speed);
    (*iter)[peer_cols.flags] = peer.flags;
    (*iter)[peer_cols.is_connected] = peer.is_connected;
    (*iter)[peer_cols.state] = peer_state_name(item.state());
    (*iter)[peer_cols.source] = peer_source_name(peer.from_first.sv());
    (*iter)[peer_cols.fails] = count_string(cells.fails);
}

[[nodiscard]] char const* peer_flag_description(PeerFlag const flag)
{
    switch (flag) {
    case PeerFlag::OptimisticUnchoke:
        return _("Optimistic unchoke");
    case PeerFlag::DownloadingFrom:
        return _("Downloading from this peer");
    case PeerFlag::WouldDownloadFrom:
        return _("We would download from this peer if they would let us");
    case PeerFlag::UploadingTo:
        return _("Uploading to peer");
    case PeerFlag::WouldUploadTo:
        return _("This peer would download from us if we would let them");
    case PeerFlag::UnchokedUsUninterested:
        return _("Peer has unchoked us, but we're not interested");
    case PeerFlag::UnchokedPeerUninterested:
        return _("We unchoked this peer, but they're not interested");
    case PeerFlag::Encrypted:
        return _("Encrypted connection");
    case PeerFlag::FromPex:
        return _("Peer was found through Peer Exchange (PEX)");
    case PeerFlag::FromDht:
        return _("Peer was found through DHT");
    case PeerFlag::Incoming:
        return _("Peer is an incoming connection");
    case PeerFlag::Utp:
        return _("Peer is connected over µTP");
    case PeerFlag::SupportsHolepunch:
        return _("Peer supports holepunch (BEP 55)");
    }

    return "";
}

[[nodiscard]] std::string peer_status_text(PeerStatusLine const& line)
{
    using Phrase = PeerStatusLine::Phrase;

    switch (line.phrase) {
    case Phrase::Handshaking:
        return _("Handshake in progress.");
    case Phrase::CorruptData:
        return _("This peer sent corrupt data.");
    case Phrase::OnBlocklist:
        return _("This address is on a blocklist.");
    case Phrase::Unreachable:
        return _("The peer could not be reached.");
    case Phrase::Fruitless:
        return fmt::format(
            fmt::runtime(ngettext(
                "{count:L} connection attempt exchanged no data.",
                "{count:L} connection attempts in a row exchanged no data.",
                gtr_plural_count(line.count))),
            fmt::arg("count", line.count));
    case Phrase::RecentlyDisconnected:
        return _("Recently disconnected.");
    case Phrase::NextAttempt:
        return fmt::format(
            fmt::runtime(_("Next attempt in {time_span}.")),
            fmt::arg("time_span", tr_format_time(line.seconds)));
    case Phrase::Inactive:
        return fmt::format(
            fmt::runtime(_("No connection activity for {time_span}.")),
            fmt::arg("time_span", tr_format_time(line.seconds)));
    case Phrase::DroppedFirst:
        return _("Dropped first when the list of known peers is trimmed.");
    case Phrase::TorrentPaused:
        return _("The torrent is not running.");
    case Phrase::NothingToExchange:
        return _("Neither side needs data, so there is nothing to exchange.");
    case Phrase::NeedsSlot:
        return _("Can connect as soon as a connection slot is free.");
    }

    return {};
}

// why a not-connected peer is in its state, one sentence to a line
[[nodiscard]] std::string peer_status_tooltip(tr::app::PeerListItem const& item, time_t const now)
{
    auto const& peer = item.peer();

    auto text = std::string{};
    for (auto const& line : item.status_lines(now)) {
        text += peer_status_text(line);
        text += '\n';
    }
    text += fmt::format(fmt::runtime(_("Listens on port {port}.")), fmt::arg("port", peer.port));
    text += '\n';
    if (std::string_view const source = peer_source_name(peer.from_first.sv()); !std::empty(source)) {
        text += fmt::format(fmt::runtime(_("First found via: {peer_source}.")), fmt::arg("peer_source", source));
        text += '\n';
    }
    return text;
}

} // namespace

void DetailsDialog::Impl::refreshPeerList(std::vector<tr::app::Torrent const*> const& torrents)
{
    auto const& store = peer_store_;

    auto order = TR_GTK_SORT_TYPE(ASCENDING);
    int sort_column_id = 0;
    store->get_sort_column_id(sort_column_id, order);

    // Each write to a sorted store moves its row with a scan of the others,
    // so the rows sort once instead, after the first write holds the sort.
    bool const at_top = peer_view_->get_vadjustment()->get_value() <= 0.0;
    bool resort = false;
    auto const hold_sort = [&store, &resort] {
        if (!resort) {
            resort = true;
            store->set_sort_column(GTK_TREE_SORTABLE_UNSORTED_SORT_COLUMN_ID, TR_GTK_SORT_TYPE(ASCENDING));
        }
    };

    tr::app::refresh_peer_rows(
        peer_rows_,
        torrents,
        prefs_.get<bool>(TR_KEY_show_not_connected_peers),
        std::time(nullptr),
        [&store, &hold_sort](tr::app::PeerListItem item) {
            hold_sort();
            auto row = PeerRow{ .ref = {}, .item = std::make_unique<tr::app::PeerListItem>(std::move(item)) };
            auto const iter = store->append();
            row.ref = Gtk::TreeRowReference{ store, store->get_path(iter) };
            set_peer_row(iter, *row.item);
            return row;
        },
        [&store, &hold_sort](PeerRow& row, tr::app::PeerListItem item) {
            if (item == *row.item) {
                return;
            }

            hold_sort();
            *row.item = std::move(item);
            set_peer_row(store->get_iter(row.ref.get_path()), *row.item);
        },
        // erases each row before its item goes
        [&store](PeerRow const& row) { store->erase(store->get_iter(row.ref.get_path())); });

    if (resort) {
        store->set_sort_column(sort_column_id, order);

        // the view follows its first visible row to that row's new place
        if (at_top && !store->children().empty()) {
            peer_view_->scroll_to_row(Gtk::TreeModel::Path{ "0" });
        }
    }
}

void DetailsDialog::Impl::refreshWebseedList(std::vector<tr::app::Torrent const*> const& torrents)
{
    auto has_any_webseeds = false;
    auto const& store = webseed_store_;

    for (auto const* const tor : torrents) {
        for (auto const& webseed : tor->webseeds()) {
            has_any_webseeds = true;

            auto const set_speed = [&webseed](Gtk::TreeModel::iterator const& iter) {
                (*iter)[webseed_cols.download_rate_speed] = webseed.download_speed;
                (*iter)[webseed_cols.download_rate_string] = webseed.is_downloading ? webseed.download_speed.to_string() :
                                                                                      std::string{};
            };

            webseed_rows_.add_or_update(
                { tor->id(), webseed.url },
                [&] {
                    auto const iter = store->append();
                    (*iter)[webseed_cols.url] = webseed.url;
                    set_speed(iter);
                    return Gtk::TreeRowReference{ store, store->get_path(iter) };
                },
                [&](Gtk::TreeRowReference const& ref) { set_speed(store->get_iter(ref.get_path())); });
        }
    }

    webseed_rows_.remove_unseen([&store](Gtk::TreeRowReference const& ref) { store->erase(store->get_iter(ref.get_path())); });

    // most torrents have no webseeds: don't spend space on an empty list
    webseed_view_->set_visible(has_any_webseeds);
}

void DetailsDialog::Impl::refreshPeers(std::vector<tr::app::Torrent const*> const& torrents)
{
    refreshPeerList(torrents);
    refreshWebseedList(torrents);
}

bool DetailsDialog::Impl::onPeerViewQueryTooltip(int x, int y, bool keyboard_tip, Glib::RefPtr<Gtk::Tooltip> const& tooltip)
{
    Gtk::TreeModel::iterator iter;
    if (!peer_view_->get_tooltip_context_iter(x, y, keyboard_tip, iter)) {
        return false;
    }

    auto const* const item = iter->get_value(peer_cols.item);
    if (item == nullptr) {
        return false;
    }

    auto const& peer = item->peer();
    auto const* const tor = core_.torrents().find(item->torrent_id());
    auto const name = tor != nullptr ? std::string{ std::string_view{ tor->name() } } : std::string{};

    std::ostringstream gstr;
    gstr << "<b>" << Glib::Markup::escape_text(name) << "</b>\n" << Glib::Markup::escape_text(peer.address) << "\n \n";

    if (!peer.is_connected) {
        auto const now = std::time(nullptr); // a backoff can have ended since the row was refreshed
        gstr << "<b>" << Glib::Markup::escape_text(peer_state_name(tr::app::peer_state(peer, now))) << "</b>\n"
             << Glib::Markup::escape_text(peer_status_tooltip(*item, now));
    }

    for (auto const& [flag, letter] : tr::app::PeerFlagLetters) {
        if (peer.flags.contains(letter)) {
            gstr << letter << ": " << peer_flag_description(flag) << '\n';
        }
    }

    auto str = gstr.str();
    str.resize(str.size() - 1); // remove the last linefeed
    tooltip->set_markup(str);
    return true;
}

namespace
{

[[nodiscard]] Gtk::TreeViewColumn* make_text_column(
    Glib::ustring const& title,
    Gtk::TreeModelColumn<Glib::ustring> const& model_column,
    float const xalign = 0.0F)
{
    auto* const r = Gtk::make_managed<Gtk::CellRendererText>();
    r->property_xalign() = xalign;
    auto* const c = Gtk::make_managed<Gtk::TreeViewColumn>(title, *r);
    c->add_attribute(r->property_text(), model_column);
    return c;
}

[[nodiscard]] Gtk::TreeViewColumn* make_peer_view_column(PeerColumn const column)
{
    switch (column) {
    case PeerColumn::Encrypted:
        {
            auto* const r = Gtk::make_managed<Gtk::CellRendererPixbuf>();
            r->property_xalign() = 0.0F;
            r->property_yalign() = 0.5F;
            auto* const c = Gtk::make_managed<Gtk::TreeViewColumn>(Glib::ustring(), *r);
            c->add_attribute(r->property_icon_name(), peer_cols.encryption_stock_id);
            c->set_sizing(TR_GTK_TREE_VIEW_COLUMN_SIZING(FIXED));
            c->set_fixed_width(20);
            return c;
        }

    case PeerColumn::UploadSpeed:
        return make_text_column(_("Up"), peer_cols.upload_rate_string, 1.0F);

    case PeerColumn::UploadRequests:
        return make_text_column(_("Up Reqs"), peer_cols.upload_request_count_string);

    case PeerColumn::DownloadSpeed:
        return make_text_column(_("Down"), peer_cols.download_rate_string, 1.0F);

    case PeerColumn::DownloadRequests:
        return make_text_column(_("Dn Reqs"), peer_cols.download_request_count_string);

    case PeerColumn::Progress:
        {
            auto* const r = Gtk::make_managed<Gtk::CellRendererProgress>();
            // % is percent done
            auto* const c = Gtk::make_managed<Gtk::TreeViewColumn>(_("%"), *r);
            c->add_attribute(r->property_text(), peer_cols.progress_string);
            c->add_attribute(r->property_visible(), peer_cols.is_connected); // no empty bar for the others
            return c;
        }

    case PeerColumn::Flags:
        return make_text_column(_("Flags"), peer_cols.flags);

    case PeerColumn::Address:
        return make_text_column(_("Address"), peer_cols.address);

    case PeerColumn::Client:
        return make_text_column(_("Client"), peer_cols.client);

    case PeerColumn::State:
        return make_text_column(_("State"), peer_cols.state);

    case PeerColumn::Source:
        return make_text_column(_("Source"), peer_cols.source);

    case PeerColumn::Fails:
        // how many connections to the peer in a row exchanged no data
        return make_text_column(_("Fails"), peer_cols.fails);
    }

    std::abort();
}

void setPeerViewColumns(Gtk::TreeView* const peer_view, Glib::RefPtr<Gtk::ListStore> const& store, tr::app::Prefs const& prefs)
{
    bool const more = prefs.get<bool>(TR_KEY_show_extra_peer_details);
    bool const not_connected = prefs.get<bool>(TR_KEY_show_not_connected_peers);

    peer_view->remove_all_columns();

    for (auto const column : tr::app::PeerColumns) {
        if (tr::app::is_peer_column_shown(column, more, not_connected)) {
            auto* const c = make_peer_view_column(column);
            c->set_resizable(false);
            c->set_sort_column(col(column));
            peer_view->append_column(*c);
        }
    }

    // a hidden column has no header that shows or changes the sort
    auto order = TR_GTK_SORT_TYPE(ASCENDING);
    int sort_column_id = 0;
    store->get_sort_column_id(sort_column_id, order);
    if (!tr::app::is_peer_column_shown(static_cast<PeerColumn>(sort_column_id), more, not_connected)) {
        store->set_sort_column(col(tr::app::DefaultPeerSortColumn), TR_GTK_SORT_TYPE(ASCENDING));
    }

    // a hidden expander column: the expander's 10-pixel left margin looks wrong in the others
    auto* const c = Gtk::make_managed<Gtk::TreeViewColumn>();
    c->set_visible(false);
    peer_view->append_column(*c);
    peer_view->set_expander_column(*c);
}

} // namespace

void DetailsDialog::Impl::onMorePeerInfoToggled()
{
    tr_quark const key = TR_KEY_show_extra_peer_details;
    bool const value = more_peer_details_check_->get_active();
    prefs_.set(key, value);
    setPeerViewColumns(peer_view_, peer_store_, prefs_);
}

void DetailsDialog::Impl::onNotConnectedPeersToggled()
{
    bool const value = not_connected_peers_check_->get_active();
    prefs_.set(TR_KEY_show_not_connected_peers, value);
    setPeerViewColumns(peer_view_, peer_store_, prefs_);
    details_.show_not_connected_peers(value); // redraws the list
}

void DetailsDialog::Impl::peer_page_init(Glib::RefPtr<Gtk::Builder> const& builder)
{
    webseed_store_ = Gtk::ListStore::create(webseed_cols);
    // GTK cannot sort a column of a C++ type by itself
    webseed_store_->set_sort_func(webseed_cols.download_rate_speed, [](SortIter const& a, SortIter const& b) {
        return to_sort_result(
            a->get_value(webseed_cols.download_rate_speed) <=> b->get_value(webseed_cols.download_rate_speed));
    });
    auto* v = gtr_get_widget<Gtk::TreeView>(builder, "webseeds_view");
    v->set_model(webseed_store_);
    setup_item_view_button_event_handling(*v);

    {
        auto* r = Gtk::make_managed<Gtk::CellRendererText>();
        r->property_ellipsize() = TR_PANGO_ELLIPSIZE_MODE(END);
        auto* c = Gtk::make_managed<Gtk::TreeViewColumn>(_("Web Seeds"), *r);
        c->add_attribute(r->property_text(), webseed_cols.url);
        c->set_expand(true);
        c->set_sort_column(webseed_cols.url);
        v->append_column(*c);
    }

    {
        auto* r = Gtk::make_managed<Gtk::CellRendererText>();
        auto* c = Gtk::make_managed<Gtk::TreeViewColumn>(_("Down"), *r);
        c->add_attribute(r->property_text(), webseed_cols.download_rate_string);
        c->set_sort_column(webseed_cols.download_rate_speed);
        v->append_column(*c);
    }

    peer_store_ = Gtk::ListStore::create(peer_cols);
    for (auto const column : tr::app::PeerColumns) {
        peer_store_->set_sort_func(col(column), [column](SortIter const& a, SortIter const& b) {
            auto const* const lhs = a->get_value(peer_cols.item);
            auto const* const rhs = b->get_value(peer_cols.item);
            if (lhs == nullptr || rhs == nullptr) {
                return to_sort_result(static_cast<int>(lhs != nullptr) <=> static_cast<int>(rhs != nullptr));
            }
            return to_sort_result(lhs->compare(*rhs, column));
        });
    }
    peer_store_->set_sort_column(col(tr::app::DefaultPeerSortColumn), TR_GTK_SORT_TYPE(ASCENDING));

    peer_view_->set_model(peer_store_);
    peer_view_->set_has_tooltip(true);
    peer_view_->signal_query_tooltip().connect(sigc::mem_fun(*this, &Impl::onPeerViewQueryTooltip), false);
    setup_item_view_button_event_handling(*peer_view_);

    setPeerViewColumns(peer_view_, peer_store_, prefs_);

    more_peer_details_check_->set_active(prefs_.get<bool>(TR_KEY_show_extra_peer_details));
    more_peer_details_check_->signal_toggled().connect(sigc::mem_fun(*this, &Impl::onMorePeerInfoToggled));

    auto const not_connected = prefs_.get<bool>(TR_KEY_show_not_connected_peers);
    details_.show_not_connected_peers(not_connected);
    not_connected_peers_check_->set_active(not_connected);
    not_connected_peers_check_->signal_toggled().connect(sigc::mem_fun(*this, &Impl::onNotConnectedPeersToggled));
}

namespace
{

auto constexpr ErrMarkupBegin = "<span color='red'>"sv;
auto constexpr ErrMarkupEnd = "</span>"sv;
auto constexpr TimeoutMarkupBegin = "<span color='#246'>"sv;
auto constexpr TimeoutMarkupEnd = "</span>"sv;
auto constexpr SuccessMarkupBegin = "<span color='#080'>"sv;
auto constexpr SuccessMarkupEnd = "</span>"sv;

std::array<std::string_view, 3> const text_dir_mark = { ""sv, "\u200E"sv, "\u200F"sv };

[[nodiscard]] std::string get_status_line_markup(tr::app::TrackerStatusLine const& line)
{
    using Phrase = tr::app::TrackerStatusLine::Phrase;

    switch (line.phrase) {
    case Phrase::LastAnnounceGotPeers:
        return fmt::format(
            // {markup_begin} and {markup_end} should surround the peer text
            fmt::runtime(ngettext(
                "Got a list of {markup_begin}{peer_count:L} peer{markup_end} {time_span_ago}",
                "Got a list of {markup_begin}{peer_count:L} peers{markup_end} {time_span_ago}",
                line.peer_count)),
            fmt::arg("markup_begin", SuccessMarkupBegin),
            fmt::arg("peer_count", line.peer_count),
            fmt::arg("markup_end", SuccessMarkupEnd),
            fmt::arg("time_span_ago", tr_format_time_ago(line.seconds)));

    case Phrase::LastAnnounceTimedOut:
        return fmt::format(
            // {markup_begin} and {markup_end} should surround the time_span
            fmt::runtime(_("Peer list request {markup_begin}timed out {time_span_ago}{markup_end}; will retry")),
            fmt::arg("markup_begin", TimeoutMarkupBegin),
            fmt::arg("time_span_ago", tr_format_time_ago(line.seconds)),
            fmt::arg("markup_end", TimeoutMarkupEnd));

    case Phrase::LastAnnounceError:
        return fmt::format(
            // {markup_begin} and {markup_end} should surround the error
            fmt::runtime(_("Got an error '{markup_begin}{error}{markup_end}' {time_span_ago}")),
            fmt::arg("markup_begin", ErrMarkupBegin),
            fmt::arg("error", Glib::Markup::escape_text(std::string{ line.message })),
            fmt::arg("markup_end", ErrMarkupEnd),
            fmt::arg("time_span_ago", tr_format_time_ago(line.seconds)));

    case Phrase::AnnounceInactive:
        return _("No updates scheduled");

    case Phrase::AnnounceWaiting:
        return fmt::format(
            fmt::runtime(_("Asking for more peers {time_span_from_now}")),
            fmt::arg("time_span_from_now", tr_format_time_from_now(line.seconds)));

    case Phrase::AnnounceQueued:
        return _("Queued to ask for more peers");

    case Phrase::AnnounceActive:
        return fmt::format(
            // {markup_begin} and {markup_end} should surround time_span_ago
            fmt::runtime(_("Asked for more peers {markup_begin}{time_span_ago}{markup_end}")),
            fmt::arg("markup_begin", "<small>"),
            fmt::arg("time_span_ago", tr_format_time_ago(line.seconds)),
            fmt::arg("markup_end", "</small>"));

    case Phrase::LastScrapeGotCounts:
        return fmt::format(
            // {markup_begin} and {markup_end} should surround the seeder/leecher text
            fmt::runtime(_(
                "Tracker had {markup_begin}{seeder_count:L} {seeder_or_seeders} and {leecher_count:L} {leecher_or_leechers}{markup_end} {time_span_ago}")),
            fmt::arg("seeder_count", line.seeder_count),
            fmt::arg("seeder_or_seeders", ngettext("seeder", "seeders", line.seeder_count)),
            fmt::arg("leecher_count", line.leecher_count),
            fmt::arg("leecher_or_leechers", ngettext("leecher", "leechers", line.leecher_count)),
            fmt::arg("time_span_ago", tr_format_time_ago(line.seconds)),
            fmt::arg("markup_begin", SuccessMarkupBegin),
            fmt::arg("markup_end", SuccessMarkupEnd));

    case Phrase::LastScrapeNoCounts:
        return fmt::format(
            // {markup_begin} and {markup_end} should surround "no information"
            fmt::runtime(_("Tracker had {markup_begin}no information{markup_end} on peer counts {time_span_ago}")),
            fmt::arg("markup_begin", SuccessMarkupBegin),
            fmt::arg("markup_end", SuccessMarkupEnd),
            fmt::arg("time_span_ago", tr_format_time_ago(line.seconds)));

    case Phrase::LastScrapeError:
        return fmt::format(
            // {markup_begin} and {markup_end} should surround the error text
            fmt::runtime(_("Got a scrape error '{markup_begin}{error}{markup_end}' {time_span_ago}")),
            fmt::arg("error", Glib::Markup::escape_text(std::string{ line.message })),
            fmt::arg("time_span_ago", tr_format_time_ago(line.seconds)),
            fmt::arg("markup_begin", ErrMarkupBegin),
            fmt::arg("markup_end", ErrMarkupEnd));

    case Phrase::ScrapeWaiting:
        return fmt::format(
            fmt::runtime(_("Asking for peer counts {time_span_from_now}")),
            fmt::arg("time_span_from_now", tr_format_time_from_now(line.seconds)));

    case Phrase::ScrapeQueued:
        return _("Queued to ask for peer counts");

    case Phrase::ScrapeActive:
        return fmt::format(
            fmt::runtime(_("Asked for peer counts {markup_begin}{time_span_ago}{markup_end}")),
            fmt::arg("markup_begin", "<small>"),
            fmt::arg("time_span_ago", tr_format_time_ago(line.seconds)),
            fmt::arg("markup_end", "</small>"));
    }

    return {};
}

void buildTrackerSummary(
    std::ostream& gstr,
    std::string_view const key,
    tr::app::TrackerStat const& tracker,
    bool const show_scrape,
    Gtk::TextDirection const direction)
{
    auto const dir_mark = text_dir_mark.at(static_cast<int>(direction));
    auto const host = tracker.host.sv();

    gstr << dir_mark;
    gstr << (tracker.is_backup ? "<i>" : "<b>");
    gstr << Glib::Markup::escape_text(!key.empty() ? fmt::format("{:s} - {:s}", host, key) : std::string{ host });
    gstr << (tracker.is_backup ? "</i>" : "</b>");

    for (auto const& line : tr::app::tracker_status_lines(tracker, show_scrape, time(nullptr))) {
        gstr << '\n' << dir_mark << get_status_line_markup(line);
    }
}

class TrackerModelColumns : public Gtk::TreeModelColumnRecord
{
public:
    TrackerModelColumns() noexcept
    {
        add(text);
        add(favicon);
    }

    Gtk::TreeModelColumn<Glib::ustring> text;
    Gtk::TreeModelColumn<Glib::RefPtr<Gdk::Pixbuf>> favicon;
};

TrackerModelColumns const tracker_cols;

} // namespace

Gtk::TreeModel::iterator DetailsDialog::Impl::tracker_iter(size_t const row) const
{
    auto children = tracker_store_->children();
    if (row >= children.size()) {
        return children.end();
    }

    // a ListStore finds a row by its path in O(log n), where stepping an iterator to it is O(n)
    auto path = Gtk::TreeModel::Path{};
    path.push_back(static_cast<int>(row));
    return tracker_store_->get_iter(path);
}

void DetailsDialog::Impl::show_tracker_row(Gtk::TreeModel::iterator const& iter, size_t const row)
{
    auto const& [torrent_id, tracker] = trackers_.rows()[row];
    auto const* const tor = name_tracker_rows_ ? core_.torrents().find(torrent_id) : nullptr;

    auto gstr = std::ostringstream{};
    buildTrackerSummary(
        gstr,
        tor != nullptr ? std::string_view{ tor->name() } : ""sv,
        tracker,
        scrape_check_->get_active(),
        dialog_.get_direction());
    (*iter)[tracker_cols.text] = gstr.str();
    (*iter)[tracker_cols.favicon] = model_.favicon_cache().find(tracker.sitename.sv());
}

std::vector<size_t> DetailsDialog::Impl::selected_tracker_rows() const
{
    auto rows = std::vector<size_t>{};
    if (auto const iter = tracker_view_->get_selection()->get_selected(); iter) {
        rows.push_back(static_cast<size_t>(tracker_store_->get_path(iter).front()));
    }
    return rows;
}

void DetailsDialog::Impl::refresh_tracker_buttons()
{
    auto const actions = trackers_.actions(selected_tracker_rows());
    add_tracker_button_->set_sensitive(actions.add);
    edit_trackers_button_->set_sensitive(actions.edit != nullptr);
    remove_tracker_button_->set_sensitive(actions.remove);
}

void DetailsDialog::Impl::refreshTracker(std::vector<tr::app::Torrent const*> const& torrents)
{
    name_tracker_rows_ = std::size(torrents) > 1U;
    trackers_.refresh();
    refresh_tracker_buttons();
}

void DetailsDialog::Impl::refreshFiles(std::vector<tr::app::Torrent const*> const& torrents)
{
    // several torrents' files aren't listed together
    gtr_widget_set_visible(*file_list_, details_.single_torrent() != nullptr);
    gtr_widget_set_visible(*file_label_, std::size(torrents) > 1U);
}

void DetailsDialog::Impl::onScrapeToggled()
{
    tr_quark const key = TR_KEY_show_tracker_scrapes;
    bool const value = scrape_check_->get_active();
    prefs_.set(key, value);
    refresh(tr::app::DetailsParts{ tr::app::DetailsPart::Trackers });
}

void DetailsDialog::Impl::onBackupToggled()
{
    prefs_.set(TR_KEY_show_backup_trackers, all_check_->get_active());
}

namespace
{

using tr::app::TrackerTextForm;

// stays open until the session takes the edit, so a bad line or a refused edit can be fixed
class TrackersDialog : public Gtk::Dialog
{
public:
    TrackersDialog(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        DetailsDialog& parent,
        tr::app::Session& core,
        TrackerTextForm::Mode mode,
        std::span<tr::app::Torrent const* const> torrents);
    TrackersDialog(TrackersDialog&&) = delete;
    TrackersDialog(TrackersDialog const&) = delete;
    TrackersDialog& operator=(TrackersDialog&&) = delete;
    TrackersDialog& operator=(TrackersDialog const&) = delete;
    ~TrackersDialog() override = default;

    // Shows a dialog that keeps itself until it closes: Add for `torrents`, or Edit for the one in it.
    static void open(
        DetailsDialog& parent,
        tr::app::Session& core,
        TrackerTextForm::Mode mode,
        std::span<tr::app::Torrent const* const> torrents);

protected:
    void on_response(int response) override;

private:
    void on_done(std::optional<tr::app::RequestError> const& error);

    Gtk::TextView* const urls_view_;
    TrackerTextForm form_;
    sigslot::scoped_connection done_tag_;
    sigslot::scoped_connection stopped_tag_; // closes the dialog: an edit is for this session's torrents
};

TrackersDialog::TrackersDialog(
    BaseObjectType* const cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    DetailsDialog& parent,
    tr::app::Session& core,
    TrackerTextForm::Mode const mode,
    std::span<tr::app::Torrent const* const> const torrents)
    : Gtk::Dialog(cast_item)
    , urls_view_(gtr_get_widget<Gtk::TextView>(builder, "urls_view"))
    , form_{ core, mode, torrents }
    , done_tag_{ form_.done().connect_scoped(&TrackersDialog::on_done, this) }
    , stopped_tag_(core.stopped.connect_scoped([this] { gtr_window_close_now(*this); }))
{
    set_transient_for(parent);

    auto const buffer = urls_view_->get_buffer();
    if (mode == TrackerTextForm::Mode::Edit) {
        auto const& torrent = *torrents.front();
        set_title(fmt::format(fmt::runtime(_("{torrent_name} - Edit Trackers")), fmt::arg("torrent_name", torrent.name())));
        buffer->set_text(std::string{ torrent.tracker_list().sv() });
        return;
    }

    set_title(
        std::size(torrents) == 1U ?
            fmt::format(fmt::runtime(_("{torrent_name} - Add Tracker")), fmt::arg("torrent_name", torrents.front()->name())) :
            std::string{ _("Add Trackers") });

    // each added tracker gets a tier of its own, so the tier hints don't apply
    gtr_get_widget<Gtk::Label>(builder, "urls_section_top_comment_label")
        ->set_text(_("Add tracker announce URLs, one per line:"));
    gtr_get_widget<Gtk::Button>(builder, "save_button")->set_label(_("_Add"));
    gtr_paste_clipboard_tracker_into_buffer(buffer);
}

void TrackersDialog::open(
    DetailsDialog& parent,
    tr::app::Session& core,
    TrackerTextForm::Mode const mode,
    std::span<tr::app::Torrent const* const> const torrents)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("EditTrackersDialog.ui"));
    auto d = std::shared_ptr<TrackersDialog>(
        gtr_get_widget_derived<TrackersDialog>(builder, "EditTrackersDialog", parent, core, mode, torrents));
    gtr_window_on_close(*d, [d] mutable { d.reset(); });
    d->show();
}

void TrackersDialog::on_response(int const response)
{
    if (response != TR_GTK_RESPONSE_TYPE(ACCEPT)) {
        close();
        return;
    }

    auto const submitted = form_.submit(urls_view_->get_buffer()->get_text(false).raw());
    if (auto const* const error = std::get_if<tr_announce_list::ParseError>(&submitted); error != nullptr) {
        gtr_show_tracker_text_error(*urls_view_, *error);
        return;
    }

    switch (std::get<TrackerTextForm::Submitted>(submitted)) {
    case TrackerTextForm::Submitted::Sent:
        set_sensitive(false);
        break;

    case TrackerTextForm::Submitted::NothingNew:
        gtr_show_error(*this, _("No new URLs found."));
        break;

    case TrackerTextForm::Submitted::Unchanged:
        close();
        break;

    case TrackerTextForm::Submitted::NotListed:
        gtr_show_error(*this, _("Couldn't save the tracker list"));
        break;
    }
}

void TrackersDialog::on_done(std::optional<tr::app::RequestError> const& error)
{
    set_sensitive(true);

    if (error) {
        gtr_show_error(*this, _("Couldn't save the tracker list"), gtr_request_error_text(*error));
    } else {
        close();
    }
}

} // namespace

void DetailsDialog::Impl::on_tracker_list_add_button_clicked()
{
    TrackersDialog::open(dialog_, core_, TrackerTextForm::Mode::Add, details_.torrents());
}

void DetailsDialog::Impl::on_edit_trackers()
{
    if (auto const* const tor = trackers_.actions({}).edit; tor != nullptr) {
        TrackersDialog::open(dialog_, core_, TrackerTextForm::Mode::Edit, std::span{ &tor, 1U });
    }
}

void DetailsDialog::Impl::on_tracker_list_remove_button_clicked()
{
    if (trackers_.remove(selected_tracker_rows())) {
        refresh_tracker_buttons();
    }
}

void DetailsDialog::Impl::on_trackers_removed(std::optional<tr::app::RequestError> const& error)
{
    refresh_tracker_buttons();

    if (error) {
        gtr_show_error(dialog_, _("Couldn't save the tracker list"), gtr_request_error_text(*error));
    }
}

void DetailsDialog::Impl::tracker_page_init(Glib::RefPtr<Gtk::Builder> const& /*builder*/)
{
    int const pad = (GuiPad + GuiPadBig) / 2;

    tracker_store_ = Gtk::ListStore::create(tracker_cols);
    tracker_view_->set_model(tracker_store_);
    setup_item_view_button_event_handling(
        *tracker_view_,
        [this](guint /*button*/, TrGdkModifierType /*state*/, double view_x, double view_y, bool context_menu_requested) {
            return on_item_view_button_pressed(*tracker_view_, view_x, view_y, context_menu_requested);
        });

    auto const sel = tracker_view_->get_selection();
    sel->signal_changed().connect(sigc::mem_fun(*this, &Impl::refresh_tracker_buttons));

    auto* c = Gtk::make_managed<Gtk::TreeViewColumn>();
    c->set_title(_("Trackers"));
    tracker_view_->append_column(*c);

    {
        auto* r = Gtk::make_managed<Gtk::CellRendererPixbuf>();
        r->property_width() = 20 + (GuiPadSmall * 2);
        r->property_xpad() = GuiPadSmall;
        r->property_ypad() = pad;
        r->property_yalign() = 0.0F;
        c->pack_start(*r, false);
        c->add_attribute(r->property_pixbuf(), tracker_cols.favicon);
    }

    {
        auto* r = Gtk::make_managed<Gtk::CellRendererText>();
        r->property_ellipsize() = TR_PANGO_ELLIPSIZE_MODE(END);
        r->property_xpad() = GuiPadSmall;
        r->property_ypad() = pad;
        c->pack_start(*r, true);
        c->add_attribute(r->property_markup(), tracker_cols.text);
    }

    add_tracker_button_->signal_clicked().connect(sigc::mem_fun(*this, &Impl::on_tracker_list_add_button_clicked));
    edit_trackers_button_->signal_clicked().connect(sigc::mem_fun(*this, &Impl::on_edit_trackers));
    remove_tracker_button_->signal_clicked().connect(sigc::mem_fun(*this, &Impl::on_tracker_list_remove_button_clicked));
    tracker_tags_ = {
        trackers_.row_inserted.connect_scoped(
            [this](size_t const row) { show_tracker_row(tracker_store_->insert(tracker_iter(row)), row); }),
        trackers_.row_changed.connect_scoped([this](size_t const row) { show_tracker_row(tracker_iter(row), row); }),
        trackers_.row_removed.connect_scoped([this](size_t const row) { tracker_store_->erase(tracker_iter(row)); }),
        trackers_.removed().connect_scoped(&Impl::on_trackers_removed, this),
    };

    scrape_check_->set_active(prefs_.get<bool>(TR_KEY_show_tracker_scrapes));
    scrape_check_->signal_toggled().connect(sigc::mem_fun(*this, &Impl::onScrapeToggled));

    all_check_->set_active(prefs_.get<bool>(TR_KEY_show_backup_trackers));
    all_check_->signal_toggled().connect(sigc::mem_fun(*this, &Impl::onBackupToggled));
}

void DetailsDialog::Impl::refresh(tr::app::DetailsParts const& parts)
{
    using tr::app::DetailsPart;

    auto const torrents = details_.torrents();

    if (parts.contains(DetailsPart::Title)) {
        refreshTitle(torrents);
    }
    if (parts.contains(DetailsPart::Labels)) {
        refreshLabels();
    }
    if (parts.contains(DetailsPart::Info)) {
        refreshInfo(torrents);
    }
    if (parts.contains(DetailsPart::Peers)) {
        refreshPeers(torrents);
    }
    if (parts.contains(DetailsPart::Trackers)) {
        refreshTracker(torrents);
    }
    if (parts.contains(DetailsPart::Files)) {
        refreshFiles(torrents);
    }
    if (parts.contains(DetailsPart::Options)) {
        refreshOptions(torrents);
    }
}

void DetailsDialog::Impl::on_details_window_size_allocated()
{
    int w = 0;
    int h = 0;
    dialog_.IF_GTKMM4(get_default_size, get_size)(w, h);
    prefs_.set(TR_KEY_details_window_width, w);
    prefs_.set(TR_KEY_details_window_height, h);
}

std::unique_ptr<DetailsDialog> DetailsDialog::create(
    Gtk::Window& parent,
    tr::app::Session& core,
    TorrentListModel& model,
    tr::app::Prefs& prefs)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("DetailsDialog.ui"));
    return std::unique_ptr<DetailsDialog>(
        gtr_get_widget_derived<DetailsDialog>(builder, "DetailsDialog", parent, core, model, prefs));
}

DetailsDialog::DetailsDialog(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Window& parent,
    tr::app::Session& core,
    TorrentListModel& model,
    tr::app::Prefs& prefs)
    : Gtk::Dialog(cast_item)
    , impl_(std::make_unique<Impl>(*this, builder, core, model, prefs))
{
    set_transient_for(parent);
}

DetailsDialog::~DetailsDialog() = default;

DetailsDialog::Impl::Impl(
    DetailsDialog& dialog,
    Glib::RefPtr<Gtk::Builder> const& builder,
    tr::app::Session& core,
    TorrentListModel& model,
    tr::app::Prefs& prefs)
    : dialog_(dialog)
    , core_(core)
    , model_(model)
    , prefs_(prefs)
    , honor_limits_check_(gtr_get_widget<Gtk::CheckButton>(builder, "honor_limits_check"))
    , up_limited_check_(gtr_get_widget<Gtk::CheckButton>(builder, "upload_limit_check"))
    , up_limit_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "upload_limit_spin"),
          tr::app::SpeedLimitRange,
          details_,
          TR_KEY_upload_limit)
    , down_limited_check_(gtr_get_widget<Gtk::CheckButton>(builder, "download_limit_check"))
    , down_limit_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "download_limit_spin"),
          tr::app::SpeedLimitRange,
          details_,
          TR_KEY_download_limit)
    , bandwidth_combo_(gtr_get_widget<Gtk::ComboBox>(builder, "priority_combo"))
    , ratio_combo_(gtr_get_widget<Gtk::ComboBox>(builder, "ratio_limit_combo"))
    , ratio_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "ratio_limit_spin"),
          tr::app::SeedRatioLimitRange,
          details_,
          TR_KEY_seed_ratio_limit)
    , idle_combo_(gtr_get_widget<Gtk::ComboBox>(builder, "idle_limit_combo"))
    , idle_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "idle_limit_spin"),
          tr::app::SeedIdleLimitRange,
          details_,
          TR_KEY_seed_idle_limit)
    , max_peers_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "max_peers_spin"),
          tr::app::PeerLimitRange,
          details_,
          TR_KEY_peer_limit)
    , added_lb_(gtr_get_widget<Gtk::Label>(builder, "added_value_label"))
    , size_lb_(gtr_get_widget<Gtk::Label>(builder, "torrent_size_value_label"))
    , state_lb_(gtr_get_widget<Gtk::Label>(builder, "state_value_label"))
    , have_lb_(gtr_get_widget<Gtk::Label>(builder, "have_value_label"))
    , dl_lb_(gtr_get_widget<Gtk::Label>(builder, "downloaded_value_label"))
    , ul_lb_(gtr_get_widget<Gtk::Label>(builder, "uploaded_value_label"))
    , error_lb_(gtr_get_widget<Gtk::Label>(builder, "error_value_label"))
    , date_started_lb_(gtr_get_widget<Gtk::Label>(builder, "running_time_value_label"))
    , eta_lb_(gtr_get_widget<Gtk::Label>(builder, "remaining_time_value_label"))
    , last_activity_lb_(gtr_get_widget<Gtk::Label>(builder, "last_activity_value_label"))
    , hash_lb_(gtr_get_widget<Gtk::Label>(builder, "hash_value_label"))
    , privacy_lb_(gtr_get_widget<Gtk::Label>(builder, "privacy_value_label"))
    , origin_lb_(gtr_get_widget<Gtk::Label>(builder, "origin_value_label"))
    , destination_lb_(gtr_get_widget<Gtk::Label>(builder, "location_value_label"))
    , webseed_view_(gtr_get_widget<Gtk::ScrolledWindow>(builder, "webseeds_view_scroll"))
    , peer_view_(gtr_get_widget<Gtk::TreeView>(builder, "peers_view"))
    , more_peer_details_check_(gtr_get_widget<Gtk::CheckButton>(builder, "more_peer_details_check"))
    , not_connected_peers_check_(gtr_get_widget<Gtk::CheckButton>(builder, "not_connected_peers_check"))
    , add_tracker_button_(gtr_get_widget<Gtk::Button>(builder, "add_tracker_button"))
    , edit_trackers_button_(gtr_get_widget<Gtk::Button>(builder, "edit_tracker_button"))
    , remove_tracker_button_(gtr_get_widget<Gtk::Button>(builder, "remove_tracker_button"))
    , tracker_view_(gtr_get_widget<Gtk::TreeView>(builder, "trackers_view"))
    , scrape_check_(gtr_get_widget<Gtk::CheckButton>(builder, "more_tracker_details_check"))
    , all_check_(gtr_get_widget<Gtk::CheckButton>(builder, "backup_trackers_check"))
    , file_list_(gtr_get_widget_derived<FileList>(builder, "files_view_scroll", "files_view", details_.files()))
    , file_label_(gtr_get_widget<Gtk::Label>(builder, "files_label"))
    , options_page_(gtr_get_widget<Gtk::Widget>(builder, "options_page_layout"))
{
    auto const width = prefs_.get<int>(TR_KEY_details_window_width);
    auto const height = prefs_.get<int>(TR_KEY_details_window_height);
#if GTKMM_CHECK_VERSION(4, 0, 0)
    dialog_.set_default_size(width, height);
    dialog_.property_default_width().signal_changed().connect(sigc::mem_fun(*this, &Impl::on_details_window_size_allocated));
    dialog_.property_default_height().signal_changed().connect(sigc::mem_fun(*this, &Impl::on_details_window_size_allocated));
#else
    dialog_.resize(width, height);
    dialog_.signal_size_allocate().connect(sigc::hide<0>(sigc::mem_fun(*this, &Impl::on_details_window_size_allocated)));
#endif

    dialog_.signal_response().connect(sigc::hide<0>(sigc::mem_fun(dialog_, &DetailsDialog::close)));

    // Closing destroys this Impl before its widgets, so commit while it lives.
    // A spin, like the labels entry, commits typed text on focus-out.
    gtr_window_on_close(dialog_, [this] {
        commitLabels();
        dialog_.unset_focus();
    });

    info_page_init(builder);
    peer_page_init(builder);
    tracker_page_init(builder);
    options_page_init(builder);

    details_changed_tag_ = details_.changed.connect_scoped(&Impl::refresh, this);
    details_ids_tag_ = details_.ids_changed.connect_scoped(&Impl::reset, this);

    // the details learn which page is shown
    using tr::app::DetailsPart;
    auto const page_parts = std::array{
        std::pair{ gtr_get_widget<Gtk::Widget>(builder, "info_page_layout"), DetailsPart::Info },
        std::pair{ gtr_get_widget<Gtk::Widget>(builder, "peers_page_layout"), DetailsPart::Peers },
        std::pair{ gtr_get_widget<Gtk::Widget>(builder, "trackers_page_layout"), DetailsPart::Trackers },
        std::pair{ gtr_get_widget<Gtk::Widget>(builder, "files_page_layout"), DetailsPart::Files },
        std::pair{ gtr_get_widget<Gtk::Widget>(builder, "options_page_layout"), DetailsPart::Options },
    };
    auto const show_page = [this, page_parts](Gtk::Widget const* const page) {
        for (auto const& [page_widget, part] : page_parts) {
            if (page_widget == page) {
                details_.show_part(part);
            }
        }
    };

    auto* const n = gtr_get_widget<Gtk::Notebook>(builder, "dialog_pages");
    n->set_current_page(static_cast<int>(last_page));
    show_page(n->get_nth_page(n->get_current_page()));
    page_switch_tag_ = n->signal_switch_page().connect([show_page](Gtk::Widget* const page, guint const page_number) {
        last_page = page_number;
        show_page(page);
    });
}

void DetailsDialog::set_torrents(std::vector<tr_torrent_id_t> const& ids)
{
    impl_->set_torrents(ids);
}

void DetailsDialog::Impl::set_torrents(std::vector<tr_torrent_id_t> ids)
{
    details_.set_ids(std::move(ids), labels_entry_->get_text().raw());
}

void DetailsDialog::Impl::reset()
{
    if (options_page_->get_sensitive() && !std::empty(details_.torrents())) {
        drop_spin_typing();
    }
    refresh();
}

void DetailsDialog::Impl::refreshTitle(std::vector<tr::app::Torrent const*> const& torrents)
{
    auto title = Glib::ustring{};

    if (std::empty(torrents)) {
        title = _("Torrent Properties");
    } else if (std::size(torrents) == 1U) {
        title = fmt::format(fmt::runtime(_("{torrent_name} Properties")), fmt::arg("torrent_name", torrents.front()->name()));
    } else {
        auto const len = std::size(torrents);
        title = fmt::format(
            fmt::runtime(ngettext(
                "Properties - {torrent_count:L} Torrent",
                "Properties - {torrent_count:L} Torrents",
                gtr_plural_count(len))),
            fmt::arg("torrent_count", len));
    }

    // each poll reports every field as changed, and setting a window title is not free
    if (dialog_.get_title() != title) {
        dialog_.set_title(title);
    }
}
