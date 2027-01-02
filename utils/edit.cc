// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstdio> // stderr
#include <cstdlib> // EXIT_FAILURE
#include <string>
#include <string_view>
#include <utility> // std::move
#include <vector>

#include <fmt/format.h>

#include <libtransmission/error.h>
#include <libtransmission/log.h>
#include <libtransmission/macros.h>
#include <libtransmission/tr-getopt.h>
#include <libtransmission/utils.h>
#include <libtransmission/variant.h>
#include <libtransmission/version.h>

#define MY_NAME TR_PROJ_APPNAME "-edit"

namespace
{
auto constexpr MyName = MY_NAME;
auto constexpr Usage = "Usage: " MY_NAME " [options] torrent-file(s)";

struct app_options {
    std::vector<std::string_view> files;
    char const* add = nullptr;
    char const* deleteme = nullptr;
    std::array<char const*, 2> replace;
    char const* source = nullptr;
    bool show_version = false;
};

using Arg = tr_option::Arg;
auto constexpr Options = std::to_array<tr_option>({
    { .val = 'a',
      .longName = "add",
      .description = "Add a tracker's announce URL",
      .shortName = "a",
      .arg = Arg::Required,
      .argName = "<url>" },
    { .val = 'd',
      .longName = "delete",
      .description = "Delete a tracker's announce URL",
      .shortName = "d",
      .arg = Arg::Required,
      .argName = "<url>" },
    { .val = 'r',
      .longName = "replace",
      .description = "Search and replace a substring in the announce URLs",
      .shortName = "r",
      .arg = Arg::Required,
      .argName = "<old> <new>" },
    { .val = 's',
      .longName = "source",
      .description = "Set the source",
      .shortName = "s",
      .arg = Arg::Required,
      .argName = "<source>" },
    { .val = 'V',
      .longName = "version",
      .description = "Show version number and exit",
      .shortName = "V",
      .arg = Arg::None,
      .argName = nullptr },
    { .val = 0, .longName = nullptr, .description = nullptr, .shortName = nullptr, .arg = Arg::None, .argName = nullptr },
});

[[nodiscard]] int parse_command_line(app_options& opts, int argc, char const* const* argv)
{
    int c = {};
    char const* optarg = nullptr;

    while ((c = tr_getopt(Usage, argc, argv, std::data(Options), &optarg)) != TR_OPT_DONE) {
        switch (c) {
        case 'a':
            opts.add = optarg;
            break;

        case 'd':
            opts.deleteme = optarg;
            break;

        case 'r':
            if (*optarg == '\0') {
                return 1;
            }
            opts.replace[0] = optarg;
            c = tr_getopt(Usage, argc, argv, std::data(Options), &optarg);

            if (c != TR_OPT_UNK) {
                return 1;
            }

            opts.replace[1] = optarg;
            break;

        case 's':
            opts.source = optarg;
            break;

        case 'V':
            opts.show_version = true;
            break;

        case TR_OPT_UNK:
            opts.files.emplace_back(optarg);
            break;

        default:
            return 1;
        }
    }

    return 0;
}

[[nodiscard]] bool remove_url(tr_variant& metainfo, std::string_view url)
{
    auto* const map = metainfo.get_if<tr_variant::Map>();
    if (map == nullptr) {
        return false;
    }

    bool changed = false;

    if (auto sv_opt = map->value_if<std::string_view>(TR_KEY_announce); sv_opt && url == *sv_opt) {
        fmt::print("\tRemoved '{:s}' from 'announce'\n", *sv_opt);
        map->erase(TR_KEY_announce);
        changed = true;
    }

    if (auto* al_vec = map->find_if<tr_variant::Vector>(TR_KEY_announce_list); al_vec != nullptr) {
        int tier_index = 0;

        for (auto tier_it = al_vec->begin(); tier_it != al_vec->end();) {
            auto* const tier_vec = tier_it->get_if<tr_variant::Vector>();
            if (tier_vec == nullptr) {
                ++tier_it;
                ++tier_index;
                continue;
            }

            for (auto node_it = tier_vec->begin(); node_it != tier_vec->end();) {
                if (auto sv_opt = node_it->value_if<std::string_view>(); sv_opt && url == *sv_opt) {
                    fmt::print("\tRemoved '{:s}' from 'announce-list' tier #{:d}\n", *sv_opt, tier_index + 1);
                    node_it = tier_vec->erase(node_it);
                    changed = true;
                } else {
                    ++node_it;
                }
            }

            if (tier_vec->empty()) {
                fmt::print("\tNo URLs left in tier #{:d}... removing tier\n", tier_index + 1);
                tier_it = al_vec->erase(tier_it);
            } else {
                ++tier_it;
                ++tier_index;
            }
        }

        if (al_vec->empty()) {
            fmt::print("\tNo tiers left... removing announce-list\n");
            map->erase(TR_KEY_announce_list);
        }
    }

    /* if we removed the "announce" field and there's still another track left,
     * use it as the "announce" field */
    if (changed && !map->value_if<std::string_view>(TR_KEY_announce)) {
        if (auto* al_vec = map->find_if<tr_variant::Vector>(TR_KEY_announce_list); al_vec != nullptr && !al_vec->empty()) {
            if (auto* const tier_vec = al_vec->front().get_if<tr_variant::Vector>();
                tier_vec != nullptr && !tier_vec->empty()) {
                if (auto sv_opt = tier_vec->front().value_if<std::string_view>()) {
                    (*map)[TR_KEY_announce] = std::string_view{ *sv_opt };
                    fmt::print("\tAdded '{:s}' to announce\n", *sv_opt);
                }
            }
        }
    }

    return changed;
}

[[nodiscard]] auto replace_substr(std::string_view str, std::string_view oldval, std::string_view newval)
{
    auto ret = std::string{};

    while (!std::empty(str)) {
        auto const pos = str.find(oldval);
        ret += str.substr(0, pos);
        if (pos == std::string_view::npos) {
            break;
        }
        ret += newval;
        str.remove_prefix(pos + std::size(oldval));
    }

    return ret;
}

[[nodiscard]] bool replace_url(tr_variant& metainfo, std::string_view oldval, std::string_view newval)
{
    auto* const map = metainfo.get_if<tr_variant::Map>();
    if (map == nullptr) {
        return false;
    }

    bool changed = false;

    if (auto sv_opt = map->value_if<std::string_view>(TR_KEY_announce); sv_opt && sv_opt->contains(oldval)) {
        auto const newstr = replace_substr(*sv_opt, oldval, newval);
        fmt::print("\tReplaced in 'announce': '{:s}' --> '{:s}'\n", *sv_opt, newstr);
        (*map)[TR_KEY_announce] = std::string_view{ newstr };
        changed = true;
    }

    if (auto* const al_vec = map->find_if<tr_variant::Vector>(TR_KEY_announce_list); al_vec != nullptr) {
        int tier_count = 0;

        for (auto& tier_variant : *al_vec) {
            if (auto* const tier_vec = tier_variant.get_if<tr_variant::Vector>()) {
                for (auto& node : *tier_vec) {
                    if (auto sv_opt = node.value_if<std::string_view>(); sv_opt && sv_opt->contains(oldval)) {
                        auto const newstr = replace_substr(*sv_opt, oldval, newval);
                        fmt::print(
                            "\tReplaced in 'announce-list' tier #{:d}: '{:s}' --> '{:s}'\n",
                            tier_count + 1,
                            *sv_opt,
                            newstr);
                        node = std::string_view{ newstr };
                        changed = true;
                    }
                }
            }

            ++tier_count;
        }
    }

    return changed;
}
[[nodiscard]] bool announce_list_has_url(tr_variant::Vector const& announce_list, std::string_view url)
{
    for (auto const& tier_variant : announce_list) {
        if (auto const* const tier_vec = tier_variant.get_if<tr_variant::Vector>()) {
            for (auto const& node : *tier_vec) {
                if (auto sv_opt = node.value_if<std::string_view>(); sv_opt && *sv_opt == url) {
                    return true;
                }
            }
        }
    }

    return false;
}

[[nodiscard]] bool add_url(tr_variant& metainfo, std::string_view url)
{
    auto* const map = metainfo.get_if<tr_variant::Map>();
    if (map == nullptr) {
        return false;
    }

    bool changed = false;
    auto const announce_opt = map->value_if<std::string_view>(TR_KEY_announce);
    auto* al_vec = map->find_if<tr_variant::Vector>(TR_KEY_announce_list);
    bool const had_announce = announce_opt.has_value();
    bool const had_announce_list = al_vec != nullptr;

    if (!had_announce && !had_announce_list) {
        /* this new tracker is the only one, so add it to "announce"... */
        fmt::print("\tAdded '{:s}' in 'announce'\n", url);
        (*map)[TR_KEY_announce] = std::string_view{ url };
        changed = true;
    } else {
        if (!had_announce_list) {
            /* we're moving from an 'announce' to an 'announce-list',
             * so copy the old announce URL to the list.
             * Copy it before inserting the list into the map:
             * the insertion can relocate the string that announce_opt views. */
            auto list = tr_variant::Vector{};
            list.reserve(2U);
            list.emplace_back(tr_variant::make_vector(1))
                .get_if<tr_variant::Vector>()
                ->emplace_back(std::string_view{ *announce_opt });
            al_vec = map->insert_or_assign(TR_KEY_announce_list, std::move(list)).first.get_if<tr_variant::Vector>();
            changed = true;
        }

        /* If the user-specified URL isn't in the announce list yet, add it */
        if (!announce_list_has_url(*al_vec, url)) {
            al_vec->emplace_back(tr_variant::make_vector(1))
                .get_if<tr_variant::Vector>()
                ->emplace_back(std::string_view{ url });
            fmt::print("\tAdded '{:s}' to 'announce-list' tier #{:d}\n", url, al_vec->size());
            changed = true;
        }
    }

    return changed;
}

[[nodiscard]] bool set_source(tr_variant& metainfo, std::string_view source_value)
{
    auto* const map = metainfo.get_if<tr_variant::Map>();
    if (map == nullptr) {
        return false;
    }

    auto const current_source_opt = map->value_if<std::string_view>(TR_KEY_source);

    if (!current_source_opt) {
        fmt::print("\tAdded '{:s}' as source\n", source_value);
        (*map)[TR_KEY_source] = std::string_view{ source_value };
        return true;
    }

    if (*current_source_opt != source_value) {
        fmt::print("\tUpdated source: '{:s}' -> '{:s}'\n", *current_source_opt, source_value);
        (*map)[TR_KEY_source] = std::string_view{ source_value };
        return true;
    }

    return false;
}
} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape)
int tr_main(int argc, char** argv)
{
    tr_locale_set_global("");

    int changed_count = 0;

    tr_logSetLevel(TR_LOG_ERROR);

    auto options = app_options{};
    if (parse_command_line(options, argc, argv) != 0) {
        tr_getopt_usage(MyName, Usage, std::data(Options));
        return EXIT_FAILURE;
    }

    if (options.show_version) {
        fmt::print(stderr, "{:s} {:s}\n", MyName, LONG_VERSION_STRING);
        return EXIT_SUCCESS;
    }

    if (std::empty(options.files)) {
        fmt::print(stderr, "ERROR: No torrent files specified.\n");
        tr_getopt_usage(MyName, Usage, std::data(Options));
        fmt::print(stderr, "\n");
        return EXIT_FAILURE;
    }

    if (options.add == nullptr && options.deleteme == nullptr && options.replace[0] == nullptr && options.source == nullptr) {
        fmt::print(stderr, "ERROR: Must specify -a, -d, -r or -s\n");
        tr_getopt_usage(MyName, Usage, std::data(Options));
        fmt::print(stderr, "\n");
        return EXIT_FAILURE;
    }

    auto serde = tr_variant_serde::benc();
    for (auto const& filename : options.files) {
        bool changed = false;

        fmt::print("{:s}\n", filename);

        auto otop = serde.parse_file(filename);
        if (!otop) {
            fmt::print("\tError reading file: {:s}\n", serde.error_.message());
            continue;
        }
        auto& top = *otop;

        if (options.deleteme != nullptr) {
            changed |= remove_url(top, options.deleteme);
        }

        if (options.add != nullptr) {
            changed = add_url(top, options.add);
        }

        if (options.replace[0] != nullptr && options.replace[1] != nullptr) {
            changed |= replace_url(top, options.replace[0], options.replace[1]);
        }

        if (options.source != nullptr) {
            changed = set_source(top, options.source);
        }

        if (changed) {
            ++changed_count;
            serde.to_file(top, filename);
        }
    }

    fmt::print("Changed {:d} files\n", changed_count);

    return EXIT_SUCCESS;
}
