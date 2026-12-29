/*
 * icons.[ch] written by Paolo Bacchilega, who writes:
 * "There is no problem for me, you can license my code
 * under whatever licence you wish :)"
 *
 */

#include "IconCache.h"

#include "GtkCompat.h"
#include "Utils.h"

#include <libtransmission-app/torrent-icon.h>

#include <giomm/contenttype.h>
#include <giomm/themedicon.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gdkmm/display.h>
#include <gdkmm/graphene_point.h>
#include <gdkmm/monitor.h>
#include <gdkmm/snapshot.h>
// Gdk::Paintable_Class lets a custom GType declare that it implements
// GdkPaintable; deriving from Gdk::Paintable alone registers it too late.
#include <gdkmm/private/paintable_p.h>
#include <gtkmm/icontheme.h>
#include <gtkmm/snapshot.h>

#include <giomm/listmodel.h>

#include <glibmm/object.h>

#include <sigc++/connection.h>
#else
#include <giomm/emblem.h>
#include <giomm/emblemedicon.h>
#endif

#include <algorithm>
#include <array>
#include <functional> // for std::less<>
#include <map>
#include <string>
#include <string_view>
#include <utility> // for std::move()

using namespace std::literals;

using IconCache = std::map<std::string, Glib::RefPtr<Gio::Icon>, std::less<>>;

Glib::RefPtr<Gio::Icon> gtr_get_mime_type_icon(std::string_view mime_type)
{
    static IconCache cache;

    if (auto const mime_it = cache.find(mime_type); mime_it != std::end(cache)) {
        return mime_it->second;
    }

    auto mime_type_str = std::string{ mime_type };
    // content_type_get_icon() doesn't resolve aliases, which miss their type's icons
    auto const content_type = Gio::content_type_from_mime_type(mime_type_str);
    auto icon = Gio::content_type_get_icon(content_type);
    if (auto const themed = gtr_ptr_dynamic_cast<Gio::ThemedIcon>(icon);
        themed != nullptr && content_type.raw() != mime_type_str) {
        // some themes name a type's icon after its alias
        auto alias_icon_name = mime_type_str;
        std::ranges::replace(alias_icon_name, '/', '-');
        themed->prepend_name(alias_icon_name);
    }

    if (icon != nullptr) {
        cache.try_emplace(std::move(mime_type_str), icon);
    }

    return icon;
}

namespace
{

[[nodiscard]] Glib::RefPtr<Gio::Icon> error_emblem_icon()
{
    static auto const icon = [] {
        auto themed = Gio::ThemedIcon::create("dialog-error");
        themed->append_name("dialog-error-symbolic"); // for a theme with no full-colour one
        return Glib::RefPtr<Gio::Icon>{ std::move(themed) };
    }();
    return icon;
}

#if GTKMM_CHECK_VERSION(4, 0, 0)

// Adds GdkPaintable to the custom GType. Runs before Glib::Object, which is
// what creates that type.
class PaintableInit : virtual public Glib::ObjectBase
{
protected:
    PaintableInit()
    {
        static auto paintable_class = Gdk::Paintable_Class{};
        add_custom_interface_class(&paintable_class.init());
    }
};

[[nodiscard]] int display_scale_factor(Glib::RefPtr<Gdk::Display> const& display)
{
    auto scale = 1;
    if (auto const monitors = display->get_monitors()) {
        for (guint i = 0U, n = monitors->get_n_items(); i < n; ++i) {
            if (auto const monitor = gtr_ptr_dynamic_cast<Gdk::Monitor>(monitors->get_object(i))) {
                scale = std::max(scale, monitor->get_scale_factor());
            }
        }
    }
    return scale;
}

// one paintable, laid out per <libtransmission-app/torrent-icon.h>;
// a null folder icon draws the mime type icon alone, filling the box; a null emblem draws none
class TorrentIcon
    : public PaintableInit
    , public Glib::Object
    , public Gdk::Paintable
{
public:
    ~TorrentIcon() override
    {
        theme_changed_tag_.disconnect();
    }

    TorrentIcon(TorrentIcon&&) = delete;
    TorrentIcon(TorrentIcon const&) = delete;
    TorrentIcon& operator=(TorrentIcon&&) = delete;
    TorrentIcon& operator=(TorrentIcon const&) = delete;

    [[nodiscard]] static Glib::RefPtr<TorrentIcon> create(
        Glib::RefPtr<Gio::Icon> mime_icon,
        Glib::RefPtr<Gio::Icon> folder_icon,
        Glib::RefPtr<Gio::Icon> emblem_icon)
    {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        auto* const icon = new TorrentIcon(std::move(mime_icon), std::move(folder_icon), std::move(emblem_icon));
        return Glib::make_refptr_for_instance(icon);
    }

protected:
    TorrentIcon(Glib::RefPtr<Gio::Icon> mime_icon, Glib::RefPtr<Gio::Icon> folder_icon, Glib::RefPtr<Gio::Icon> emblem_icon)
        : Glib::ObjectBase(typeid(TorrentIcon))
        , mime_icon_{ std::move(mime_icon) }
        , folder_icon_{ std::move(folder_icon) }
        , emblem_icon_{ std::move(emblem_icon) }
    {
        if (auto const display = Gdk::Display::get_default()) {
            theme_changed_tag_ = Gtk::IconTheme::get_for_display(display)->signal_changed().connect(
                [this] { invalidate_contents(); });
        }
    }

    void snapshot_vfunc(Glib::RefPtr<Gdk::Snapshot> const& snapshot, double const width, double const height) override
    {
        auto const display = Gdk::Display::get_default();
        if (!display) {
            return;
        }

        // looked up here, not in the constructor, so that the icons follow both
        // the size being asked for and any icon theme change
        auto const theme = Gtk::IconTheme::get_for_display(display);
        auto const hi_dpi_scale = display_scale_factor(display);
        auto const gtk_snapshot = Glib::wrap_gtk_snapshot(GTK_SNAPSHOT(snapshot->gobj()), true);
        auto const draw = [&](Glib::RefPtr<Gio::Icon> const& icon, double const scale, double const offset) {
            auto const w = width * scale;
            auto const h = height * scale;

            gtk_snapshot->save();
            gtk_snapshot->translate(
                Gdk::Graphene::Point(static_cast<float>(width * offset), static_cast<float>(height * offset)));
            theme->lookup_icon(icon, std::max(1, static_cast<int>(std::min(w, h))), hi_dpi_scale)->snapshot(gtk_snapshot, w, h);
            gtk_snapshot->restore();
        };

        if (folder_icon_ == nullptr) {
            draw(mime_icon_, 1.0, 0.0);
        } else {
            draw(folder_icon_, tr::app::FolderIconScale, 0.0);
            draw(mime_icon_, tr::app::MimeIconScale, tr::app::MimeIconOffset);
        }

        if (emblem_icon_ != nullptr) {
            draw(emblem_icon_, tr::app::ErrorEmblemScale, tr::app::ErrorEmblemOffset);
        }
    }

private:
    Glib::RefPtr<Gio::Icon> mime_icon_;
    Glib::RefPtr<Gio::Icon> folder_icon_;
    Glib::RefPtr<Gio::Icon> emblem_icon_;
    sigc::connection theme_changed_tag_;
};

[[nodiscard]] Glib::RefPtr<TorrentIconType> make_torrent_icon(
    Glib::RefPtr<Gio::Icon> mime_icon,
    bool const is_folder,
    bool const has_error)
{
    if (mime_icon == nullptr) {
        return {};
    }

    return TorrentIcon::create(
        std::move(mime_icon),
        is_folder ? gtr_get_mime_type_icon(DirectoryMimeType) : nullptr,
        has_error ? error_emblem_icon() : nullptr);
}

#else

[[nodiscard]] Glib::RefPtr<TorrentIconType> make_torrent_icon(
    Glib::RefPtr<Gio::Icon> mime_icon,
    bool const is_folder,
    bool const has_error)
{
    if (mime_icon == nullptr || (!is_folder && !has_error)) {
        return mime_icon;
    }

    // gtk3 composites the emblems when it loads the icon, each in a corner of gtk's choosing.
    // Built through the C constructor: Gio::EmblemedIcon::create() sets a property "icon",
    // but GEmblemedIcon's is "gicon", so the base icon would drop and every lookup would fail.
    auto* const icon = g_emblemed_icon_new(mime_icon->gobj(), nullptr);
    auto const add = [icon](Glib::RefPtr<Gio::Icon> const& emblem) {
        if (emblem != nullptr) {
            g_emblemed_icon_add_emblem(G_EMBLEMED_ICON(icon), Gio::Emblem::create(emblem)->gobj());
        }
    };
    if (is_folder) {
        add(gtr_get_mime_type_icon(DirectoryMimeType));
    }
    if (has_error) {
        add(error_emblem_icon());
    }
    return Glib::wrap(G_ICON(icon));
}

#endif

} // namespace

Glib::RefPtr<TorrentIconType> gtr_get_magnet_icon(bool const has_error)
{
    static auto const icons = std::array{
        make_torrent_icon(Gio::ThemedIcon::create("magnet"), false, false),
        make_torrent_icon(Gio::ThemedIcon::create("magnet"), false, true),
    };
    return icons[has_error ? 1U : 0U];
}

Glib::RefPtr<TorrentIconType> gtr_get_torrent_icon(std::string_view const mime_type, bool const is_folder, bool const has_error)
{
    using TorrentIconCache = std::map<std::string, Glib::RefPtr<TorrentIconType>, std::less<>>;
    static auto caches = std::array<TorrentIconCache, 4U>{}; // one per `is_folder` and `has_error` pair

    auto& cache = caches[(is_folder ? 2U : 0U) + (has_error ? 1U : 0U)];
    if (auto const it = cache.find(mime_type); it != std::end(cache)) {
        return it->second;
    }

    auto icon = make_torrent_icon(gtr_get_mime_type_icon(mime_type), is_folder, has_error);
    if (icon != nullptr) {
        cache.try_emplace(std::string{ mime_type }, icon);
    }

    return icon;
}
