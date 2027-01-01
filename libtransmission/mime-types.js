#!/usr/bin/env node
import fs from 'node:fs';

const copyright =
  `// This file was generated with libtransmission/mime-types.js
// DO NOT EDIT MANUALLY

// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.`;

// https://github.com/jshttp/mime-db
// > If you're crazy enough to use this in the browser, you can just grab
// > the JSON file using jsDelivr. It is recommended to replace master with
// > a release tag as the JSON format may change in the future.
//
// This script keeps it at `master` to pick up any fixes that may have landed.
// If the format changes, we'll just update this script.
const url = 'https://cdn.jsdelivr.net/gh/jshttp/mime-db@master/db.json';

// code-unit order, which matches the C++ byte order the tables are binary-searched in
const compare = (lhs, rhs) => (lhs < rhs ? -1 : lhs > rhs ? 1 : 0);

// Common audio and video types whose first extension in mime-db is a rare spelling,
// mapped to the suffix their files usually have
const preferred_suffix_overrides = {
  'audio/aac': 'aac',
  'audio/mpeg': 'mp3',
  'audio/ogg': 'ogg',
  'video/quicktime': 'mov',
};

async function main() {
  const response = await fetch(url);
  const mime_types = await response.json()

  const extensions = Object.entries(mime_types)
    .reduce((acc, [mime_type, info]) => {
      const { extensions, ...rest } = info;
      for (const extension of extensions || [])
        acc.push({ mime_type, extension, info: rest });
      return acc;
    }, [])
    .sort((lhs, rhs) => {
      // Sort by extension
      const extension_order = compare(lhs.extension, rhs.extension);
      if (extension_order !== 0)
        return extension_order;

      // Prefer entries that has a trusted source
      const lhs_has_source = lhs.info?.source ? 0 : 1;
      const rhs_has_source = rhs.info?.source ? 0 : 1;
      const has_source = lhs_has_source - rhs_has_source;
      if (has_source !== 0)
        return has_source;

      // Prefer a specific type over the generic octet stream
      const lhs_is_octet = lhs.mime_type === 'application/octet-stream' ? 1 : 0;
      const rhs_is_octet = rhs.mime_type === 'application/octet-stream' ? 1 : 0;
      const is_octet = lhs_is_octet - rhs_is_octet;
      if (is_octet !== 0)
        return is_octet;

      // Prefer iana source
      const lhs_is_iana = lhs.info?.source === 'iana' ? 0 : 1;
      const rhs_is_iana = rhs.info?.source === 'iana' ? 0 : 1;
      return lhs_is_iana - rhs_is_iana;
    })
    .filter(({ extension }, pos, arr) => pos === 0 || extension !== arr[pos - 1].extension)
    // https://github.com/transmission/transmission/issues/5965#issuecomment-1704421231
    // An mp4 file's correct mime-type depends on the codecs used in the file,
    // which we have no way of inspecting and which might not be downloaded yet.
    // Let's use `video/mp4` since that's by far the most common use case for torrents.
    .map((entry) => (entry.mime_type === 'application/mp4' ? { ...entry, mime_type: 'video/mp4' } : entry));

  const mime_type_of = new Map(extensions.map(({ extension, mime_type }) => [extension, mime_type]));
  for (const [mime_type, extension] of Object.entries(preferred_suffix_overrides)) {
    if (mime_type_of.get(extension) !== mime_type)
      throw new Error(`preferred suffix '${extension}' does not map to '${mime_type}'`);
  }

  // Each type's preferred suffix: its override, else the first of its mime-db
  // extensions that maps back to it
  const preferred_suffix = (mime_type) => {
    const suffix =
      preferred_suffix_overrides[mime_type] ??
      mime_types[mime_type].extensions.find((extension) => mime_type_of.get(extension) === mime_type);
    if (suffix === undefined)
      throw new Error(`none of the mime-db extensions of '${mime_type}' maps back to it`);
    return suffix;
  };

  const to_line = ({ extension, mime_type }) => `    { .suffix = R"(${extension})", .mime_type = R"(${mime_type})" },`;
  const mime_type_lines = extensions.map(to_line).join('\n').trim();
  const preferred_suffix_lines = [...new Set(mime_type_of.values())]
    .sort(compare)
    .map((mime_type) => to_line({ extension: preferred_suffix(mime_type), mime_type }))
    .join('\n')
    .trim();

  fs.writeFileSync('mime-types.h', `${copyright}

#pragma once

#include <array>
#include <string_view>

struct mime_type_suffix {
    std::string_view suffix;
    std::string_view mime_type;
};

// sorted by suffix
inline auto constexpr MimeTypeSuffixes = std::to_array<mime_type_suffix>({
    ${mime_type_lines}
});

// each mime type's preferred suffix, sorted by mime type
inline auto constexpr MimeTypePreferredSuffixes = std::to_array<mime_type_suffix>({
    ${preferred_suffix_lines}
});
`);
}

main().catch(console.error);
