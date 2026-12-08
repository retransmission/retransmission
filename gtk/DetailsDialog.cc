// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "DetailsDialog.h"

#include "Actions.h"
#include "FileList.h"
#include "GtkCompat.h"
#include "HigWorkarea.h" // GUI_PAD, GUI_PAD_BIG, GUI_PAD_SMALL
#include "Prefs.h"
#include "Session.h"
#include "Timer.h"
#include "Torrent.h"
#include "Utils.h"

#include <libtransmission-app/keyed-rows.h>
#include <libtransmission-app/option-field.h>
#include <libtransmission-app/option-ranges.h>
#include <libtransmission-app/peer-list.h>
#include <libtransmission-app/torrent-details.h>
#include <libtransmission-app/torrent-info.h>
#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/torrent.h>
#include <libtransmission-app/tracker-status.h>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>
#include <libtransmission/utils.h>
#include <libtransmission/values.h>
#include <libtransmission/web-utils.h>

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
#include <gtkmm/messagedialog.h>
#include <gtkmm/notebook.h>
#include <gtkmm/scrolledwindow.h>
#include <gtkmm/spinbutton.h>
#include <gtkmm/textbuffer.h>
#include <gtkmm/textview.h>
#include <gtkmm/tooltip.h>
#include <gtkmm/treemodel.h>
#include <gtkmm/treemodelfilter.h>
#include <gtkmm/treemodelsort.h>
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

#include <fmt/format.h>
#include <sigslot/signal.hpp>

#include <algorithm> // std::clamp()
#include <array>
#include <cmath> // std::isfinite(), std::lround(), std::pow(), std::round()
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdlib> // abort()
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <type_traits> // std::is_floating_point_v, std::is_integral_v
#include <unordered_map>

#include <glib.h> // g_strtod()

using namespace std::literals;

using namespace tr::Values;

namespace
{

// Sets `widget`'s accessible description, or clears it if `description` is empty.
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

// An Options tab spin, shown and committed through a `tr::app::OptionField`:
// blank while the torrents differ, with an accessible description that says so.
// GTK commits each change: every arrow step, and typed text on Enter or focus-out.
template<typename T>
class OptionSpin
{
public:
    // Gives `spin` `range` and `step`, then sends its edits to the shown torrents' `key`.
    OptionSpin(
        Gtk::SpinButton& spin,
        tr::app::OptionRange<T> const& range,
        double const step,
        tr::app::TorrentDetails& details,
        tr_quark const key)
        : spin_{ spin }
        , details_{ details }
        , key_{ key }
    {
        spin_.set_adjustment(Gtk::Adjustment::create(range.min, range.min, range.max, step));
        if constexpr (std::is_floating_point_v<T>) {
            spin_.set_digits(2);
        }

        output_tag_ = spin_.signal_output().connect([this] { return on_output(); }, false);
#if GTKMM_CHECK_VERSION(4, 0, 0)
        input_tag_ = spin_.signal_input().connect([this](double& value) { return on_input(value); }, false);
#else
        input_tag_ = spin_.signal_input().connect([this](double* const value) { return on_input(*value); }, false);
#endif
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
        if (!field_.show({ .value = held(number.value), .mixed = number.mixed })) {
            return;
        }

        value_changed_tag_.block();
        spin_.set_value(field_.value()); // emits `output` even for an unchanged value, so a blank redraws
        value_changed_tag_.unblock();
        describe();
    }

private:
    // what an `input` handler returns, besides Gtk::INPUT_ERROR
    static constexpr int InputConverted = 1; // TRUE
    static constexpr int InputUnhandled = 0; // FALSE: GTK parses the text

    // `value` as the spin holds it: in range, and rounded to the digits it shows.
    // The field holds the same, so focus passing through the spin sends nothing.
    [[nodiscard]] T held(double const value) const
    {
        auto const adjustment = spin_.get_adjustment();
        auto const in_range = std::clamp(value, adjustment->get_lower(), adjustment->get_upper());
        if constexpr (std::is_integral_v<T>) {
            return static_cast<T>(std::lround(in_range));
        } else {
            auto const scale = std::pow(10.0, spin_.get_digits());
            return std::round(in_range * scale) / scale;
        }
    }

    [[nodiscard]] bool on_output()
    {
        if (!field_.mixed()) {
            return false; // GTK formats the value
        }

        spin_.set_text({});
        return true;
    }

    // Runs whenever GTK reads the spin's text, as on Enter and on focus-out.
    [[nodiscard]] int on_input(double& value)
    {
        auto const text = spin_.get_text();

        // GTK parses an empty spin as 0, which it would clamp to the minimum and send
        if (text.empty()) {
            value = spin_.get_value();
            return InputConverted;
        }

        // Typed into a blank spin. Commit here: when the number is the first torrent's,
        // the spin's value doesn't change, so `value_changed` never fires.
        // Parsed as GTK's own handler first tries; anything else falls through to it.
        if (field_.mixed()) {
            char* end = nullptr;
            auto const typed = g_strtod(text.c_str(), &end);
            if (*end == '\0' && std::isfinite(typed)) {
                value = commit(typed);
                return InputConverted;
            }
        }

        return InputUnhandled;
    }

    void on_value_changed()
    {
        // Holds and shows what was committed: `output` may have run while the spin was
        // blank, and typed text may have more digits than the spin shows.
        spin_.set_value(commit(spin_.get_value()));
    }

    // Sends `edit` as the spin holds it, if that is an edit of the torrents' number.
    // Returns the held value.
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

class DetailsDialog::Impl
{
public:
    Impl(
        DetailsDialog& dialog,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs& prefs);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

    void set_torrents(std::vector<tr_torrent_id_t> const& torrent_ids);

    // redraws the tabs that show `fields`, or closes the dialog once its torrents are gone
    void refresh(tr::app::TorrentFieldSet const& fields = tr::app::Torrent::all_fields());

private:
    void info_page_init(Glib::RefPtr<Gtk::Builder> const& builder);
    void peer_page_init(Glib::RefPtr<Gtk::Builder> const& builder);
    void tracker_page_init(Glib::RefPtr<Gtk::Builder> const& builder);
    void options_page_init(Glib::RefPtr<Gtk::Builder> const& builder);

    void on_details_window_size_allocated();

    bool onPeerViewQueryTooltip(int x, int y, bool keyboard_tip, Glib::RefPtr<Gtk::Tooltip> const& tooltip);
    void onMorePeerInfoToggled();

    bool trackerVisibleFunc(Gtk::TreeModel::const_iterator const& iter);
    void on_tracker_list_selection_changed();

    void on_tracker_list_add_button_clicked();
    void on_edit_trackers();
    void on_tracker_list_remove_button_clicked();
    void onScrapeToggled();
    void onBackupToggled();

    void refreshTitle(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshInfo(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshPeers(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshTracker(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshFiles();
    void refreshOptions();

    void refreshPeerList(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshWebseedList(std::vector<tr::app::Torrent const*> const& torrents);

    [[nodiscard]] tr::app::Torrent const* tracker_list_get_current_torrent() const;

private:
    DetailsDialog& dialog_;
    Glib::RefPtr<Session> const core_;
    tr::app::Prefs& prefs_;

    GlibTimerMaker timer_maker_;
    tr::app::TorrentDetails details_{ *core_, timer_maker_ };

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

    Glib::RefPtr<Gtk::ListStore> tracker_store_;
    std::unordered_map<std::string, Gtk::TreeRowReference> tracker_hash_;
    Glib::RefPtr<Gtk::TreeModelFilter> trackers_filtered_;
    Gtk::Button* add_tracker_button_ = nullptr;
    Gtk::Button* edit_trackers_button_ = nullptr;
    Gtk::Button* remove_tracker_button_ = nullptr;
    Gtk::TreeView* tracker_view_ = nullptr;
    Gtk::CheckButton* scrape_check_ = nullptr;
    Gtk::CheckButton* all_check_ = nullptr;

    FileList* file_list_ = nullptr;
    Gtk::Label* file_label_ = nullptr;

    sigslot::scoped_connection details_changed_tag_;

    Glib::Quark const TORRENT_ID_KEY = Glib::Quark("tr-torrent-id-key");
    Glib::Quark const TEXT_BUFFER_KEY = Glib::Quark("tr-text-buffer-key");
    Glib::Quark const URL_ENTRY_KEY = Glib::Quark("tr-url-entry-key");

    static guint last_page_;
};

guint DetailsDialog::Impl::last_page_ = 0;

/****
*****
*****  OPTIONS TAB
*****
****/

namespace
{

// shows `value`, or the mixed state when it is nullopt
void set_check(Gtk::CheckButton* const check, sigc::connection& tag, std::optional<bool> const value)
{
    tag.block();
    check->set_inconsistent(!value);
    check->set_active(value.value_or(false));
    tag.unblock();
}

// shows `value`, or no choice when it is nullopt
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

void DetailsDialog::Impl::refreshOptions()
{
    auto const opts = details_.options();
    if (!opts) {
        return;
    }

    // When the torrents differ, a check shows the mixed state, a combo shows no choice,
    // and a spin shows blank; an edit applies to them all.
    set_check(honor_limits_check_, honor_limits_check_tag_, opts->honors_session_limits);

    set_check(down_limited_check_, down_limited_check_tag_, opts->download_limited);
    down_limit_spin_.show(opts->download_limit);

    set_check(up_limited_check_, up_limited_check_tag_, opts->upload_limited);
    up_limit_spin_.show(opts->upload_limit);

    set_combo_enum(bandwidth_combo_, bandwidth_combo_tag_, opts->bandwidth_priority);

    set_combo_enum(ratio_combo_, ratio_combo_tag_, opts->seed_ratio_mode);
    gtr_widget_set_visible(ratio_spin_.widget(), opts->seed_ratio_mode == TR_RATIOLIMIT_SINGLE);
    ratio_spin_.show(opts->seed_ratio_limit);

    set_combo_enum(idle_combo_, idle_combo_tag_, opts->seed_idle_mode);
    gtr_widget_set_visible(idle_spin_.widget(), opts->seed_idle_mode == TR_IDLELIMIT_SINGLE);
    idle_spin_.show(opts->seed_idle_limit);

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

/****
*****
*****  INFO TAB
*****
****/

namespace
{

/* Only call gtk_text_buffer_set_text () if the new text differs from the old.
 * This way if the user has text selected, refreshing won't deselect it */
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
    using Phrase = tr::app::TorrentInfo::Origin::Phrase;

    switch (origin.phrase) {
    case Phrase::CreatedByOn:
        if (auto const date = format_local_time(origin.date, "%x")) {
            return fmt::format(
                fmt::runtime(_("Created by {creator} on {date}")),
                fmt::arg("creator", origin.creator),
                fmt::arg("date", *date));
        }
        [[fallthrough]];

    case Phrase::CreatedBy:
        return fmt::format(fmt::runtime(_("Created by {creator}")), fmt::arg("creator", origin.creator));

    case Phrase::CreatedOn:
        if (auto const date = format_local_time(origin.date, "%x")) {
            return fmt::format(fmt::runtime(_("Created on {date}")), fmt::arg("date", *date));
        }
        break;

    case Phrase::Unknown:
        break;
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
        return; // `refresh()` closes the dialog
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

    if (auto const& remaining = info->remaining_time; !remaining) {
        gtr_label_set_text(*eta_lb_, mixed);
    } else if (remaining->phrase == TorrentInfo::RemainingTime::Phrase::Unknown) {
        gtr_label_set_text(*eta_lb_, unknown);
    } else {
        gtr_label_set_text(*eta_lb_, tr_format_time_left(remaining->seconds));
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

void DetailsDialog::Impl::info_page_init(Glib::RefPtr<Gtk::Builder> const& builder)
{
    comment_buffer_ = Gtk::TextBuffer::create();
    auto* tw = gtr_get_widget<Gtk::TextView>(builder, "comment_value_view");
    tw->set_buffer(comment_buffer_);
}

/****
*****
*****  PEERS TAB
*****
****/

namespace
{

using tr::app::PeerColumn;
using tr::app::PeerFlag;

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
};

PeerModelColumns const peer_cols;

// the sort column id of `column`
[[nodiscard]] constexpr int col(PeerColumn const column) noexcept
{
    return static_cast<int>(column);
}

// a sort func's argument
using SortIter = IF_GTKMM4(Gtk::TreeModel::const_iterator, Gtk::TreeModel::iterator);

// a sort func's result
[[nodiscard]] constexpr int to_sort_result(std::weak_ordering const val) noexcept
{
    if (val < 0) {
        return -1;
    }
    return val > 0 ? 1 : 0;
}

// `item` must outlive the row: the row keeps a pointer to it
void set_peer_row(Gtk::TreeModel::iterator const& iter, tr::app::PeerListItem const& item)
{
    auto const& peer = item.peer();

    auto const count_string = [](size_t const count) {
        return count > 0U ? std::to_string(count) : std::string{};
    };
    auto const speed_string = [](Speed const& speed) {
        return speed.is_zero() ? std::string{} : speed.to_string();
    };

    (*iter)[peer_cols.item] = &item;
    (*iter)[peer_cols.address] = peer.address;
    (*iter)[peer_cols.client] = std::string{ peer.client_name.sv() };
    (*iter)[peer_cols.encryption_stock_id] = peer.is_encrypted ? "lock" : "";
    (*iter)[peer_cols.progress_string] = item.progress().to_whole_string();
    (*iter)[peer_cols.upload_request_count_string] = count_string(peer.active_reqs_to_client);
    (*iter)[peer_cols.download_request_count_string] = count_string(peer.active_reqs_to_peer);
    (*iter)[peer_cols.download_rate_string] = speed_string(peer.rate_to_client);
    (*iter)[peer_cols.upload_rate_string] = speed_string(peer.rate_to_peer);
    (*iter)[peer_cols.flags] = peer.flags;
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

} // namespace

void DetailsDialog::Impl::refreshPeerList(std::vector<tr::app::Torrent const*> const& torrents)
{
    auto const& store = peer_store_;

    for (auto const* const tor : torrents) {
        for (auto const& peer : tor->peers()) {
            auto item = tr::app::PeerListItem{ *tor, peer };
            auto const key = item.key();
            peer_rows_.add_or_update(
                key,
                [&] {
                    auto row = PeerRow{ .ref = {}, .item = std::make_unique<tr::app::PeerListItem>(std::move(item)) };
                    auto const iter = store->append();
                    row.ref = Gtk::TreeRowReference{ store, store->get_path(iter) };
                    set_peer_row(iter, *row.item);
                    return row;
                },
                [&](PeerRow& row) {
                    *row.item = std::move(item);
                    set_peer_row(store->get_iter(row.ref.get_path()), *row.item);
                });
        }
    }

    // erases each row before its item goes
    peer_rows_.remove_unseen([&store](PeerRow const& row) { store->erase(store->get_iter(row.ref.get_path())); });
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

    /* most of the time there are no webseeds...
       don't waste space showing an empty list */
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
    auto const* const tor = core_->torrents().find(item->torrent_id());
    auto const name = tor != nullptr ? std::string{ std::string_view{ tor->name() } } : std::string{};

    std::ostringstream gstr;
    gstr << "<b>" << Glib::Markup::escape_text(name) << "</b>\n" << Glib::Markup::escape_text(peer.address) << "\n \n";

    auto const flags = tr::app::PeerFlags::from_string(peer.flags);
    for (auto const& [flag, letter] : tr::app::PeerFlagLetters) {
        if (flags.contains(flag)) {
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
            return c;
        }

    case PeerColumn::Flags:
        return make_text_column(_("Flags"), peer_cols.flags);

    case PeerColumn::Address:
        return make_text_column(_("Address"), peer_cols.address);

    case PeerColumn::Client:
        return make_text_column(_("Client"), peer_cols.client);
    }

    std::abort();
}

void setPeerViewColumns(Gtk::TreeView* const peer_view, tr::app::Prefs const& prefs)
{
    bool const more = prefs.get<bool>(TR_KEY_show_extra_peer_details);

    /* remove any existing columns */
    peer_view->remove_all_columns();

    for (auto const column : tr::app::PeerColumns) {
        if (more || !tr::app::is_extra_peer_column(column)) {
            auto* const c = make_peer_view_column(column);
            c->set_resizable(false);
            c->set_sort_column(col(column));
            peer_view->append_column(*c);
        }
    }

    /* the 'expander' column has a 10-pixel margin on the left
       that doesn't look quite correct in any of these columns...
       so create a non-visible column and assign it as the
       'expander column. */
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
    core_->set_pref(key, value);
    setPeerViewColumns(peer_view_, prefs_);
}

void DetailsDialog::Impl::peer_page_init(Glib::RefPtr<Gtk::Builder> const& builder)
{
    /* webseeds */

    webseed_store_ = Gtk::ListStore::create(webseed_cols);
    // GTK cannot sort a column of a C++ type by itself
    webseed_store_->set_sort_func(webseed_cols.download_rate_speed, [](SortIter const& a, SortIter const& b) {
        return to_sort_result(
            a->get_value(webseed_cols.download_rate_speed) <=> b->get_value(webseed_cols.download_rate_speed));
    });
    auto* v = gtr_get_widget<Gtk::TreeView>(builder, "webseeds_view");
    v->set_model(webseed_store_);
    setup_item_view_button_event_handling(*v, {}, [v](double view_x, double view_y) {
        return on_item_view_button_released(*v, view_x, view_y);
    });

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

    /* peers */

    peer_store_ = Gtk::ListStore::create(peer_cols);
    auto const m = Gtk::TreeModelSort::create(peer_store_);
    for (auto const column : tr::app::PeerColumns) {
        m->set_sort_func(col(column), [column](SortIter const& a, SortIter const& b) {
            auto const* const lhs = a->get_value(peer_cols.item);
            auto const* const rhs = b->get_value(peer_cols.item);
            if (lhs == nullptr || rhs == nullptr) {
                return to_sort_result(static_cast<int>(lhs != nullptr) <=> static_cast<int>(rhs != nullptr));
            }
            return to_sort_result(lhs->compare(*rhs, column));
        });
    }
    m->set_sort_column(col(tr::app::DefaultPeerSortColumn), TR_GTK_SORT_TYPE(ASCENDING));

    peer_view_->set_model(m);
    peer_view_->set_has_tooltip(true);
    peer_view_->signal_query_tooltip().connect(sigc::mem_fun(*this, &Impl::onPeerViewQueryTooltip), false);
    setup_item_view_button_event_handling(*peer_view_, {}, [this](double view_x, double view_y) {
        return on_item_view_button_released(*peer_view_, view_x, view_y);
    });

    setPeerViewColumns(peer_view_, prefs_);

    more_peer_details_check_->set_active(prefs_.get<bool>(TR_KEY_show_extra_peer_details));
    more_peer_details_check_->signal_toggled().connect(sigc::mem_fun(*this, &Impl::onMorePeerInfoToggled));
}

/****
*****
*****  TRACKER
*****
****/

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

    // hostname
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
        add(torrent_id);
        add(text);
        add(is_backup);
        add(tracker_id);
        add(favicon);
        add(was_updated);
        add(key);
    }

    Gtk::TreeModelColumn<tr_torrent_id_t> torrent_id;
    Gtk::TreeModelColumn<Glib::ustring> text;
    Gtk::TreeModelColumn<bool> is_backup;
    Gtk::TreeModelColumn<int> tracker_id;
    Gtk::TreeModelColumn<Glib::RefPtr<Gdk::Pixbuf>> favicon;
    Gtk::TreeModelColumn<bool> was_updated;
    Gtk::TreeModelColumn<std::string> key;
};

TrackerModelColumns const tracker_cols;

} // namespace

bool DetailsDialog::Impl::trackerVisibleFunc(Gtk::TreeModel::const_iterator const& iter)
{
    /* show all */
    if (all_check_->get_active()) {
        return true;
    }

    /* don't show the backups... */
    return !iter->get_value(tracker_cols.is_backup);
}

tr::app::Torrent const* DetailsDialog::Impl::tracker_list_get_current_torrent() const
{
    // if there's only one torrent in the dialog, always use it
    if (auto const* const tor = details_.single_torrent(); tor != nullptr) {
        return tor;
    }

    // otherwise, use the selected tracker's torrent
    auto const sel = tracker_view_->get_selection();
    if (auto const iter = sel->get_selected(); iter) {
        return core_->torrents().find(iter->get_value(tracker_cols.torrent_id));
    }

    return nullptr;
}

namespace
{

void favicon_ready_cb(Glib::RefPtr<Gdk::Pixbuf> const* const pixbuf, Gtk::TreeRowReference& reference)
{
    // invalid if the tracker's row was removed before the icon arrived
    if (pixbuf == nullptr || *pixbuf == nullptr || !reference.is_valid()) {
        return;
    }

    if (auto const iter = reference.get_model()->get_iter(reference.get_path()); iter) {
        (*iter)[tracker_cols.favicon] = *pixbuf;
    }
}

} // namespace

void DetailsDialog::Impl::refreshTracker(std::vector<tr::app::Torrent const*> const& torrents)
{
    std::ostringstream gstr;
    auto& hash = tracker_hash_;
    auto const& store = tracker_store_;
    bool const showScrape = scrape_check_->get_active();

    // the key to find a tracker's row
    auto const row_key = [](tr::app::Torrent const& tor, tr::app::TrackerStat const& tracker) {
        return fmt::format("{:d}\t{:d}\t{:s}", tor.id(), tracker.tier, tracker.announce.sv());
    };

    /* step 2: mark all the trackers in the list as not-updated */
    for (auto& row : store->children()) {
        row[tracker_cols.was_updated] = false;
    }

    /* step 3: add / update trackers */
    for (auto const* const tor : torrents) {
        for (auto const& tracker : tor->tracker_stats()) {
            auto const key = row_key(*tor, tracker);
            if (!hash.contains(key)) {
                // if we didn't have that row, add it
                auto const iter = store->append();
                (*iter)[tracker_cols.torrent_id] = tor->id();
                (*iter)[tracker_cols.tracker_id] = static_cast<int>(tracker.id);
                (*iter)[tracker_cols.key] = key;

                auto const p = store->get_path(iter);
                hash.try_emplace(key, Gtk::TreeRowReference(store, p));
                core_->favicon_cache().load(
                    tracker.announce.sv(),
                    [ref = Gtk::TreeRowReference(store, p)](auto const* pixbuf_refptr) mutable {
                        favicon_ready_cb(pixbuf_refptr, ref);
                    });
            }
        }
    }

    /* step 4: update the rows */
    // with several torrents, each row names its own
    auto const name_rows = std::size(torrents) > 1;
    for (auto const* const tor : torrents) {
        auto const summary_name = name_rows ? std::string_view{ tor->name() } : ""sv;
        for (auto const& tracker : tor->tracker_stats()) {
            auto const iter = store->get_iter(hash.at(row_key(*tor, tracker)).get_path());

            // update the row
            gstr.str({});
            buildTrackerSummary(gstr, summary_name, tracker, showScrape, dialog_.get_direction());
            (*iter)[tracker_cols.text] = gstr.str();
            (*iter)[tracker_cols.is_backup] = tracker.is_backup;
            (*iter)[tracker_cols.tracker_id] = static_cast<int>(tracker.id);
            (*iter)[tracker_cols.was_updated] = true;
        }
    }

    /* step 5: remove trackers that have disappeared */
    if (auto iter = store->children().begin(); iter) {
        while (iter) {
            if (iter->get_value(tracker_cols.was_updated)) {
                ++iter;
            } else {
                auto const key = iter->get_value(tracker_cols.key);
                hash.erase(key);
                iter = store->erase(iter);
            }
        }
    }

    edit_trackers_button_->set_sensitive(tracker_list_get_current_torrent() != nullptr);
}

void DetailsDialog::Impl::refreshFiles()
{
    file_list_->update();

    auto const one = details_.single_torrent() != nullptr;
    gtr_widget_set_visible(*file_list_, one);
    gtr_widget_set_visible(*file_label_, !one);
}

void DetailsDialog::Impl::onScrapeToggled()
{
    tr_quark const key = TR_KEY_show_tracker_scrapes;
    bool const value = scrape_check_->get_active();
    core_->set_pref(key, value);
    refresh();
}

void DetailsDialog::Impl::onBackupToggled()
{
    tr_quark const key = TR_KEY_show_backup_trackers;
    bool const value = all_check_->get_active();
    core_->set_pref(key, value);
    refresh();
}

namespace
{

class EditTrackersDialog : public Gtk::Dialog
{
public:
    EditTrackersDialog(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        DetailsDialog& parent,
        Glib::RefPtr<Session> const& core,
        tr::app::Torrent const& torrent);
    EditTrackersDialog(EditTrackersDialog&&) = delete;
    EditTrackersDialog(EditTrackersDialog const&) = delete;
    EditTrackersDialog& operator=(EditTrackersDialog&&) = delete;
    EditTrackersDialog& operator=(EditTrackersDialog const&) = delete;
    ~EditTrackersDialog() override = default;

    [[nodiscard]] static std::unique_ptr<EditTrackersDialog> create(
        DetailsDialog& parent,
        Glib::RefPtr<Session> const& core,
        tr::app::Torrent const& torrent);

protected:
    void on_response(int response) override;

private:
    void on_set_done(Session::Tag tag, Session::SetResult const& result);

    Glib::RefPtr<Session> const core_;
    tr_torrent_id_t const torrent_id_;
    Gtk::TextView* const urls_view_;
    Session::Tag pending_set_ = {};
    sigslot::scoped_connection set_done_tag_;
    sigslot::scoped_connection stopped_tag_;
};

EditTrackersDialog::EditTrackersDialog(
    BaseObjectType* const cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    DetailsDialog& parent,
    Glib::RefPtr<Session> const& core,
    tr::app::Torrent const& torrent)
    : Gtk::Dialog(cast_item)
    , core_(core)
    , torrent_id_(torrent.id())
    , urls_view_(gtr_get_widget<Gtk::TextView>(builder, "urls_view"))
    , set_done_tag_(core->torrent_set_done.connect_scoped(&EditTrackersDialog::on_set_done, this))
    // the torrent id names a torrent in this session only
    , stopped_tag_(core->stopped.connect_scoped([this] { gtr_window_close_now(*this); }))
{
    set_title(fmt::format(fmt::runtime(_("{torrent_name} - Edit Trackers")), fmt::arg("torrent_name", torrent.name())));
    set_transient_for(parent);

    urls_view_->get_buffer()->set_text(std::string{ torrent.tracker_list().sv() });
}

std::unique_ptr<EditTrackersDialog> EditTrackersDialog::create(
    DetailsDialog& parent,
    Glib::RefPtr<Session> const& core,
    tr::app::Torrent const& torrent)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("EditTrackersDialog.ui"));
    return std::unique_ptr<EditTrackersDialog>(
        gtr_get_widget_derived<EditTrackersDialog>(builder, "EditTrackersDialog", parent, core, torrent));
}

void EditTrackersDialog::on_response(int const response)
{
    if (response != TR_GTK_RESPONSE_TYPE(ACCEPT)) {
        close();
        return;
    }

    // stays open until the session answers, so a rejected list can be fixed
    pending_set_ = core_->set_torrents({ torrent_id_ }, TR_KEY_tracker_list, urls_view_->get_buffer()->get_text(false).raw());
    set_sensitive(false);
}

void EditTrackersDialog::on_set_done(Session::Tag const tag, Session::SetResult const& result)
{
    if (tag != pending_set_) {
        return;
    }

    pending_set_ = {};
    set_sensitive(true);

    if (!result.error) {
        close();
        return;
    }

    // Only a refusal judges the list; a network error says why the session didn't answer.
    auto const& error = *result.error;
    auto w = std::make_shared<Gtk::MessageDialog>(
        *this,
        error.is_network_error() ? _("Couldn't save the tracker list") : _("List contains invalid URLs"),
        false,
        TR_GTK_MESSAGE_TYPE(ERROR),
        TR_GTK_BUTTONS_TYPE(CLOSE),
        true);
    w->set_secondary_text(
        error.is_network_error() ? Session::error_text(error) : std::string{ _("Please correct the errors and try again.") });
    w->signal_response().connect([w](int /*response*/) mutable { w.reset(); });
    w->show();
}

} // namespace

void DetailsDialog::Impl::on_edit_trackers()
{
    if (auto const* const tor = tracker_list_get_current_torrent(); tor != nullptr) {
        auto d = std::shared_ptr<EditTrackersDialog>(EditTrackersDialog::create(dialog_, core_, *tor));
        gtr_window_on_close(*d, [d] mutable { d.reset(); });
        d->show();
    }
}

void DetailsDialog::Impl::on_tracker_list_selection_changed()
{
    int const n = tracker_view_->get_selection()->count_selected_rows();
    auto const* const tor = tracker_list_get_current_torrent();

    remove_tracker_button_->set_sensitive(n > 0);
    add_tracker_button_->set_sensitive(tor != nullptr);
    edit_trackers_button_->set_sensitive(tor != nullptr);
}

namespace
{

class AddTrackerDialog : public Gtk::Dialog
{
public:
    AddTrackerDialog(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        DetailsDialog& parent,
        Glib::RefPtr<Session> const& core,
        tr::app::Torrent const& torrent);
    AddTrackerDialog(AddTrackerDialog&&) = delete;
    AddTrackerDialog(AddTrackerDialog const&) = delete;
    AddTrackerDialog& operator=(AddTrackerDialog&&) = delete;
    AddTrackerDialog& operator=(AddTrackerDialog const&) = delete;
    ~AddTrackerDialog() override = default;

    [[nodiscard]] static std::unique_ptr<AddTrackerDialog> create(
        DetailsDialog& parent,
        Glib::RefPtr<Session> const& core,
        tr::app::Torrent const& torrent);

protected:
    void on_response(int response) override;

private:
    Glib::RefPtr<Session> const core_;
    tr_torrent_id_t const torrent_id_;
    Gtk::Entry* const url_entry_;
    sigslot::scoped_connection stopped_tag_;
};

AddTrackerDialog::AddTrackerDialog(
    BaseObjectType* const cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    DetailsDialog& parent,
    Glib::RefPtr<Session> const& core,
    tr::app::Torrent const& torrent)
    : Gtk::Dialog(cast_item)
    , core_(core)
    , torrent_id_(torrent.id())
    , url_entry_(gtr_get_widget<Gtk::Entry>(builder, "url_entry"))
    // the torrent id names a torrent in this session only
    , stopped_tag_(core->stopped.connect_scoped([this] { gtr_window_close_now(*this); }))
{
    set_title(fmt::format(fmt::runtime(_("{torrent_name} - Add Tracker")), fmt::arg("torrent_name", torrent.name())));
    set_transient_for(parent);

    auto* const accept = get_widget_for_response(TR_GTK_RESPONSE_TYPE(ACCEPT));
#if GTKMM_CHECK_VERSION(4, 0, 0)
    set_default_widget(*accept);
#else
    set_default(*accept);
#endif

    gtr_paste_clipboard_url_into_entry(*url_entry_);
}

std::unique_ptr<AddTrackerDialog> AddTrackerDialog::create(
    DetailsDialog& parent,
    Glib::RefPtr<Session> const& core,
    tr::app::Torrent const& torrent)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("AddTrackerDialog.ui"));
    return std::unique_ptr<AddTrackerDialog>(
        gtr_get_widget_derived<AddTrackerDialog>(builder, "AddTrackerDialog", parent, core, torrent));
}

void AddTrackerDialog::on_response(int response)
{
    bool destroy = true;

    if (response == TR_GTK_RESPONSE_TYPE(ACCEPT)) {
        auto const url = gtr_str_strip(url_entry_->get_text());

        if (!url.empty()) {
            if (tr_urlIsValidTracker(url.c_str())) {
                // TODO(ckerr) migrate to `TR_KEY_tracker_list`
                std::ignore = core_->set_torrents({ torrent_id_ }, TR_KEY_tracker_add, std::span{ &url.raw(), 1U });
            } else {
                gtr_unrecognized_url_dialog(*this, url);
                destroy = false;
            }
        }
    }

    if (destroy) {
        close();
    }
}

} // namespace

void DetailsDialog::Impl::on_tracker_list_add_button_clicked()
{
    if (auto const* const tor = tracker_list_get_current_torrent(); tor != nullptr) {
        auto d = std::shared_ptr<AddTrackerDialog>(AddTrackerDialog::create(dialog_, core_, *tor));
        gtr_window_on_close(*d, [d] mutable { d.reset(); });
        d->show();
    }
}

void DetailsDialog::Impl::on_tracker_list_remove_button_clicked()
{
    auto* v = tracker_view_;
    auto const sel = v->get_selection();

    if (auto const iter = sel->get_selected(); iter) {
        auto const torrent_id = iter->get_value(tracker_cols.torrent_id);
        auto const tracker_id = iter->get_value(tracker_cols.tracker_id);

        // TODO(ckerr): migrate to `TR_KEY_tracker_list`
        details_.set_torrents({ torrent_id }, TR_KEY_tracker_remove, std::array{ tracker_id });
    }
}

void DetailsDialog::Impl::tracker_page_init(Glib::RefPtr<Gtk::Builder> const& /*builder*/)
{
    int const pad = (GUI_PAD + GUI_PAD_BIG) / 2;

    tracker_store_ = Gtk::ListStore::create(tracker_cols);

    trackers_filtered_ = Gtk::TreeModelFilter::create(tracker_store_);
    trackers_filtered_->set_visible_func(sigc::mem_fun(*this, &Impl::trackerVisibleFunc));

    tracker_view_->set_model(trackers_filtered_);
    setup_item_view_button_event_handling(
        *tracker_view_,
        [this](guint /*button*/, TrGdkModifierType /*state*/, double view_x, double view_y, bool context_menu_requested) {
            return on_item_view_button_pressed(*tracker_view_, view_x, view_y, context_menu_requested);
        },
        [this](double view_x, double view_y) { return on_item_view_button_released(*tracker_view_, view_x, view_y); });

    auto const sel = tracker_view_->get_selection();
    sel->signal_changed().connect(sigc::mem_fun(*this, &Impl::on_tracker_list_selection_changed));

    auto* c = Gtk::make_managed<Gtk::TreeViewColumn>();
    c->set_title(_("Trackers"));
    tracker_view_->append_column(*c);

    {
        auto* r = Gtk::make_managed<Gtk::CellRendererPixbuf>();
        r->property_width() = 20 + (GUI_PAD_SMALL * 2);
        r->property_xpad() = GUI_PAD_SMALL;
        r->property_ypad() = pad;
        r->property_yalign() = 0.0F;
        c->pack_start(*r, false);
        c->add_attribute(r->property_pixbuf(), tracker_cols.favicon);
    }

    {
        auto* r = Gtk::make_managed<Gtk::CellRendererText>();
        r->property_ellipsize() = TR_PANGO_ELLIPSIZE_MODE(END);
        r->property_xpad() = GUI_PAD_SMALL;
        r->property_ypad() = pad;
        c->pack_start(*r, true);
        c->add_attribute(r->property_markup(), tracker_cols.text);
    }

    add_tracker_button_->signal_clicked().connect(sigc::mem_fun(*this, &Impl::on_tracker_list_add_button_clicked));
    edit_trackers_button_->signal_clicked().connect(sigc::mem_fun(*this, &Impl::on_edit_trackers));
    remove_tracker_button_->signal_clicked().connect(sigc::mem_fun(*this, &Impl::on_tracker_list_remove_button_clicked));

    scrape_check_->set_active(prefs_.get<bool>(TR_KEY_show_tracker_scrapes));
    scrape_check_->signal_toggled().connect(sigc::mem_fun(*this, &Impl::onScrapeToggled));

    all_check_->set_active(prefs_.get<bool>(TR_KEY_show_backup_trackers));
    all_check_->signal_toggled().connect(sigc::mem_fun(*this, &Impl::onBackupToggled));
}

/****
*****  DIALOG
****/

void DetailsDialog::Impl::refresh(tr::app::TorrentFieldSet const& fields)
{
    using tr::app::Torrent;

    auto const torrents = details_.torrents();

    // closing destroys this
    if (std::empty(torrents)) {
        dialog_.response(TR_GTK_RESPONSE_TYPE(CLOSE));
        return;
    }

    if ((fields & Torrent::fields<TR_KEY_name>()).any()) {
        refreshTitle(torrents);
    }
    if ((fields & tr::app::TorrentInfo::Fields).any()) {
        refreshInfo(torrents);
    }
    if ((fields & Torrent::fields<TR_KEY_peers, TR_KEY_webseeds_ex>()).any()) {
        refreshPeers(torrents);
    }
    if ((fields & Torrent::fields<TR_KEY_tracker_stats>()).any()) {
        refreshTracker(torrents);
    }
    if ((fields & Torrent::fields<TR_KEY_files>()).any()) {
        refreshFiles();
    }
    if ((fields & tr::app::TorrentOptions::Fields).any()) {
        refreshOptions();
    }
}

void DetailsDialog::Impl::on_details_window_size_allocated()
{
    int w = 0;
    int h = 0;
#if GTKMM_CHECK_VERSION(4, 0, 0)
    dialog_.get_default_size(w, h);
#else
    dialog_.get_size(w, h);
#endif
    prefs_.set(TR_KEY_details_window_width, w);
    prefs_.set(TR_KEY_details_window_height, h);
}

std::unique_ptr<DetailsDialog> DetailsDialog::create(
    Gtk::Window& parent,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs& prefs)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("DetailsDialog.ui"));
    return std::unique_ptr<DetailsDialog>(gtr_get_widget_derived<DetailsDialog>(builder, "DetailsDialog", parent, core, prefs));
}

DetailsDialog::DetailsDialog(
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

DetailsDialog::~DetailsDialog() = default;

DetailsDialog::Impl::Impl(
    DetailsDialog& dialog,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs& prefs)
    : dialog_(dialog)
    , core_(core)
    , prefs_(prefs)
    , honor_limits_check_(gtr_get_widget<Gtk::CheckButton>(builder, "honor_limits_check"))
    , up_limited_check_(gtr_get_widget<Gtk::CheckButton>(builder, "upload_limit_check"))
    , up_limit_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "upload_limit_spin"),
          tr::app::SpeedLimitRange,
          5,
          details_,
          TR_KEY_upload_limit)
    , down_limited_check_(gtr_get_widget<Gtk::CheckButton>(builder, "download_limit_check"))
    , down_limit_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "download_limit_spin"),
          tr::app::SpeedLimitRange,
          5,
          details_,
          TR_KEY_download_limit)
    , bandwidth_combo_(gtr_get_widget<Gtk::ComboBox>(builder, "priority_combo"))
    , ratio_combo_(gtr_get_widget<Gtk::ComboBox>(builder, "ratio_limit_combo"))
    , ratio_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "ratio_limit_spin"),
          tr::app::SeedRatioLimitRange,
          .05,
          details_,
          TR_KEY_seed_ratio_limit)
    , idle_combo_(gtr_get_widget<Gtk::ComboBox>(builder, "idle_limit_combo"))
    , idle_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "idle_limit_spin"),
          tr::app::SeedIdleLimitRange,
          5,
          details_,
          TR_KEY_seed_idle_limit)
    , max_peers_spin_(
          *gtr_get_widget<Gtk::SpinButton>(builder, "max_peers_spin"),
          tr::app::PeerLimitRange,
          5,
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
    , add_tracker_button_(gtr_get_widget<Gtk::Button>(builder, "add_tracker_button"))
    , edit_trackers_button_(gtr_get_widget<Gtk::Button>(builder, "edit_tracker_button"))
    , remove_tracker_button_(gtr_get_widget<Gtk::Button>(builder, "remove_tracker_button"))
    , tracker_view_(gtr_get_widget<Gtk::TreeView>(builder, "trackers_view"))
    , scrape_check_(gtr_get_widget<Gtk::CheckButton>(builder, "more_tracker_details_check"))
    , all_check_(gtr_get_widget<Gtk::CheckButton>(builder, "backup_trackers_check"))
    , file_list_(gtr_get_widget_derived<FileList>(builder, "files_view_scroll", "files_view", core, &details_))
    , file_label_(gtr_get_widget<Gtk::Label>(builder, "files_label"))
{
    /* return saved window size */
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

    // Closing destroys the dialog, this Impl before its widgets, so take the focus
    // off a spin while this lives: a spin commits typed text on focus-out.
    gtr_window_on_close(dialog_, [this] { dialog_.unset_focus(); });

    info_page_init(builder);
    peer_page_init(builder);
    tracker_page_init(builder);
    options_page_init(builder);

    details_changed_tag_ = details_.changed.connect_scoped(&Impl::refresh, this);

    auto* const n = gtr_get_widget<Gtk::Notebook>(builder, "dialog_pages");
    n->set_current_page(static_cast<int>(last_page_));
    n->signal_switch_page().connect([](Gtk::Widget* /*page*/, guint page_number) { last_page_ = page_number; });
}

void DetailsDialog::set_torrents(std::vector<tr_torrent_id_t> const& ids)
{
    impl_->set_torrents(ids);
}

void DetailsDialog::refresh()
{
    impl_->refresh();
}

void DetailsDialog::Impl::set_torrents(std::vector<tr_torrent_id_t> const& ids)
{
    details_.set_ids(ids);
    refresh();
}

void DetailsDialog::Impl::refreshTitle(std::vector<tr::app::Torrent const*> const& torrents)
{
    auto title = Glib::ustring{};

    if (std::size(torrents) == 1U) {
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
