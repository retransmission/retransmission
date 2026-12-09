// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Torrent.h"

#include "DynamicPropertyStore.h"
#include "IconCache.h"
#include "Utils.h"

#include <libtransmission-app/torrent-icon.h>
#include <libtransmission-app/torrent-status.h>
#include <libtransmission-app/transfer-stats.h>

#include <libtransmission/values.h>

#include <glibmm/i18n.h>
#include <glibmm/value.h>

#include <fmt/format.h>

#include <array>
#include <memory>
#include <utility>

using Shared = tr::app::Torrent;

namespace
{

template<typename T>
Glib::Value<T>& column_value_cast(Glib::ValueBase& value, Gtk::TreeModelColumn<T> const& /*column*/)
{
    return static_cast<Glib::Value<T>&>(value);
}

[[nodiscard]] std::string get_time_left_text(Shared const& tor)
{
    if (tor.has_eta()) {
        return tr_format_time_left(tor.eta());
    }

    return _("Remaining time unknown");
}

[[nodiscard]] std::string get_transfer_text(Shared const& tor)
{
    switch (tr::app::transfer_indicator(tor)) {
    case tr::app::TransferIndicator::Speeds:
        return tr::app::speeds_text(tor.download_speed(), tor.upload_speed());

    case tr::app::TransferIndicator::SpeedUp:
        return tr::app::speed_up_text(tor.upload_speed());

    case tr::app::TransferIndicator::Stalled:
        return _("Stalled");

    case tr::app::TransferIndicator::None:
        break;
    }

    return {};
}

[[nodiscard]] Glib::ustring get_progress_text(tr::app::TorrentProgress const& progress)
{
    using Phrase = tr::app::TorrentProgress::Phrase;

    switch (progress.phrase) {
    case Phrase::Metadata:
        return fmt::format(
            // xgettext:no-c-format
            fmt::runtime(_("Magnetized torrent - retrieving metadata ({percent_done}%)")),
            fmt::arg("percent_done", progress.percent.to_string()));

    case Phrase::Downloading:
        // 50 MB of 200 MB (25%)
        return fmt::format(
            fmt::runtime(_("{current_size} of {complete_size} ({percent_done}%)")),
            fmt::arg("current_size", tr_strlsize(progress.have)),
            fmt::arg("complete_size", tr_strlsize(progress.size)),
            fmt::arg("percent_done", progress.percent.to_string()));

    case Phrase::PartialSeedWithGoal:
        // 50 MB of 200 MB (25%), uploaded 30 MB (Ratio: X%, Goal: Y%)
        return fmt::format(
            // xgettext:no-c-format
            fmt::runtime(_(
                "{current_size} of {complete_size} ({percent_complete}%), uploaded {uploaded_size} (Ratio: {ratio}, Goal: {seed_ratio})")),
            fmt::arg("current_size", tr_strlsize(progress.have)),
            fmt::arg("complete_size", tr_strlsize(progress.size)),
            fmt::arg("percent_complete", progress.percent.to_string()),
            fmt::arg("uploaded_size", tr_strlsize(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()),
            fmt::arg("seed_ratio", progress.seed_ratio.to_string()));

    case Phrase::PartialSeed:
        return fmt::format(
            // xgettext:no-c-format
            fmt::runtime(
                _("{current_size} of {complete_size} ({percent_complete}%), uploaded {uploaded_size} (Ratio: {ratio})")),
            fmt::arg("current_size", tr_strlsize(progress.have)),
            fmt::arg("complete_size", tr_strlsize(progress.size)),
            fmt::arg("percent_complete", progress.percent.to_string()),
            fmt::arg("uploaded_size", tr_strlsize(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()));

    case Phrase::SeedWithGoal:
        return fmt::format(
            fmt::runtime(_("{complete_size}, uploaded {uploaded_size} (Ratio: {ratio}, Goal: {seed_ratio})")),
            fmt::arg("complete_size", tr_strlsize(progress.size)),
            fmt::arg("uploaded_size", tr_strlsize(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()),
            fmt::arg("seed_ratio", progress.seed_ratio.to_string()));

    case Phrase::Seed:
        return fmt::format(
            fmt::runtime(_("{complete_size}, uploaded {uploaded_size} (Ratio: {ratio})")),
            fmt::arg("complete_size", tr_strlsize(progress.size)),
            fmt::arg("uploaded_size", tr_strlsize(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()));
    }

    return {};
}

[[nodiscard]] Glib::ustring get_part_text(tr::app::RowPart const part, Shared const& tor)
{
    switch (part) {
    case tr::app::RowPart::Status:
        return Torrent::get_status_text(tr::app::torrent_status(tor));

    case tr::app::RowPart::CompactStatus:
        return Torrent::get_status_text(tr::app::compact_torrent_status(tor));

    case tr::app::RowPart::Progress:
        return get_progress_text(tr::app::torrent_progress(tor));

    case tr::app::RowPart::Transfer:
        return get_transfer_text(tor);

    case tr::app::RowPart::TimeLeft:
        return get_time_left_text(tor);
    }

    return {};
}

// a row's line: its parts' texts, separated by " - "
[[nodiscard]] Glib::ustring get_line_text(tr::app::RowParts const& parts, Shared const& tor)
{
    auto text = Glib::ustring{};

    for (auto const part : parts) {
        if (!text.empty()) {
            text += " - ";
        }

        text += get_part_text(part, tor);
    }

    return text;
}

} // namespace

Torrent::Columns::Columns()
{
    add(self);
    add(name_collated);
}

class Torrent::Impl
{
public:
    // NOLINTNEXTLINE(performance-enum-size): must be guint to match glib API
    enum class Property : guint {
        ICON = 1,
        NAME,
        PERCENT_DONE,
        PERCENT_DONE_TEXT,
        SHORT_STATUS,
        LONG_PROGRESS,
        LONG_STATUS,
        SENSITIVE,
        CSS_CLASSES,

        N_PROPS
    };

    using PropertyStore = DynamicPropertyStore<Torrent, Property>;

    Impl(Torrent& torrent, Shared const& shared);

    [[nodiscard]] Shared const& shared() const noexcept
    {
        return *shared_;
    }

    [[nodiscard]] tr::app::RowLook look() const
    {
        return tr::app::row_look(shared());
    }

    [[nodiscard]] Glib::ustring const& name_collated() const noexcept
    {
        return name_collated_;
    }

    [[nodiscard]] std::string const& name_collate_key() const noexcept
    {
        return name_collate_key_;
    }

    void update(Fields const& fields);
    void detach();

    void get_value(int column, Glib::ValueBase& value) const;

    [[nodiscard]] Glib::RefPtr<TorrentIconType> get_icon() const;
    [[nodiscard]] Glib::ustring get_short_status_text() const;
    [[nodiscard]] Glib::ustring get_long_progress_text() const;
    [[nodiscard]] Glib::ustring get_long_status_text() const;
    [[nodiscard]] std::vector<Glib::ustring> get_css_classes() const;

    static void class_init(void* cls, void* user_data);

private:
    void update_names();
    void notify_property_changes(Fields const& fields) const;

    Torrent& torrent_;
    Shared const* shared_;
    std::unique_ptr<Shared const> detached_; // set by `detach()`

    Glib::ustring name_collated_;
    std::string name_collate_key_;
};

Torrent::Impl::Impl(Torrent& torrent, Shared const& shared)
    : torrent_{ torrent }
    , shared_{ &shared }
{
    update_names();
}

void Torrent::Impl::update(Fields const& fields)
{
    if ((fields & NameFields).any()) {
        update_names();
    }

    notify_property_changes(fields);
}

void Torrent::Impl::detach()
{
    if (!detached_) {
        detached_ = std::make_unique<Shared const>(*shared_);
        shared_ = detached_.get();
    }
}

void Torrent::Impl::update_names()
{
    auto const lowercase_name = Glib::ustring{ shared().name() }.lowercase();
    name_collated_ = fmt::format("{}\t{}", lowercase_name, shared().hash_string().sv());

    // the name alone: collation can ignore the tab, which would let the hash decide between "a" and "ab"
    name_collate_key_ = lowercase_name.collate_key();
}

void Torrent::Impl::notify_property_changes(Fields const& fields) const
{
    static auto constexpr PropertiesFields = std::to_array<std::pair<Property, Fields>>({
        { Property::ICON, tr::app::TorrentIconFields },
        { Property::NAME, Shared::fields<TR_KEY_name>() },
        { Property::PERCENT_DONE, tr::app::RowBarFields },
        { Property::PERCENT_DONE_TEXT, tr::app::RowBarFields },
        { Property::SHORT_STATUS, tr::app::CompactLineFields },
        { Property::LONG_PROGRESS, tr::app::ProgressLineFields },
        { Property::LONG_STATUS, tr::app::StatusLineFields },
        { Property::SENSITIVE, tr::app::RowDimmedFields },
        { Property::CSS_CLASSES, tr::app::RowToneFields | tr::app::RowErrorFields },
    });
    static_assert(std::size(PropertiesFields) == PropertyStore::PropertyCount - 1);

#if GTKMM_CHECK_VERSION(4, 0, 0)

    auto& properties = PropertyStore::get();

    for (auto const& [property, property_fields] : PropertiesFields) {
        if ((fields & property_fields).any()) {
            properties.notify_changed(torrent_, property);
        }
    }

#else

    static auto constexpr AnyPropertyFields = [] {
        auto ret = Fields{};
        for (auto const& [property, property_fields] : PropertiesFields) {
            ret |= property_fields;
        }
        return ret;
    }();

    // Reduce redraws by emitting non-detailed signal once for all changes
    if ((fields & AnyPropertyFields).any()) {
        gtr_object_notify_emit(torrent_);
    }

#endif
}

void Torrent::Impl::get_value(int column, Glib::ValueBase& value) const
{
    static auto const& columns = get_columns();

    if (column == columns.self.index()) {
        column_value_cast(value, columns.self).set(&torrent_);
    } else if (column == columns.name_collated.index()) {
        column_value_cast(value, columns.name_collated).set(name_collated_);
    }
}

Glib::RefPtr<TorrentIconType> Torrent::Impl::get_icon() const
{
    auto const& tor = shared();
    return tr::app::shows_magnet_icon(tor) ? gtr_get_magnet_icon() :
                                             gtr_get_torrent_icon(tor.primary_mime_type().sv(), tor.is_folder());
}

Glib::ustring Torrent::Impl::get_short_status_text() const
{
    return get_line_text(tr::app::compact_line(shared()), shared());
}

Glib::ustring Torrent::Impl::get_long_progress_text() const
{
    return get_line_text(tr::app::progress_line(shared()), shared());
}

Glib::ustring Torrent::Impl::get_long_status_text() const
{
    return get_line_text(tr::app::status_line(shared()), shared());
}

std::vector<Glib::ustring> Torrent::Impl::get_css_classes() const
{
    auto const look = this->look();
    auto result = std::vector<Glib::ustring>({ Torrent::get_tone_names(look.tone).css_class });

    if (look.error) {
        result.emplace_back("tr-error");
    }

    return result;
}

void Torrent::Impl::class_init(void* cls, void* /*user_data*/)
{
    PropertyStore::get().install(
        G_OBJECT_CLASS(cls),
        {
            { Property::ICON, "icon", "Icon", "Icon for the torrent's likely contents", &Torrent::get_icon },
            { Property::NAME, "name", "Name", "Torrent name / title", &Torrent::get_name },
            { Property::PERCENT_DONE,
              "percent-done",
              "Percent done",
              "Percent done (0..1) for current activity (leeching or seeding)",
              &Torrent::get_percent_done_fraction },
            { Property::PERCENT_DONE_TEXT,
              "percent-done-text",
              "Percent done text",
              "Percent done label for the progress bar in compact view mode",
              &Torrent::get_percent_done_text },
            { Property::SHORT_STATUS,
              "short-status",
              "Short status",
              "Status text displayed in compact view mode",
              &Torrent::get_short_status_text },
            { Property::LONG_PROGRESS,
              "long-progress",
              "Long progress",
              "Progress text displayed in full view mode",
              &Torrent::get_long_progress_text },
            { Property::LONG_STATUS,
              "long-status",
              "Long status",
              "Status text displayed in full view mode",
              &Torrent::get_long_status_text },
            { Property::SENSITIVE,
              "sensitive",
              "Sensitive",
              "Visual sensitivity of the view item, unrelated to activation possibility",
              &Torrent::get_sensitive },
            { Property::CSS_CLASSES,
              "css-classes",
              "CSS classes",
              "CSS class names used for styling view items",
              &Torrent::get_css_classes },
        });
}

Glib::ustring Torrent::get_status_text(tr::app::TorrentStatus const& status)
{
    using Phrase = tr::app::TorrentStatus::Phrase;

    auto const active_count = status.active_count;
    auto const connected_count = status.connected_count;

    switch (status.phrase) {
    case Phrase::Paused:
        return _("Paused");

    case Phrase::SeedingComplete:
        return _("Seeding complete");

    case Phrase::QueuedToVerify:
        return _("Queued for verification");

    case Phrase::QueuedToDownload:
        return _("Queued for download");

    case Phrase::QueuedToSeed:
        return _("Queued for seeding");

    case Phrase::VerifyingProgress:
        return fmt::format(
            // xgettext:no-c-format
            fmt::runtime(_("Verifying local data ({percent_done}% tested)")),
            fmt::arg("percent_done", status.percent.to_string()));

    case Phrase::Verifying:
        return _("Verifying local data");

    case Phrase::Downloading:
        return C_("Verb", "Downloading");

    case Phrase::Seeding:
        return C_("Verb", "Seeding");

    case Phrase::DownloadingMetadata:
        return fmt::format(
            fmt::runtime(ngettext(
                // xgettext:no-c-format
                "Downloading metadata from {active_count:L} connected peer ({percent_done}% done)",
                "Downloading metadata from {active_count:L} connected peers ({percent_done}% done)",
                static_cast<unsigned long>(status.plural_count()))),
            fmt::arg("active_count", active_count),
            fmt::arg("percent_done", status.percent.to_string()));

    case Phrase::DownloadingFromPeers:
        return fmt::format(
            fmt::runtime(ngettext(
                "Downloading from {active_count:L} of {connected_count:L} connected peer",
                "Downloading from {active_count:L} of {connected_count:L} connected peers",
                static_cast<unsigned long>(status.plural_count()))),
            fmt::arg("active_count", active_count),
            fmt::arg("connected_count", connected_count));

    case Phrase::DownloadingFromWebseeds:
        return fmt::format(
            fmt::runtime(ngettext(
                "Downloading from {active_count:L} webseed",
                "Downloading from {active_count:L} webseeds",
                static_cast<unsigned long>(status.plural_count()))),
            fmt::arg("active_count", active_count));

    case Phrase::DownloadingFromPeersAndWebseeds:
        return fmt::format(
            fmt::runtime(ngettext(
                "Downloading from {active_count:L} of {connected_count:L} connected peer and webseed",
                "Downloading from {active_count:L} of {connected_count:L} connected peers and webseeds",
                static_cast<unsigned long>(status.plural_count()))),
            fmt::arg("active_count", active_count),
            fmt::arg("connected_count", connected_count));

    case Phrase::SeedingToPeers:
        return fmt::format(
            fmt::runtime(ngettext(
                "Seeding to {active_count:L} of {connected_count:L} connected peer",
                "Seeding to {active_count:L} of {connected_count:L} connected peers",
                static_cast<unsigned long>(status.plural_count()))),
            fmt::arg("active_count", active_count),
            fmt::arg("connected_count", connected_count));

    case Phrase::Ratio:
        return fmt::format(fmt::runtime(_("Ratio: {ratio}")), fmt::arg("ratio", status.ratio.to_string()));

    case Phrase::TrackerWarning:
        return fmt::format(fmt::runtime(_("Tracker warning: '{warning}'")), fmt::arg("warning", status.message));

    case Phrase::TrackerError:
        return fmt::format(fmt::runtime(_("Tracker error: '{error}'")), fmt::arg("error", status.message));

    case Phrase::LocalError:
        return fmt::format(fmt::runtime(_("Local error: '{error}'")), fmt::arg("error", status.message));
    }

    return {};
}

Torrent::Torrent()
    : Glib::ObjectBase(typeid(Torrent))
    , ExtraClassInit(&Impl::class_init)
{
}

Torrent::Torrent(Shared const& torrent)
    : Glib::ObjectBase(typeid(Torrent))
    , ExtraClassInit(&Impl::class_init)
    , impl_(std::make_unique<Impl>(*this, torrent))
{
}

Shared const& Torrent::get_shared() const noexcept
{
    return impl_->shared();
}

tr_torrent_id_t Torrent::get_id() const noexcept
{
    return impl_->shared().id();
}

Glib::ustring Torrent::get_name() const
{
    return Glib::ustring{ impl_->shared().name() };
}

Glib::ustring const& Torrent::get_name_collated() const noexcept
{
    return impl_->name_collated();
}

std::string const& Torrent::get_name_collate_key() const noexcept
{
    return impl_->name_collate_key();
}

Glib::RefPtr<TorrentIconType> Torrent::get_icon() const
{
    return impl_->get_icon();
}

float Torrent::get_percent_done_fraction() const
{
    return static_cast<float>(impl_->look().bar.to_fraction());
}

Glib::ustring Torrent::get_percent_done_text() const
{
    return fmt::format(fmt::runtime(_("{percent}%")), fmt::arg("percent", impl_->look().bar.to_whole_string()));
}

Glib::ustring Torrent::get_short_status_text() const
{
    return impl_->get_short_status_text();
}

Glib::ustring Torrent::get_long_progress_text() const
{
    return impl_->get_long_progress_text();
}

Glib::ustring Torrent::get_long_status_text() const
{
    return impl_->get_long_status_text();
}

bool Torrent::get_sensitive() const
{
    return !impl_->look().dimmed;
}

std::vector<Glib::ustring> Torrent::get_css_classes() const
{
    return impl_->get_css_classes();
}

void Torrent::update(Fields const& fields)
{
    impl_->update(fields);
}

void Torrent::detach()
{
    impl_->detach();
}

Glib::RefPtr<Torrent> Torrent::create(Shared const& torrent)
{
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    return Glib::make_refptr_for_instance(new Torrent(torrent));
}

Torrent::ToneNames const& Torrent::get_tone_names(tr::app::RowLook::Tone const tone)
{
    using Tone = tr::app::RowLook::Tone;

    static auto const down = ToneNames{ .css_class = "tr-transfer-down", .color = "tr_transfer_down_color" };
    static auto const up = ToneNames{ .css_class = "tr-transfer-up", .color = "tr_transfer_up_color" };
    static auto const idle = ToneNames{ .css_class = "tr-transfer-idle", .color = "tr_transfer_idle_color" };

    switch (tone) {
    case Tone::Downloading:
        return down;

    case Tone::Seeding:
        return up;

    case Tone::Idle:
        break;
    }

    return idle;
}

Torrent::Columns const& Torrent::get_columns()
{
    static Columns const columns;
    return columns;
}

int Torrent::get_item_id(Glib::RefPtr<Glib::ObjectBase const> const& item)
{
    if (auto const torrent = gtr_ptr_dynamic_cast<Torrent const>(item); torrent != nullptr) {
        return torrent->get_id();
    }

    return 0;
}

void Torrent::get_item_value(Glib::RefPtr<Glib::ObjectBase const> const& item, int column, Glib::ValueBase& value)
{
    if (auto const torrent = gtr_ptr_dynamic_cast<Torrent const>(item); torrent != nullptr) {
        torrent->impl_->get_value(column, value);
    }
}
