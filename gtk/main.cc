// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include "Application.h"
#include "GtkCompat.h"
#include "Macros.h"
#include "Notify.h"
#include "Prefs.h"
#include "Utils.h"

#include <libtransmission-app/app.h>
#include <libtransmission-app/interop.h>
#include <libtransmission-app/prefs-form.h>
#include <libtransmission-app/startup-coordinator.h>
#include <libtransmission-app/units.h>

#include <libtransmission/macros.h>
#include <libtransmission/version.h>

#include <gtkmm.h>

#include <giomm/file.h>
#include <giomm/init.h>

#include <glibmm/i18n.h>
#include <glibmm/init.h>
#include <glibmm/miscutils.h>
#include <glibmm/objectbase.h>
#include <glibmm/optioncontext.h>
#include <glibmm/optionentry.h>
#include <glibmm/optiongroup.h>
#include <glibmm/ustring.h>
#include <glibmm/wrap.h>

#include <fmt/format.h>

#include <cstdio>
#include <iterator> // std::next()
#include <string>
#include <vector>

namespace
{
auto const* const AppName = MY_NAME;

[[nodiscard]] Glib::OptionEntry create_option_entry(
    Glib::ustring const& long_name,
    gchar short_name,
    Glib::ustring const& description)
{
    Glib::OptionEntry entry;
    entry.set_long_name(long_name);
    entry.set_short_name(short_name);
    entry.set_description(description);
    return entry;
}

[[nodiscard]] std::vector<std::string> arguments_of(int const argc, char** const argv)
{
    auto args = std::vector<std::string>{};
    args.reserve(argc > 1 ? argc - 1 : 0);

    for (int i = 1; i < argc; ++i) {
        args.emplace_back(*std::next(argv, i));
    }

    return args;
}
} // namespace

int main(int argc, char** argv)
{
    tr::app::init();

    bindtextdomain(GETTEXT_PACKAGE, TRANSMISSIONLOCALEDIR);
    bind_textdomain_codeset(GETTEXT_PACKAGE, "UTF-8");
    textdomain(GETTEXT_PACKAGE);

    Gio::init();
    Glib::init();
    Glib::set_application_name(TR_PROJ_APPNAME_TITLECASE);

    /* Workaround "..." */
    Gio::File::create_for_path(".");
    Glib::wrap_register(
        g_type_from_name("GLocalFile"),
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        [](GObject* object) -> Glib::ObjectBase* { return new Gio::File(G_FILE(object)); });
    g_type_ensure(Gio::File::get_type());

    std::string config_dir;
    bool show_version = false;
    bool start_paused = false;
    bool start_iconified = false;

    auto const config_dir_option = create_option_entry("config-dir", 'g', _("Where to look for configuration files"));
    auto const paused_option = create_option_entry("paused", 'p', _("Start with all torrents paused"));
    auto const minimized_option = create_option_entry("minimized", 'm', _("Start minimized in notification area"));
    auto const version_option = create_option_entry("version", 'v', _("Show version number and exit"));

    Glib::OptionGroup main_group({}, {});
    main_group.add_entry_filename(config_dir_option, config_dir);
    main_group.add_entry(paused_option, start_paused);
    main_group.add_entry(minimized_option, start_iconified);
    main_group.add_entry(version_option, show_version);

    Glib::OptionContext option_context(_("[torrent files or urls]"));
    option_context.set_main_group(main_group);
#if !GTKMM_CHECK_VERSION(4, 0, 0)
    // Recognize GTK's own options without opening the display.
    // A launch that only hands its torrents to a running instance needs no display,
    // and asking for one where there is none fails the whole launch.
    Gtk::Main::add_gtk_option_group(option_context, false);
#endif

    try {
        option_context.parse(argc, argv);
    } catch (Glib::OptionError const& e) {
        fmt::print(stderr, "{}\n", TR_GLIB_EXCEPTION_WHAT(e));
        fmt::print(
            stderr,
            fmt::runtime(_("Run '{program} --help' to see a full list of available command line options.\n")),
            fmt::arg("program", *argv));
        return 1;
    }

    if (show_version) {
        fmt::print(stderr, "{} {}\n", AppName, LONG_VERSION_STRING);
        return 0;
    }

    tr::app::set_units(
        {
            .speed = { _("B/s"), _("kB/s"), _("MB/s"), _("GB/s"), _("TB/s") },
            .memory = { _("B"), _("KiB"), _("MiB"), _("GiB"), _("TiB") },
            .storage = { _("B"), _("kB"), _("MB"), _("GB"), _("TB") },
            .ratio_none = Q_("None"),
        });

    config_dir = tr::interop::launch_config_dir(config_dir);

    // Hand this launch to an instance already serving this config dir, of either toolkit.
    // GApplication's uniqueness reaches only clients built on this toolkit.
    auto startup_coordinator = std::make_unique<tr::interop::StartupCoordinator>(
        config_dir,
        tr::interop::make_transport(config_dir));
    // Intent comes from the raw argument list, as in the Qt client, so a launch whose torrent
    // arguments were all unreadable reports that rather than present another instance's window.
    // No option here needs this process, so no launch is standalone; `start_iconified` is moot once handed off.
    auto constexpr Standalone = false;
    auto const intent = tr::interop::intent_of(Standalone, argc > 1);

    // Only a Present handoff spends the token, and gtr_activation_token()'s GTK4
    // recovery builds a throwaway GtkApplication, so look it up only when it is wanted.
    auto const activation_token = intent == tr::interop::Intent::Present ? gtr_activation_token() : std::string{};

    if (auto const exit_code = startup_coordinator->delegate(
            intent,
            [argc, argv] { return tr::interop::encode_metainfo_args(arguments_of(argc, argv)); },
            activation_token);
        exit_code) {
        return *exit_code;
    }

    gtr_notify_init();

    auto prefs = tr::app::Prefs{ config_dir };

    start_iconified = tr::app::starts_minimized(prefs, start_iconified);

    auto app = Application{ config_dir, prefs, start_paused, start_iconified, std::move(startup_coordinator) };
    auto const result = app.run(argc, argv);

    // The connection dialog said why no session ran; a launch from a terminal hears it too.
    if (app.configDirIsContended()) {
        return tr::interop::report_config_dir_busy(config_dir);
    }

    return result;
}
