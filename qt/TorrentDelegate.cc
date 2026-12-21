// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "TorrentDelegate.h"

#include <utility>

#include <QtCore/QModelIndex>

#include <QtGui/QFont>
#include <QtGui/QFontMetrics>
#include <QtGui/QIcon>
#include <QtGui/QPainter>
#include <QtGui/QPixmap>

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
constexpr auto GuiPad = 6;
constexpr auto BarHeight = 12;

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

class ItemLayout
{
private:
    QString name_text_;
    QString status_text_;
    QString progress_text_;

public:
    QFont name_font;
    QFont status_font;
    QFont progress_font;

    QRect icon_rect;
    QRect emblem_rect;
    QRect name_rect;
    QRect status_rect;
    QRect bar_rect;
    QRect progress_rect;

    ItemLayout(
        QString name_text,
        QString status_text,
        QString progress_text,
        QIcon const& emblem_icon,
        QFont const& base_font,
        Qt::LayoutDirection direction,
        QPoint const& top_left,
        int width);

    [[nodiscard]] QSize size() const
    {
        return (icon_rect | name_rect | status_rect | bar_rect | progress_rect).size();
    }

    [[nodiscard]] QString nameText() const
    {
        return elidedText(name_font, name_text_, name_rect.width());
    }

    [[nodiscard]] QString statusText() const
    {
        return elidedText(status_font, status_text_, status_rect.width());
    }

    [[nodiscard]] QString progressText() const
    {
        return elidedText(progress_font, progress_text_, progress_rect.width());
    }

private:
    [[nodiscard]] QString elidedText(QFont const& font, QString const& text, int width) const
    {
        return QFontMetrics{ font }.elidedText(text, Qt::ElideRight, width);
    }
};

ItemLayout::ItemLayout(
    QString name_text,
    QString status_text,
    QString progress_text,
    QIcon const& emblem_icon,
    QFont const& base_font,
    Qt::LayoutDirection direction,
    QPoint const& top_left,
    int width)
    : name_text_{ std::move(name_text) }
    , status_text_{ std::move(status_text) }
    , progress_text_{ std::move(progress_text) }
    , name_font{ base_font }
    , status_font{ base_font }
    , progress_font{ base_font }
{
    QStyle const* style = QApplication::style();
    int const icon_size(style->pixelMetric(QStyle::PM_LargeIconSize));

    name_font.setWeight(QFont::Bold);
    auto const name_fm = QFontMetrics{ name_font };
    auto const name_size = name_fm.size(0, name_text_);

    status_font.setPointSize(static_cast<int>(status_font.pointSize() * 0.9));
    auto const status_fm = QFontMetrics{ status_font };
    auto const status_size = status_fm.size(0, status_text_);

    progress_font.setPointSize(static_cast<int>(progress_font.pointSize() * 0.9));
    auto const progress_fm = QFontMetrics{ progress_font };
    auto const progress_size = progress_fm.size(0, progress_text_);

    auto base_rect = QRect{ top_left, QSize{ width, 0 } };
    Utils::narrowRect(base_rect, icon_size + GuiPad, 0, direction);

    name_rect = base_rect.adjusted(0, 0, 0, name_size.height());
    status_rect = name_rect.adjusted(0, name_rect.height() + 1, 0, status_size.height() + 1);
    bar_rect = status_rect.adjusted(0, status_rect.height() + 1, 0, BarHeight + 1);
    progress_rect = bar_rect.adjusted(0, bar_rect.height() + 1, 0, progress_size.height() + 1);
    icon_rect = QStyle::alignedRect(
        direction,
        Qt::AlignLeft | Qt::AlignVCenter,
        QSize{ icon_size, icon_size },
        QRect{ top_left, QSize{ width, progress_rect.bottom() - name_rect.top() } });
    emblem_rect = QStyle::alignedRect(
        direction,
        Qt::AlignRight | Qt::AlignBottom,
        emblem_icon.actualSize(icon_rect.size() * tr::app::ErrorEmblemScale, QIcon::Normal, QIcon::On),
        icon_rect);
}

} // namespace

TorrentDelegate::TorrentDelegate(QObject* parent)
    : QStyledItemDelegate{ parent }
{
}

/***
****
***/

TorrentDelegate::Item TorrentDelegate::item(QModelIndex const& index)
{
    return { .torrent = *index.data(TorrentModel::TorrentRole).value<Torrent const*>(),
             .name = index.data(Qt::DisplayRole).toString(),
             .icon = index.data(Qt::DecorationRole).value<QIcon>() };
}

QString TorrentDelegate::statusText(TorrentStatus const& status)
{
    auto const active_count = static_cast<int>(status.active_count);
    auto const connected_count = static_cast<int>(status.connected_count);
    auto const plural_count = static_cast<int>(status.plural_count());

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
            plural_count,
            fmt::arg("active_count", active_count),
            fmt::arg("percent_done", status.percent.to_string()));

    case TorrentStatus::Phrase::DownloadingFromPeers:
        return TR_FORMAT_N(
            "Downloading from {active_count:L} of {connected_count:L} connected peer(s)",
            plural_count,
            fmt::arg("active_count", active_count),
            fmt::arg("connected_count", connected_count));

    case TorrentStatus::Phrase::DownloadingFromWebseeds:
        return TR_FORMAT_N(
            "Downloading from {active_count:L} webseed(s)",
            plural_count,
            fmt::arg("active_count", active_count));

    case TorrentStatus::Phrase::DownloadingFromPeersAndWebseeds:
        return TR_FORMAT_N(
            "Downloading from {active_count:L} of {connected_count:L} connected peer(s) and webseed(s)",
            plural_count,
            fmt::arg("active_count", active_count),
            fmt::arg("connected_count", connected_count));

    case TorrentStatus::Phrase::SeedingToPeers:
        return TR_FORMAT_N(
            "Seeding to {active_count:L} of {connected_count:L} connected peer(s)",
            plural_count,
            fmt::arg("active_count", active_count),
            fmt::arg("connected_count", connected_count));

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
    auto const storage = [](tr::Values::Storage const& size) {
        return Formatter::storageToString(size.base_quantity());
    };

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
            fmt::arg("current_size", storage(progress.have)),
            fmt::arg("complete_size", storage(progress.size)),
            fmt::arg("percent_done", progress.percent.to_string()));

    case TorrentProgress::Phrase::PartialSeed:
        //: {current_size} is how much we've got,
        //: {complete_size} is the torrent's total size,
        //: {percent_complete} is a percentage of the two,
        //: {uploaded_size} is how much we've uploaded,
        //: {ratio} is our upload-to-download ratio
        return TR_FORMAT(
            "{current_size} of {complete_size} ({percent_complete}%), uploaded {uploaded_size} (Ratio: {ratio})",
            fmt::arg("current_size", storage(progress.have)),
            fmt::arg("complete_size", storage(progress.size)),
            fmt::arg("percent_complete", progress.percent.to_string()),
            fmt::arg("uploaded_size", storage(progress.uploaded)),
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
            fmt::arg("current_size", storage(progress.have)),
            fmt::arg("complete_size", storage(progress.size)),
            fmt::arg("percent_complete", progress.percent.to_string()),
            fmt::arg("uploaded_size", storage(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()),
            fmt::arg("seed_ratio", progress.seed_ratio.to_string()));

    case TorrentProgress::Phrase::Seed:
        //: {complete_size} is the torrent's total size,
        //: {uploaded_size} is how much we've uploaded,
        //: {ratio} is our upload-to-download ratio
        return TR_FORMAT(
            "{complete_size}, uploaded {uploaded_size} (Ratio: {ratio})",
            fmt::arg("complete_size", storage(progress.size)),
            fmt::arg("uploaded_size", storage(progress.uploaded)),
            fmt::arg("ratio", progress.ratio.to_string()));

    case TorrentProgress::Phrase::SeedWithGoal:
        //: {complete_size} is the torrent's total size,
        //: {uploaded_size} is how much we've uploaded,
        //: {ratio} is our upload-to-download ratio,
        //: {seed_ratio} is the ratio we want to reach before we stop uploading
        return TR_FORMAT(
            "{complete_size}, uploaded {uploaded_size} (Ratio: {ratio}, Goal: {seed_ratio})",
            fmt::arg("complete_size", storage(progress.size)),
            fmt::arg("uploaded_size", storage(progress.uploaded)),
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

QSize TorrentDelegate::itemSizeHint(QStyleOptionViewItem const& option, Item const& item) const
{
    auto const m = Margin;
    auto const layout = ItemLayout{ item.name,
                                    progressString(item.torrent),
                                    statusString(item.torrent),
                                    QIcon{},
                                    option.font,
                                    option.direction,
                                    QPoint{ 0, 0 },
                                    option.rect.width() - (m.width() * 2) };
    return layout.size() + m * 2;
}

QSize TorrentDelegate::sizeHint(QStyleOptionViewItem const& option, QModelIndex const& index) const
{
    if (height_font_ != option.font) {
        height_font_ = option.font;
        height_hint_.reset();
    }

    if (!height_hint_) {
        height_hint_ = itemSizeHint(option, item(index)).height();
    }

    return { option.rect.width(), *height_hint_ };
}

void TorrentDelegate::paint(QPainter* painter, QStyleOptionViewItem const& option, QModelIndex const& index) const
{
    painter->save();
    painter->setClipRect(option.rect);
    drawTorrent(painter, option, item(index));
    painter->restore();
}

void TorrentDelegate::PaintState::paintIcon(
    QPainter& painter,
    QIcon const& icon,
    QRect const& icon_rect,
    QRect const& emblem_rect) const
{
    icon.paint(&painter, icon_rect, Qt::AlignCenter, icon_mode, icon_state);

    if (!emblem.isNull()) {
        emblem.paint(&painter, emblem_rect, Qt::AlignCenter, emblem_mode, icon_state);
    }
}

TorrentDelegate::PaintState TorrentDelegate::beginPaint(
    QPainter& painter,
    QStyleOptionViewItem const& option,
    RowLook const& look) const
{
    bool const is_item_selected = (option.state & QStyle::State_Selected) != 0;
    bool const is_item_enabled = (option.state & QStyle::State_Enabled) != 0;
    bool const is_item_active = (option.state & QStyle::State_Active) != 0;
    bool const is_dimmed = look.dimmed || !is_item_enabled;

    if (is_item_selected) {
        auto color_group = is_item_enabled ? QPalette::Normal : QPalette::Disabled;

        if (color_group == QPalette::Normal && !is_item_active) {
            color_group = QPalette::Inactive;
        }

        painter.fillRect(option.rect, option.palette.brush(color_group, QPalette::Highlight));
    }

    auto state = PaintState{};

    if (is_dimmed) {
        state.icon_mode = QIcon::Disabled;
    } else if (is_item_selected) {
        state.icon_mode = QIcon::Selected;
    }

    state.icon_state = look.dimmed ? QIcon::Off : QIcon::On;

    if (look.error) {
        state.emblem = warning_emblem_;
        // Native icons draw QIcon::Selected in the active HighlightedText, which inactive selections don't use.
        state.emblem_mode = is_item_selected && is_item_active ? QIcon::Selected : QIcon::Normal;
    }

    auto const color_group = is_item_active ? QPalette::Normal : QPalette::Inactive;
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

void TorrentDelegate::drawTorrent(QPainter* painter, QStyleOptionViewItem const& option, Item const& item) const
{
    auto const& tor = item.torrent;
    auto state = beginPaint(*painter, option, tr::app::row_look(tor));

    // layout
    auto const m = Margin;
    auto const content_rect = QRect{ option.rect.adjusted(m.width(), m.height(), -m.width(), -m.height()) };
    auto const layout = ItemLayout{ item.name,   progressString(tor), statusString(tor),      state.emblem,
                                    option.font, option.direction,    content_rect.topLeft(), content_rect.width() };

    painter->setPen(state.text_color);
    state.paintIcon(*painter, item.icon, layout.icon_rect, layout.emblem_rect);
    painter->setFont(layout.name_font);
    painter->drawText(layout.name_rect, Qt::AlignLeft | Qt::AlignVCenter, layout.nameText());
    painter->setFont(layout.status_font);
    painter->drawText(layout.status_rect, Qt::AlignLeft | Qt::AlignVCenter, layout.statusText());
    painter->setFont(layout.progress_font);
    painter->drawText(layout.progress_rect, Qt::AlignLeft | Qt::AlignVCenter, layout.progressText());
    state.bar.rect = layout.bar_rect;
    StyleHelper::drawProgressBar(*painter, state.bar);
}
