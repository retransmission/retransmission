// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "NativeIcon.h"

#include <optional>
#include <string_view>
#include <utility>

#include <QtCore/QChar>
#include <QtCore/QOperatingSystemVersion>

#include <QtGui/QColor>
#include <QtGui/QFont>
#include <QtGui/QFontDatabase>
#include <QtGui/QIcon>
#include <QtGui/QIconEngine>
#include <QtGui/QPainter>
#include <QtGui/QPalette>
#include <QtGui/QPixmap>

#include <QtWidgets/QApplication>
#include <QtWidgets/QStyle>

#include "Utils.h"

#if defined(Q_OS_MAC)
#include <QtGui/QPixmapCache>

[[nodiscard]] extern bool hasSFSymbol(QString const& symbol_name);
[[nodiscard]] extern QPixmap loadSFSymbol(QString const& symbol_name, int pixel_size, QColor const& color);
#endif

namespace icons
{
namespace
{

// https://learn.microsoft.com/en-us/windows/apps/design/style/segoe-ui-symbol-font
// NOLINTNEXTLINE(cert-err58-cpp)
auto const Win10IconFamily = QStringLiteral("Segoe MDL2 Assets");

// https://learn.microsoft.com/en-us/windows/apps/design/style/segoe-fluent-icons-font
// NOLINTNEXTLINE(cert-err58-cpp)
auto const Win11IconFamily = QStringLiteral("Segoe Fluent Icons");

// To force an icon font during development, which its EULA allows but not redistribution:
// add the ttf (Win 10: https://aka.ms/SegoeFonts, Win 11: https://aka.ms/SegoeFluentIcons)
// to application.qrc and define these two macros.
// #define DEV_FORCE_FONT_FAMILY Win11IconFamily
// #define DEV_FORCE_FONT_RESOURCE QStringLiteral(":devonly/segoe_fluent_icons.ttf")

[[nodiscard]] QString getWindowsFontFamily()
{
#ifdef DEV_FORCE_FONT_FAMILY
    return DEV_FORCE_FONT_FAMILY;
#else
    // Windows 11 reports major version 10; its builds start at 22000.
    auto constexpr Windows11 = QOperatingSystemVersion{ QOperatingSystemVersion::Windows, 10, 0, 22000 };
    if (QOperatingSystemVersion::current() >= Windows11) {
        return Win11IconFamily;
    }

    if (QOperatingSystemVersion::current() >= QOperatingSystemVersion::Windows10) {
        return Win10IconFamily;
    }

    return {};
#endif
}

void ensureFontsLoaded()
{
#ifdef DEV_FORCE_FONT_RESOURCE
    [[maybe_unused]] static auto const font_id = QFontDatabase::addApplicationFont(DEV_FORCE_FONT_RESOURCE);
#endif
}

[[nodiscard]] QColor glyphColor(QIcon::Mode const mode)
{
    switch (mode) {
    case QIcon::Disabled:
        return QApplication::palette().color(QPalette::Disabled, QPalette::ButtonText);
    case QIcon::Selected:
        // Selected items are drawn by item views, which can have their own palette (macOS gives them one).
        return QApplication::palette("QAbstractItemView").color(QPalette::HighlightedText);
    case QIcon::Normal:
    case QIcon::Active:
        break;
    }
    return QApplication::palette().color(QPalette::ButtonText);
}

// draws with the current palette on every paint, so icons already handed out follow light/dark switches
class GlyphIconEngine : public QIconEngine
{
public:
    // QIconEngine's default pixmap() is opaque and never cleared.
    QPixmap pixmap(QSize const& size, QIcon::Mode const mode, QIcon::State const state) override
    {
        if (size.isEmpty()) {
            return {};
        }

        auto pixmap = QPixmap{ size };
        pixmap.fill(Qt::transparent);
        auto painter = QPainter{ &pixmap };
        paint(&painter, QRect{ QPoint{}, size }, mode, state);
        painter.end();
        return pixmap;
    }
};

class FontGlyphIconEngine final : public GlyphIconEngine
{
public:
    FontGlyphIconEngine(QFont const& font, QChar const glyph)
        : font_{ font }
        , glyph_{ glyph }
    {
    }

    void paint(QPainter* const painter, QRect const& rect, QIcon::Mode const mode, QIcon::State const /*state*/) override
    {
        auto font = font_;
        font.setPixelSize(rect.height());

        painter->save();
        painter->setFont(font);
        painter->setPen(glyphColor(mode));
        painter->setRenderHint(QPainter::TextAntialiasing);
        painter->drawText(rect, Qt::AlignCenter, QString{ glyph_ });
        painter->restore();
    }

    [[nodiscard]] QIconEngine* clone() const override
    {
        return new FontGlyphIconEngine{ *this };
    }

private:
    QFont font_;
    QChar glyph_;
};

#if defined(Q_OS_MAC)
class SFSymbolIconEngine final : public GlyphIconEngine
{
public:
    explicit SFSymbolIconEngine(QString name)
        : name_{ std::move(name) }
    {
    }

    void paint(QPainter* const painter, QRect const& rect, QIcon::Mode const mode, QIcon::State const /*state*/) override
    {
        // AppKit hands back a bitmap, so render it at the device's pixel size.
        auto const pixel_size = qRound(rect.height() * painter->device()->devicePixelRatioF());
        if (pixel_size <= 0) {
            return;
        }

        auto const color = glyphColor(mode);
        auto const key = QStringLiteral("tr_sf_%1_%2_%3")
                             .arg(name_)
                             .arg(pixel_size)
                             .arg(QString::number(quint64{ color.rgba64() }, 16));
        auto pixmap = QPixmap{};
        if (!QPixmapCache::find(key, &pixmap)) {
            pixmap = loadSFSymbol(name_, pixel_size, color);
            QPixmapCache::insert(key, pixmap);
        }
        if (pixmap.isNull()) {
            return;
        }

        auto const target = QStyle::alignedRect(
            Qt::LeftToRight,
            Qt::AlignCenter,
            pixmap.size().scaled(rect.size(), Qt::KeepAspectRatio),
            rect);

        painter->save();
        painter->setRenderHint(QPainter::SmoothPixmapTransform);
        painter->drawPixmap(target, pixmap);
        painter->restore();
    }

    [[nodiscard]] QIconEngine* clone() const override
    {
        return new SFSymbolIconEngine{ *this };
    }

private:
    QString name_;
};
#endif

struct Info {
    // Default initializers let designated initializers omit unset fields without -Wmissing-field-initializers.
    std::string_view sf_symbol_name = {}; // NOLINT(readability-redundant-member-init)
    char16_t segoe_codepoint = {};
    std::string_view xdg_icon_name = {}; // NOLINT(readability-redundant-member-init)
    std::optional<QStyle::StandardPixmap> fallback = {}; // NOLINT(readability-redundant-member-init)
    bool ok_in_gnome_menus = false;
};

// Each Type's icon follows the platform's guidelines; a Type with no good match gets none there.
// - Windows: icons for common items and commands whose icon is standard or self-explanatory; none cryptic.
//   https://learn.microsoft.com/en-us/windows/apps/design/controls/menus
// - macOS: the system's icon for a common action, e.g. Copy or Delete; none unclear or ornamental.
//   https://developer.apple.com/design/human-interface-guidelines/menus
// - GNOME: icons for nouns, e.g. favicons or file types, not for verbs such as save or copy.
//   https://discourse.gnome.org/t/principle-of-icons-in-menus/4803
// - KDE: an icon on every button and menu item, and no icon shared by two visible ones.
//   https://develop.kde.org/hig/icons/#icons-for-menu-items-and-buttons-with-text
// - QStyle::StandardPixmap is the fallback that gives every toolbar action an icon,
//   even on an old Windows without Segoe. It's very limited;
//   https://github.com/transmission/transmission/pull/2283 has galleries.
[[nodiscard]] constexpr Info getInfo(Type const type)
{
    switch (type) {
    case Type::AddTracker:
        return { .sf_symbol_name = "plus", .segoe_codepoint = 0xE710U /* Add */, .xdg_icon_name = "list-add" };

    case Type::EditTrackers:
        return { .sf_symbol_name = "pencil", .segoe_codepoint = 0xE70FU /* Edit */, .xdg_icon_name = "document-edit" };

    case Type::RemoveTracker:
        return { .sf_symbol_name = "minus", .segoe_codepoint = 0xE738U /* Remove */, .xdg_icon_name = "list-remove" };

    case Type::AddTorrentFromFile:
        return {
            .sf_symbol_name = "folder",
            .segoe_codepoint = 0xE8E5U, // OpenFile
            .xdg_icon_name = "document-open",
            .fallback = QStyle::SP_FileIcon,
        };

    case Type::AddTorrentFromURL:
        return {
            .sf_symbol_name = "network",
            .segoe_codepoint = 0xE774U, // Globe
            .xdg_icon_name = "network-workgroup",
            .fallback = QStyle::SP_DriveNetIcon,
        };

    case Type::CreateNewTorrent:
        return {
            .sf_symbol_name = "plus",
            .segoe_codepoint = 0xE710U, // Add
            .xdg_icon_name = "document-new",
            .fallback = QStyle::SP_FileIcon,
        };

    case Type::OpenTorrentDetails:
        return {
            .sf_symbol_name = "doc.text.magnifyingglass",
            .segoe_codepoint = 0xE946U, // Info
            .xdg_icon_name = "document-properties",
            .fallback = QStyle::SP_FileDialogContentsView,
            .ok_in_gnome_menus = true,
        };

    case Type::OpenTorrentLocalFolder:
        return {
            .sf_symbol_name = "folder",
            .segoe_codepoint = 0xED25U, // OpenFolderHorizontal
            .xdg_icon_name = "folder-open",
            .fallback = QStyle::SP_DirOpenIcon,
        };

    case Type::StartTorrent:
        return {
            .sf_symbol_name = "play",
            .segoe_codepoint = 0xE768U, // Play
            .xdg_icon_name = "media-playback-start",
            .fallback = QStyle::SP_MediaPlay,
        };

    case Type::StartTorrentNow:
        return {
            .sf_symbol_name = "forward",
            .segoe_codepoint = 0xEB9DU, // FastForward
            .xdg_icon_name = "media-seek-forward",
            .fallback = QStyle::SP_MediaSeekForward,
        };

    case Type::RemoveTorrent:
        return {
            .sf_symbol_name = "minus",
            .segoe_codepoint = 0xE738U, // Remove
            .xdg_icon_name = "list-remove",
            .fallback = QStyle::SP_DialogCancelButton,
        };

    case Type::RemoveTorrentAndDeleteData:
        return {
            .sf_symbol_name = "trash",
            .segoe_codepoint = 0xE74DU, // Delete
            .xdg_icon_name = "edit-delete",
            .fallback = QStyle::SP_TrashIcon,
        };

    case Type::SetTorrentLocation:
        return {
            .sf_symbol_name = "arrow.up.and.down.and.arrow.left.and.right",
            .segoe_codepoint = 0xE7C2U, // Move
            .xdg_icon_name = "edit-find",
        };

    case Type::CopyMagnetLinkToClipboard:
        return { .sf_symbol_name = "clipboard", .segoe_codepoint = 0xE8C8U /* Copy */, .xdg_icon_name = "edit-copy" };

    case Type::SelectAll:
        return {
            .sf_symbol_name = "checkmark.square",
            .segoe_codepoint = 0xE8B3U, // SelectAll
            .xdg_icon_name = "edit-select-all",
        };

    case Type::DeselectAll:
        return { .sf_symbol_name = "square", .segoe_codepoint = 0xE739U /* Checkbox */, .xdg_icon_name = "edit-select-none" };

    case Type::Statistics:
        return {
            .sf_symbol_name = "chart.bar",
            .segoe_codepoint = 0xED5EU, // Ruler
            .xdg_icon_name = "info",
            .ok_in_gnome_menus = true,
        };

    case Type::Donate:
        return { .sf_symbol_name = "heart", .segoe_codepoint = 0xEB51U /* Heart */, .xdg_icon_name = "donate" };

    case Type::Settings:
        return {
            .sf_symbol_name = "gearshape",
            .segoe_codepoint = 0xE713U, // Settings
            .xdg_icon_name = "preferences-system",
            .ok_in_gnome_menus = true,
        };

    case Type::QuitApp:
        return {
            .sf_symbol_name = "power",
            .segoe_codepoint = 0xE7E8U, // PowerButton
            .xdg_icon_name = "application-exit",
        };

    case Type::About:
        return {
            .sf_symbol_name = "info.circle",
            .segoe_codepoint = 0xE946U, // Info
            .xdg_icon_name = "help-about",
            .fallback = QStyle::SP_MessageBoxInformation,
            .ok_in_gnome_menus = true,
        };

    case Type::Help:
        return {
            .sf_symbol_name = "questionmark.circle",
            .segoe_codepoint = 0xE897U, // Help
            .xdg_icon_name = "help-faq",
            .fallback = QStyle::SP_DialogHelpButton,
            .ok_in_gnome_menus = true,
        };

    case Type::QueueMoveTop:
        return {
            .sf_symbol_name = "arrow.up.to.line",
            .segoe_codepoint = 0xEDDBU, // CaretUpSolid8
            .xdg_icon_name = "go-top",
        };

    case Type::QueueMoveUp:
        return { .sf_symbol_name = "arrow.up", .segoe_codepoint = 0xEDD7U /* CaretUp8 */, .xdg_icon_name = "go-up" };

    case Type::QueueMoveDown:
        return { .sf_symbol_name = "arrow.down", .segoe_codepoint = 0xEDD8U /* CaretDown8 */, .xdg_icon_name = "go-down" };

    case Type::QueueMoveBottom:
        return {
            .sf_symbol_name = "arrow.down.to.line",
            .segoe_codepoint = 0xEDDCU, // CaretDownSolid8
            .xdg_icon_name = "go-bottom",
        };

    case Type::NetworkIdle:
        return { .xdg_icon_name = "network-idle" };

    case Type::NetworkReceive:
        return {
            .sf_symbol_name = "arrow.down.circle",
            .segoe_codepoint = 0xE896U, // Download
            .xdg_icon_name = "network-receive",
        };

    case Type::NetworkTransmit:
        return {
            .sf_symbol_name = "arrow.up.circle",
            .segoe_codepoint = 0xE898U, // Upload
            .xdg_icon_name = "network-transmit",
        };

    case Type::NetworkTransmitReceive:
        return {
            .sf_symbol_name = "arrow.up.arrow.down.circle",
            .segoe_codepoint = 0xE174U, // UploadDownload
            .xdg_icon_name = "network-transmit-receive",
        };

    case Type::NetworkError:
        return {
            .sf_symbol_name = "wifi.exclamationmark",
            .segoe_codepoint = 0xE783U, // Error
            .xdg_icon_name = "network-error",
            .fallback = QStyle::SP_MessageBoxCritical,
        };

    case Type::TorrentStateActive:
        return {
            .sf_symbol_name = "play",
            .segoe_codepoint = 0xE768U, // Play
            .xdg_icon_name = "media-playback-start",
            .fallback = QStyle::SP_MediaPlay,
        };

    case Type::TorrentStateSeeding:
        return {
            .sf_symbol_name = "chevron.up",
            .segoe_codepoint = 0xE70EU, // ChevronUp
            .xdg_icon_name = "go-up",
            .fallback = QStyle::SP_ArrowUp,
        };

    case Type::TorrentStateDownloading:
        return {
            .sf_symbol_name = "chevron.down",
            .segoe_codepoint = 0xE70DU, // ChevronDown
            .xdg_icon_name = "go-down",
            .fallback = QStyle::SP_ArrowDown,
        };

    case Type::PauseTorrent:
    case Type::TorrentStatePaused:
        return {
            .sf_symbol_name = "pause",
            .segoe_codepoint = 0xE769U, // Pause
            .xdg_icon_name = "media-playback-pause",
            .fallback = QStyle::SP_MediaPause,
        };

    case Type::TorrentStateFinished:
        return {
            .sf_symbol_name = "checkmark.circle",
            .segoe_codepoint = 0xE73EU, // CheckMark
            .xdg_icon_name = "checkmark",
        };

    case Type::VerifyTorrent:
    case Type::TorrentStateVerifying:
        return {
            .sf_symbol_name = "arrow.clockwise",
            .segoe_codepoint = 0xE72CU, // Refresh
            .xdg_icon_name = "view-refresh",
            .fallback = QStyle::SP_BrowserReload,
        };

    case Type::TorrentErrorEmblem:
    case Type::TorrentStateError:
        return {
            .sf_symbol_name = "xmark.circle",
            .segoe_codepoint = 0xEB90U, // StatusErrorFull
            .xdg_icon_name = "dialog-error",
            .fallback = QStyle::SP_MessageBoxWarning,
        };
    }

    return {};
}
} // namespace

QIcon icon(Type const type)
{
    auto const* const style = QApplication::style();
    ensureFontsLoaded();

    auto const info = getInfo(type);

#if defined(Q_OS_MAC)
    if (auto const key = info.sf_symbol_name; !std::empty(key)) {
        if (auto const name = Utils::qstringFromUtf8(key); hasSFSymbol(name)) {
            return QIcon{ new SFSymbolIconEngine{ name } };
        }
    }
#endif

    if (auto const key = info.segoe_codepoint) {
        // The Windows version can't change while the app runs.
        static auto const WindowsFontFamily = getWindowsFontFamily();
        if (!WindowsFontFamily.isEmpty()) {
            auto const font = QFont{ WindowsFontFamily };
            if (auto const glyph = QChar{ key }; QFontMetrics{ font }.inFont(glyph)) {
                return QIcon{ new FontGlyphIconEngine{ font, glyph } };
            }
        }
    }

    if (auto const key = info.xdg_icon_name; !std::empty(key)) {
        auto const name = Utils::qstringFromUtf8(key);

        if (auto icon = QIcon::fromTheme(name); !icon.isNull()) {
            return icon;
        }
        if (auto icon = QIcon::fromTheme(name + QStringLiteral("-symbolic")); !icon.isNull()) {
            return icon;
        }
    }

    if (info.fallback) {
        return style->standardIcon(*info.fallback);
    }

    return {};
}

[[nodiscard]] bool shouldBeShownInMenu(Type const type)
{
    static bool const ForceIcons = !qgetenv("TR_SHOW_MENU_ICONS").isEmpty();
    static bool const IsGnome = qgetenv("XDG_CURRENT_DESKTOP").contains("GNOME");
    return ForceIcons || !IsGnome || getInfo(type).ok_in_gnome_menus;
}

} // namespace icons
