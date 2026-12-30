// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint> // uint16_t
#include <string_view>
#include <utility> // std::pair
#include <vector>

// What `tr_urlParse()` returns. Its views point into the URL that was parsed.
struct tr_url_parsed_t {
    // http://example.com:80/over/there?name=ferret#nose

    std::string_view scheme; // "http"
    std::string_view authority; // "example.com:80"
    std::string_view host; // "example.com"
    std::string_view host_wo_brackets; // "example.com" ("[::1]" -> "::1")
    std::string_view sitename; // "example"
    std::string_view path; // /"over/there"
    std::string_view query; // "name=ferret"
    std::string_view fragment; // "nose"
    std::string_view full; // "http://example.com:80/over/there?name=ferret#nose"
    uint16_t port = 0;

    // returns a vector of key,val pairs, e.g.
    // `first=hello&second=world` -> [<"first","hello">,<"second","world">]
    [[nodiscard]] std::vector<std::pair<std::string_view, std::string_view>> query_entries() const;
};
