// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "TorrentDelegate.h"

#include <algorithm>
#include <utility>

#include <QtCore/QModelIndex>
#include <QtCore/QRect>

#include <QtGui/QColor>
#include <QtGui/QFont>
#include <QtGui/QFontMetrics>
#include <QtGui/QIcon>
#include <QtGui/QPainter>

#include <QtWidgets/QApplication>
#include <QtWidgets/QStyleOptionProgressBar>

#include <libtransmission/values.h>

#include <libtransmission-app/torrent-icon.h>
#include <libtransmission-app/torrent-status.h>
#include <libtransmission-app/torrent.h>
#include <libtransmission-app/transfer-stats.h>

#include "Formatter.h"
#include "StyleHelper.h"
#include "TorrentModel.h"
#include "TrFormat.h"
#include "Utils.h"

using tr::app::RowLook;
using tr::app::Torrent;
using tr::app::TorrentProgress;
using tr::app::TorrentStatus;

namespace
{
constexpr auto Margin = QSize{ 4, 4 };
constexpr auto GuiPad = 6;
constexpr auto FullBarHeight = 12;
constexpr auto CompactBarWidth = 50;
constexpr auto CompactBarHeight = 16;

struct BarColors {
    QColor fill;
    QColor back;
};

[[nodiscard]] BarColors const& barColors(RowLook::Tone const tone)
{
    static auto const Blue = BarColors{ .fill = QColor{ "steelblue" }, .back = QColor{ "lightgrey" } };
    static auto const Green = BarColors{ .fill = QColor{ "forestgreen" }, .back = QColor{ "darkseagreen" } };
    static auto const Silver = BarColors{ .fill = QColor{ "silver" }, .back = QColor{ "grey" } };

    switch (tone) {
    case RowLook::Tone::Downloading:
        return Blue;

    case RowLook::Tone::Seeding:
        return Green;

    case RowLook::Tone::Idle:
        break;
    }

    return Silver;
}

// how a row paints, from its torrent's look and the view's state
struct PaintState {
    QIcon::Mode icon_mode = QIcon::Normal;
    QIcon::State icon_state = QIcon::On;
    QIcon emblem; // the error emblem, or null
    QIcon::Mode emblem_mode = QIcon::Normal;
    QColor text_color;
    QStyleOptionProgressBar bar; // all but its rect and label

    void paintIcon(QPainter& painter, QIcon const& icon, QRect const& icon_rect) const
    {
        icon.paint(&painter, icon_rect, Qt::AlignCenter, icon_mode, icon_state);

        if (!emblem.isNull()) {
            auto const emblem_rect = QStyle::alignedRect(
                bar.direction,
                Qt::AlignRight | Qt::AlignBottom,
                emblem.actualSize(icon_rect.size() * tr::app::ErrorEmblemScale, QIcon::Normal, QIcon::On),
                icon_rect);
            emblem.paint(&painter, emblem_rect, Qt::AlignCenter, emblem_mode, icon_state);
        }
    }
};

// Fills a selected row's background, and returns how the rest of the row paints.
[[nodiscard]] PaintState beginPaint(
    QPainter& painter,
    QStyleOptionViewItem const& option,
    RowLook const& look,
    QIcon const& warning_emblem)
{
    bool const is_item_selected = (option.state & QStyle::State_Selected) != 0;
    bool const is_item_enabled = (option.state & QStyle::State_Enabled) != 0;
    bool const is_item_active = (option.state & QStyle::State_Active) != 0;
    bool const is_dimmed = look.dimmed || !is_item_enabled;
    auto const color_group = is_item_active ? QPalette::Normal : QPalette::Inactive;

    if (is_item_selected) {
        painter.fillRect(
            option.rect,
            option.palette.brush(is_item_enabled ? color_group : QPalette::Disabled, QPalette::Highlight));
    }

    auto state = PaintState{};
    state.icon_mode = look.dimmed ? QIcon::Disabled : StyleHelper::getIconMode(option.state);
    state.icon_state = look.dimmed ? QIcon::Off : QIcon::On;

    if (look.error) {
        state.emblem = warning_emblem;
        // Native icons draw QIcon::Selected in the active HighlightedText, which inactive selections don't use.
        state.emblem_mode = is_item_selected && is_item_active ? QIcon::Selected : QIcon::Normal;
    }

    auto const color_role = is_item_selected ? QPalette::HighlightedText : QPalette::Text;
    auto const dim = [is_dimmed](QColor const& color) {
        return is_dimmed ? Utils::getFadedColor(color) : color;
    };

    state.text_color = dim(
        look.error && !is_item_selected ? QColor{ Qt::GlobalColor::red } : option.palette.color(color_group, color_role));

    auto const& colors = barColors(look.tone);
    auto const back = dim(colors.back);
    state.bar.palette.setBrush(QPalette::Highlight, dim(colors.fill));
    state.bar.palette.setColor(QPalette::Base, back);
    state.bar.palette.setColor(QPalette::Window, back);
    if (is_dimmed) {
        state.bar.palette.setColor(QPalette::WindowText, dim(state.bar.palette.color(QPalette::WindowText)));
    }
    state.bar.direction = option.direction;
    state.bar.maximum = 1000;
    state.bar.progress = static_cast<int>(look.bar.to_fraction() * state.bar.maximum);

    return state;
}

// draws one line of text, elided to fit `rect`
void drawLine(QPainter& painter, QFont const& font, QRect const& rect, QString const& text)
{
    painter.setFont(font);
    // A name or a tracker's message can hold a newline, or a script whose glyphs are taller than the font's lines.
    painter.drawText(
        rect,
        Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine | Qt::TextDontClip,
        painter.fontMetrics().elidedText(text, Qt::ElideRight, rect.width()));
}

// where a full row's parts go, which depends on its font metrics but not on its text
struct FullLayout {
    FullLayout(
        int icon_size,
        int name_height,
        int small_height,
        Qt::LayoutDirection direction,
        QPoint const& top_left,
        int width)
    {
        auto base_rect = QRect{ top_left, QSize{ width, 0 } };
        Utils::narrowRect(base_rect, icon_size + GuiPad, 0, direction);

        name_rect = base_rect.adjusted(0, 0, 0, name_height);
        progress_rect = name_rect.adjusted(0, name_rect.height() + 1, 0, small_height + 1);
        bar_rect = progress_rect.adjusted(0, progress_rect.height() + 1, 0, FullBarHeight + 1);
        status_rect = bar_rect.adjusted(0, bar_rect.height() + 1, 0, small_height + 1);
        icon_rect = QStyle::alignedRect(
            direction,
            Qt::AlignLeft | Qt::AlignVCenter,
            QSize{ icon_size, icon_size },
            QRect{ top_left, QSize{ width, status_rect.bottom() - name_rect.top() } });
    }

    [[nodiscard]] int height() const
    {
        return (icon_rect | name_rect | status_rect).height();
    }

    QRect icon_rect;
    QRect name_rect;
    QRect progress_rect;
    QRect bar_rect;
    QRect status_rect;
};

} // namespace

TorrentDelegate::TorrentDelegate(QObject* parent)
    : QStyledItemDelegate{ parent }
{
}

void TorrentDelegate::setCompact(bool const compact)
{
    compact_ = compact;
    metrics_.reset();
}

QString TorrentDelegate::statusText(TorrentStatus const& status)
{
    switch (status.phrase) {
    case TorrentStatus::Phrase::Paused:
        return tr("Paused");

    case TorrentStatus::Phrase::SeedingComplete:
        return tr("Seeding complete");

    case TorrentStatus::Phrase::QueuedToVerify:
        return tr("Queued for verification");

    case TorrentStatus::Phrase::QueuedToDownload:
        return tr("Queued for download");

    case TorrentStatus::Phrase::QueuedToSeed:
        return tr("Queued for seeding");

    case TorrentStatus::Phrase::VerifyingProgress:
        return TR_FORMAT("Verifying local data ({percent_done}% tested)", fmt::arg("percent_done", status.percent.to_string()));

    case TorrentStatus::Phrase::Verifying:
        return tr("Verifying local data");

    case TorrentStatus::Phrase::Downloading:
        return tr("Downloading");

    case TorrentStatus::Phrase::Seeding:
        return tr("Seeding");

    case TorrentStatus::Phrase::DownloadingMetadata:
        return TR_FORMAT_N(
            "Downloading metadata from {active_count:L} connected peer(s) ({percent_done}% done)",
            status.plural_count(),
            fmt::arg("active_count", status.active_count),
            fmt::arg("percent_done", status.percent.to_string()));

    case TorrentStatus::Phrase::DownloadingFromPeers:
        return TR_FORMAT_N(
            "Downloading from {active_count:L} of {connected_count:L} connected peer(s)",
            status.plural_count(),
            fmt::arg("active_count", status.active_count),
            fmt::arg("connected_count", status.connected_count));

    case TorrentStatus::Phrase::DownloadingFromWebseeds:
        return TR_FORMAT_N(
            "Downloading from {active_count:L} webseed(s)",
            status.plural_count(),
            fmt::arg("active_count", status.active_count));

    case TorrentStatus::Phrase::DownloadingFromPeersAndWebseeds:
        return TR_FORMAT_N(
            "Downloading from {active_count:L} of {connected_count:L} connected peer(s) and webseed(s)",
            status.plural_count(),
            fmt::arg("active_count", status.active_count),
            fmt::arg("connected_count", status.connected_count));

    case TorrentStatus::Phrase::SeedingToPeers:
        return TR_FORMAT_N(
            "Seeding to {active_count:L} of {connected_count:L} connected peer(s)",
            status.plural_count(),
            fmt::arg("active_count", status.active_count),
            fmt::arg("connected_count", status.connected_count));

    case TorrentStatus::Phrase::Ratio:
        return TR_FORMAT("Ratio: {ratio}", fmt::arg("ratio", status.ratio.to_string()));

    case TorrentStatus::Phrase::TrackerWarning:
        return TR_FORMAT("Tracker warning: '{warning}'", fmt::arg("warning", status.message));

    case TorrentStatus::Phrase::TrackerError:
        return TR_FORMAT("Tracker error: '{error}'", fmt::arg("error", status.message));

    case TorrentStatus::Phrase::LocalError:
        return TR_FORMAT("Local error: '{error}'", fmt::arg("error", status.message));
    }

    return {};
}

QString TorrentDelegate::progressText(TorrentProgress const& progress)
{
    switch (progress.phrase) {
    case TorrentProgress::Phrase::Metadata:
        //: {percent_done} is the percentage of torrent metadata downloaded
        return TR_FORMAT(
            "Magnetized torrent - retrieving metadata ({percent_done}%)",
            fmt::arg("percent_done", progress.percent.to_string()));

    case TorrentProgress::Phrase::Downloading:
        //: {current_size} is how much we've got,
        //: {complete_size} is how much we'll have when done,
        //: {percent_done} is a percentage of the two
        return TR_FORMAT(
            "{current_size} of {complete_size} ({percent_done}%)",
            fmt::arg("current_size", Formatter::storageToString(progress.have)),
            fmt::arg("complete_size", Formatter::storageToString(progress.size)),
            fmt::arg("percent_done", progress.percent.to_string()));

    case TorrentProgress::Phrase::PartialSeed:
        //: {current_size} is how much we've got,
        //: {complete_size} is the torrent's total size,
        //: {percent_complete} is a percentage of the two,
        //: {uploaded_size} is how much we've uploaded,
        //: {ratio} is our upload-to-download ratio
        return TR_FORMAT(
            "{current_size} of {complete_size} ({percent_complete}%), uploaded {uploaded_size} (Ratio: {ratio})",
            fmt::arg("current_size", Formatter::storageToString(progress.have)),
            fmt::arg("complete_size", Formatter::storageToString(progress.size)),
            fmt::arg("percent_complete", progress.percent.to_string()),
            fmt::arg("uploaded_size", Formatter::storageToString(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()));

    case TorrentProgress::Phrase::PartialSeedWithGoal:
        //: {current_size} is how much we've got,
        //: {complete_size} is the torrent's total size,
        //: {percent_complete} is a percentage of the two,
        //: {uploaded_size} is how much we've uploaded,
        //: {ratio} is our upload-to-download ratio,
        //: {seed_ratio} is the ratio we want to reach before we stop uploading
        return TR_FORMAT(
            "{current_size} of {complete_size} ({percent_complete}%), uploaded {uploaded_size} (Ratio: {ratio}, Goal: {seed_ratio})",
            fmt::arg("current_size", Formatter::storageToString(progress.have)),
            fmt::arg("complete_size", Formatter::storageToString(progress.size)),
            fmt::arg("percent_complete", progress.percent.to_string()),
            fmt::arg("uploaded_size", Formatter::storageToString(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()),
            fmt::arg("seed_ratio", progress.seed_ratio.to_string()));

    case TorrentProgress::Phrase::Seed:
        //: {complete_size} is the torrent's total size,
        //: {uploaded_size} is how much we've uploaded,
        //: {ratio} is our upload-to-download ratio
        return TR_FORMAT(
            "{complete_size}, uploaded {uploaded_size} (Ratio: {ratio})",
            fmt::arg("complete_size", Formatter::storageToString(progress.size)),
            fmt::arg("uploaded_size", Formatter::storageToString(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()));

    case TorrentProgress::Phrase::SeedWithGoal:
        //: {complete_size} is the torrent's total size,
        //: {uploaded_size} is how much we've uploaded,
        //: {ratio} is our upload-to-download ratio,
        //: {seed_ratio} is the ratio we want to reach before we stop uploading
        return TR_FORMAT(
            "{complete_size}, uploaded {uploaded_size} (Ratio: {ratio}, Goal: {seed_ratio})",
            fmt::arg("complete_size", Formatter::storageToString(progress.size)),
            fmt::arg("uploaded_size", Formatter::storageToString(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()),
            fmt::arg("seed_ratio", progress.seed_ratio.to_string()));
    }

    return {};
}

QString TorrentDelegate::transferText(Torrent const& tor)
{
    switch (tr::app::transfer_indicator(tor)) {
    case tr::app::TransferIndicator::Speeds:
        return QString::fromStdString(tr::app::speeds_text(tor.download_speed(), tor.upload_speed()));

    case tr::app::TransferIndicator::SpeedUp:
        return QString::fromStdString(tr::app::speed_up_text(tor.upload_speed()));

    case tr::app::TransferIndicator::Stalled:
        return tr("Stalled");

    case tr::app::TransferIndicator::None:
        break;
    }

    return {};
}

QString TorrentDelegate::timeLeftText(tr::app::RemainingTime const& remaining)
{
    switch (remaining.phrase) {
    case tr::app::RemainingTime::Phrase::Duration:
        //: {time_span} is a duration
        return TR_FORMAT("{time_span} left", fmt::arg("time_span", Formatter::timeToString(remaining.seconds)));

    case tr::app::RemainingTime::Phrase::Unknown:
        break;
    }

    return tr("Remaining time unknown");
}

QString TorrentDelegate::partText(tr::app::RowPart const part, Torrent const& tor)
{
    switch (part) {
    case tr::app::RowPart::Status:
        return statusText(tr::app::torrent_status(tor));

    case tr::app::RowPart::CompactStatus:
        return statusText(tr::app::compact_torrent_status(tor));

    case tr::app::RowPart::Progress:
        return progressText(tr::app::torrent_progress(tor));

    case tr::app::RowPart::Transfer:
        return transferText(tor);

    case tr::app::RowPart::TimeLeft:
        return timeLeftText(tr::app::remaining_time(tor));
    }

    return {};
}

QString TorrentDelegate::lineText(tr::app::RowParts const& parts, Torrent const& tor, QString const& separator)
{
    auto text = QString{};

    for (auto const part : parts) {
        if (!text.isEmpty()) {
            text += separator;
        }

        text += partText(part, tor);
    }

    return text;
}

QString TorrentDelegate::progressString(Torrent const& tor)
{
    return lineText(tr::app::progress_line(tor), tor, tr(" - "));
}

QString TorrentDelegate::shortStatusString(Torrent const& tor)
{
    return lineText(tr::app::compact_line(tor), tor, Utils::qstringFromUtf8(tr::app::CompactLineSeparator));
}

QString TorrentDelegate::statusString(Torrent const& tor)
{
    return lineText(tr::app::status_line(tor), tor, tr(" - "));
}

TorrentDelegate::Metrics const& TorrentDelegate::metrics(QFont const& base_font) const
{
    int const icon_size = QApplication::style()->pixelMetric(compact_ ? QStyle::PM_SmallIconSize : QStyle::PM_LargeIconSize);

    if (!metrics_ || metrics_->base_font != base_font || metrics_->icon_size != icon_size) {
        auto name_font = base_font;
        if (!compact_) {
            name_font.setWeight(QFont::Bold);
        }
        auto const small_font = Utils::scaledFont(base_font, compact_ ? 0.85 : 0.9);

        int const name_height = QFontMetrics{ name_font }.height();
        int const small_height = QFontMetrics{ small_font }.height();
        int const content_height = compact_ ?
            std::max({ icon_size, name_height, small_height, CompactBarHeight }) :
            FullLayout{ icon_size, name_height, small_height, Qt::LeftToRight, QPoint{}, 0 }.height();

        metrics_ = Metrics{
            .base_font = base_font,
            .name_font = name_font,
            .small_font = small_font,
            .name_height = name_height,
            .small_height = small_height,
            .icon_size = icon_size,
            .row_height = content_height + (Margin.height() * 2),
        };
    }

    return *metrics_;
}

QSize TorrentDelegate::sizeHint(QStyleOptionViewItem const& option, QModelIndex const& /*index*/) const
{
    return { option.rect.width(), metrics(option.font).row_height };
}

void TorrentDelegate::paint(QPainter* const painter, QStyleOptionViewItem const& option, QModelIndex const& index) const
{
    painter->save();
    painter->setClipRect(option.rect);
    if (compact_) {
        drawCompactTorrent(*painter, option, index);
    } else {
        drawFullTorrent(*painter, option, index);
    }
    painter->restore();
}

void TorrentDelegate::drawFullTorrent(QPainter& painter, QStyleOptionViewItem const& option, QModelIndex const& index) const
{
    auto const& tor = *index.data(TorrentModel::TorrentRole).value<Torrent const*>();
    auto const& m = metrics(option.font);
    auto state = beginPaint(painter, option, tr::app::row_look(tor), warning_emblem_);

    auto const content_rect = QRect{ option.rect.adjusted(Margin.width(), Margin.height(), -Margin.width(), -Margin.height()) };
    auto const layout = FullLayout{ m.icon_size,      m.name_height,          m.small_height,
                                    option.direction, content_rect.topLeft(), content_rect.width() };

    painter.setPen(state.text_color);
    state.paintIcon(painter, index.data(Qt::DecorationRole).value<QIcon>(), layout.icon_rect);
    drawLine(painter, m.name_font, layout.name_rect, index.data(Qt::DisplayRole).toString());
    drawLine(painter, m.small_font, layout.progress_rect, progressString(tor));
    drawLine(painter, m.small_font, layout.status_rect, statusString(tor));
    state.bar.rect = layout.bar_rect;
    StyleHelper::drawProgressBar(painter, state.bar, m.small_font);
}

// +---------+-----------------------------------------------+
// |  Icon   |   Title      shortStatusString [Progressbar]  |
// +---------+-----------------------------------------------+
void TorrentDelegate::drawCompactTorrent(QPainter& painter, QStyleOptionViewItem const& option, QModelIndex const& index) const
{
    auto const& tor = *index.data(TorrentModel::TorrentRole).value<Torrent const*>();
    auto const look = tr::app::row_look(tor);
    auto const& m = metrics(option.font);
    auto state = beginPaint(painter, option, look, warning_emblem_);
    auto const status = shortStatusString(tor);

    // the icon goes at one end, the bar and then the status at the other, and the name gets what's left
    auto rect = QRect{ option.rect.adjusted(Margin.width(), Margin.height(), -Margin.width(), -Margin.height()) };
    auto const leading = Qt::AlignLeft | Qt::AlignVCenter;
    auto const trailing = Qt::AlignRight | Qt::AlignVCenter;
    auto const icon_rect = QStyle::alignedRect(option.direction, leading, QSize{ m.icon_size, m.icon_size }, rect);
    auto const bar_rect = QStyle::alignedRect(option.direction, trailing, QSize{ CompactBarWidth, CompactBarHeight }, rect);
    Utils::narrowRect(rect, m.icon_size + GuiPad, CompactBarWidth + GuiPad, option.direction);

    auto const status_fm = QFontMetrics{ m.small_font, painter.device() };
    auto const status_width = std::min(status_fm.size(Qt::TextSingleLine, status).width(), rect.width());
    auto const status_rect = QStyle::alignedRect(option.direction, trailing, QSize{ status_width, rect.height() }, rect);
    Utils::narrowRect(rect, 0, status_width + GuiPad, option.direction);

    painter.setPen(state.text_color);
    state.paintIcon(painter, index.data(Qt::DecorationRole).value<QIcon>(), icon_rect);
    drawLine(painter, m.small_font, status_rect, status);
    drawLine(painter, m.name_font, rect, index.data(Qt::DisplayRole).toString());
    state.bar.rect = bar_rect;
    state.bar.text = Formatter::percentToString(look.bar);
    state.bar.textVisible = true;
    state.bar.textAlignment = Qt::AlignCenter;
    StyleHelper::drawProgressBar(painter, state.bar, m.small_font);
}
