// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "TrackerDelegate.h"

#include <ctime> // time()

#include <QtGui/QAbstractTextDocumentLayout>
#include <QtGui/QGuiApplication>
#include <QtGui/QIcon>
#include <QtGui/QPainter>
#include <QtGui/QPixmap>
#include <QtGui/QTextOption>

#include <QtWidgets/QStyle>

#include <libtransmission-app/favicon-cache.h>
#include <libtransmission-app/torrent.h>
#include <libtransmission-app/tracker-status.h>

#include "Formatter.h"
#include "TrackerModel.h"
#include "TrFormat.h"
#include "Utils.h"

using namespace tr::app;

namespace
{
auto constexpr Spacing = 6;

auto constexpr Margin = QSize{ 10, 10 };
} // namespace

TrackerDelegate::Layout TrackerDelegate::layOut(
    QString const& text,
    bool const suppress_colors,
    Qt::LayoutDirection const direction,
    QPoint const& top_left,
    int const width) const
{
    auto const icon_size = QSize{ FaviconCache<QPixmap>::Width, FaviconCache<QPixmap>::Height };

    auto base_rect = QRect{ top_left, QSize{ width, 0 } };
    auto const icon_rect = QStyle::alignedRect(direction, Qt::AlignLeft | Qt::AlignTop, icon_size, base_rect);
    Utils::narrowRect(base_rect, icon_size.width() + Spacing, 0, direction);

    auto const app_font = QGuiApplication::font();
    auto const font_changed = text_document_.defaultFont() != app_font;
    if (font_changed) {
        text_document_.setDefaultFont(app_font);
    }

    auto const text_width = base_rect.width();
    if (font_changed || text != cached_text_ || text_width != cached_width_ || direction != cached_direction_ ||
        suppress_colors != cached_suppress_colors_) {
        cached_text_ = text;
        cached_width_ = text_width;
        cached_direction_ = direction;
        cached_suppress_colors_ = suppress_colors;

        text_document_.setDocumentMargin(0);
        text_document_.setTextWidth(text_width);

        auto text_option = QTextOption{};
        text_option.setTextDirection(direction);
        if (suppress_colors) {
            text_option.setFlags(QTextOption::SuppressColors);
        }
        text_document_.setDefaultTextOption(text_option);
        text_document_.setHtml(text);
    }

    auto text_rect = base_rect;
    text_rect.setSize(text_document_.size().toSize());
    return { .icon_rect = icon_rect, .text_rect = text_rect };
}

QSize TrackerDelegate::sizeHint(QStyleOptionViewItem const& option, QModelIndex const& index) const
{
    auto const& tracker = *index.data(TrackerModel::TrackerRole).value<TrackerStat const*>();
    auto const width = option.rect.width() - (Margin.width() * 2);
    auto const layout = layOut(getText(tracker), false, option.direction, QPoint{}, width);
    return (layout.icon_rect | layout.text_rect).size() + Margin * 2;
}

void TrackerDelegate::paint(QPainter* const painter, QStyleOptionViewItem const& option, QModelIndex const& index) const
{
    bool const is_item_selected = (option.state & QStyle::State_Selected) != 0;
    auto const& tracker = *index.data(TrackerModel::TrackerRole).value<TrackerStat const*>();
    auto const icon = index.data(Qt::DecorationRole).value<QIcon>();

    QRect const content_rect(option.rect.adjusted(Margin.width(), Margin.height(), -Margin.width(), -Margin.height()));
    auto const layout = layOut(
        getText(tracker),
        is_item_selected,
        option.direction,
        content_rect.topLeft(),
        content_rect.width());

    painter->save();
    painter->setClipRect(option.rect);

    auto background_option = option;
    background_option.showDecorationSelected = true; // fills the whole row when it's selected
    drawBackground(painter, background_option, index);

    icon.paint(painter, layout.icon_rect, Qt::AlignCenter, is_item_selected ? QIcon::Selected : QIcon::Normal, QIcon::On);

    QAbstractTextDocumentLayout::PaintContext paint_context;
    paint_context.clip = layout.text_rect.translated(-layout.text_rect.topLeft());
    paint_context.palette.setColor(
        QPalette::Text,
        option.palette.color(is_item_selected ? QPalette::HighlightedText : QPalette::Text));
    painter->translate(layout.text_rect.topLeft());
    text_document_.documentLayout()->draw(painter, paint_context);
    painter->translate(-layout.text_rect.topLeft());

    drawFocus(painter, option, option.rect);
    painter->restore();
}

void TrackerDelegate::setShowMore(bool b)
{
    show_more_ = b;
}

QString TrackerDelegate::getText(TrackerStat const& tracker) const
{
    QString str;

    str += tracker.is_backup ? QStringLiteral("<i>") : QStringLiteral("<b>");
    str += Utils::qstringFromUtf8(tracker.host.sv()).toHtmlEscaped();
    str += tracker.is_backup ? QStringLiteral("</i>") : QStringLiteral("</b>");

    for (auto const& line : tracker_status_lines(tracker, show_more_, time(nullptr))) {
        str += QStringLiteral("<br/>\n");
        str += getLineText(line);
    }

    return str;
}

QString TrackerDelegate::getLineText(TrackerStatusLine const& line)
{
    using Phrase = TrackerStatusLine::Phrase;

    auto const err_markup_begin = QStringLiteral("<span style=\"color:red\">");
    auto const timeout_markup_begin = QStringLiteral("<span style=\"color:#224466\">");
    auto const success_markup_begin = QStringLiteral("<span style=\"color:#008B00\">");
    auto const markup_end = QStringLiteral("</span>");

    auto const time_span = [&line] {
        return Formatter::timeToString(line.seconds);
    };
    auto const message = [&line] {
        return Utils::qstringFromUtf8(line.message).toHtmlEscaped();
    };

    switch (line.phrase) {
    case Phrase::LastAnnounceGotPeers:
        //: {markup_begin} and {markup_end} are replaced with HTML markup, {time_span} is duration
        return TR_FORMAT_N(
            "Got a list of{markup_begin} {peer_count:L} peer(s){markup_end} {time_span} ago",
            line.peer_count,
            fmt::arg("markup_begin", success_markup_begin),
            fmt::arg("peer_count", line.peer_count),
            fmt::arg("markup_end", markup_end),
            fmt::arg("time_span", time_span()));

    case Phrase::LastAnnounceTimedOut:
        //: {markup_begin} and {markup_end} are replaced with HTML markup, {time_span} is duration
        return TR_FORMAT(
            "Peer list request {markup_begin}timed out{markup_end} {time_span} ago; will retry",
            fmt::arg("markup_begin", timeout_markup_begin),
            fmt::arg("markup_end", markup_end),
            fmt::arg("time_span", time_span()));

    case Phrase::LastAnnounceError:
        //: {markup_begin} and {markup_end} are replaced with HTML markup, {error} is error message,
        //: {time_span} is duration
        return TR_FORMAT(
            "Got an error {markup_begin}\"{error}\"{markup_end} {time_span} ago",
            fmt::arg("markup_begin", err_markup_begin),
            fmt::arg("error", message()),
            fmt::arg("markup_end", markup_end),
            fmt::arg("time_span", time_span()));

    case Phrase::AnnounceInactive:
        return tr("No updates scheduled");

    case Phrase::AnnounceWaiting:
        //: {time_span} is duration
        return TR_FORMAT("Asking for more peers in {time_span}", fmt::arg("time_span", time_span()));

    case Phrase::AnnounceQueued:
        return tr("Queued to ask for more peers");

    case Phrase::AnnounceActive:
        //: {time_span} is duration
        return TR_FORMAT("Asking for more peers now… <small>{time_span}</small>", fmt::arg("time_span", time_span()));

    case Phrase::LastScrapeError:
        //: {markup_begin} and {markup_end} are replaced with HTML markup, {error} is error message,
        //: {time_span} is duration
        return TR_FORMAT(
            "Got a scrape error {markup_begin}\"{error}\"{markup_end} {time_span} ago",
            fmt::arg("markup_begin", err_markup_begin),
            fmt::arg("error", message()),
            fmt::arg("markup_end", markup_end),
            fmt::arg("time_span", time_span()));

    case Phrase::LastScrapeGotCounts:
        {
            //: First part of phrase "Tracker had ... seeder(s) and ... leecher(s) ... ago",
            //: {markup_begin} and {markup_end} are replaced with HTML markup
            auto str = TR_FORMAT_N(
                "Tracker had{markup_begin} {seeder_count:L} seeder(s){markup_end}",
                line.seeder_count,
                fmt::arg("markup_begin", success_markup_begin),
                fmt::arg("seeder_count", line.seeder_count),
                fmt::arg("markup_end", markup_end));
            //: Second part of phrase "Tracker had ... seeder(s) and ... leecher(s) ... ago",
            //: {markup_begin} and {markup_end} are replaced with HTML markup, {time_span} is duration;
            //: notice that leading space (before "and") is included here
            str += TR_FORMAT_N(
                " and{markup_begin} {leecher_count:L} leecher(s){markup_end} {time_span} ago",
                line.leecher_count,
                fmt::arg("markup_begin", success_markup_begin),
                fmt::arg("leecher_count", line.leecher_count),
                fmt::arg("markup_end", markup_end),
                fmt::arg("time_span", time_span()));
            return str;
        }

    case Phrase::LastScrapeNoCounts:
        //: {markup_begin} and {markup_end} are replaced with HTML markup, {time_span} is duration
        return TR_FORMAT(
            "Tracker had {markup_begin}no information{markup_end} on peer counts {time_span} ago",
            fmt::arg("markup_begin", success_markup_begin),
            fmt::arg("markup_end", markup_end),
            fmt::arg("time_span", time_span()));

    case Phrase::ScrapeWaiting:
        //: {time_span} is duration
        return TR_FORMAT("Asking for peer counts in {time_span}", fmt::arg("time_span", time_span()));

    case Phrase::ScrapeQueued:
        return tr("Queued to ask for peer counts");

    case Phrase::ScrapeActive:
        //: {time_span} is duration
        return TR_FORMAT("Asking for peer counts now… <small>{time_span}</small>", fmt::arg("time_span", time_span()));
    }

    return {};
}
