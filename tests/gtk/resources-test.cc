// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <string>
#include <string_view>

#include <giomm/resource.h>

#include <gtest/gtest.h>

#include <libtransmission/converters.h>
#include <libtransmission/variant.h>

#include <libtransmission-app/converters.h>
#include <libtransmission-app/display-modes.h>

#include "Utils.h"

using namespace std::literals;

// The client adds its resources' icons/ to the icon theme and asks for its icon by name,
// so the embedded copy must sit there under that name, in the theme's directory layout.
TEST(ResourcesTest, embedsAppIconUnderItsName)
{
    auto const path = gtr_get_full_resource_path("icons/scalable/apps/" TR_GTK_ICON_NAME ".svg");
    EXPECT_TRUE(Gio::Resource::get_file_exists_global_nothrow(path)) << path;
}

// Choosing a sort item sets the `sort_mode` pref to the item's target.
TEST(ResourcesTest, everySortMenuTargetIsASortMode)
{
    auto const path = gtr_get_full_resource_path("transmission-menus.ui");
    auto const bytes = Gio::Resource::lookup_data_global(path);
    auto size = gsize{};
    auto const* const data = static_cast<char const*>(bytes->get_data(size));
    auto xml = std::string_view{ data, size };

    auto constexpr ItemEnd = "</item>"sv;
    auto constexpr TargetBegin = R"(<attribute name="target">)"sv;

    auto n_targets = 0;
    for (auto end = xml.find(ItemEnd); end != std::string_view::npos; end = xml.find(ItemEnd)) {
        auto item = xml.substr(0U, end);
        xml.remove_prefix(end + std::size(ItemEnd));

        if (!item.contains(">win.sort-torrents<"sv)) {
            continue;
        }

        auto const begin = item.find(TargetBegin);
        ASSERT_NE(std::string_view::npos, begin) << item;
        item.remove_prefix(begin + std::size(TargetBegin));
        auto const target = item.substr(0U, item.find('<'));

        EXPECT_TRUE(tr::serializer::to_value<tr::app::SortMode>(tr_variant{ target })) << target;
        ++n_targets;
    }

    EXPECT_LT(0, n_targets);
}
