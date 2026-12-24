#!/usr/bin/env bash

# Generate files to be included: only overwrite them if changed so make
# won't rebuild everything unless necessary
replace_if_differs() {
  if cmp "$1" "$2" > /dev/null 2>&1; then
    rm -f "$1"
  else
    mv -f "$1" "$2"
  fi
}

read_header_define() {
  local header="$1"
  local name="$2"
  local value
  value=$(sed -nE "s/^#define[[:space:]]+${name}[[:space:]]+\"([^\"]+)\".*/\1/p" "$header")
  if [ -z "$value" ]; then
    echo "error: failed to read ${name} from ${header}" >&2
    exit 1
  fi
  printf '%s' "$value"
}

echo "creating libtransmission/version.h"

major_version=$(grep 'set[(]TR_VERSION_MAJOR' CMakeLists.txt | cut -d \" -f 2)
minor_version=$(grep 'set[(]TR_VERSION_MINOR' CMakeLists.txt | cut -d \" -f 2)
patch_version=$(grep 'set[(]TR_VERSION_PATCH' CMakeLists.txt | cut -d \" -f 2)
beta_number=$(grep 'set[(]TR_VERSION_BETA_NUMBER' CMakeLists.txt | cut -d \" -f 2)
if grep -q 'set[(]TR_VERSION_DEV TRUE)' CMakeLists.txt; then
  is_dev=true
else
  is_dev=false
fi
if [ "$is_dev" != true ] && [ -z "${beta_number}" ]; then
  release_number=1
fi

# derived from above: semver version string. https://semver.org/
# '4.0.0-beta.1'
# '4.0.0-beta.1.dev' (a dev release between beta 1 and 2)
# '4.0.0-beta.2'
# '4.0.0'
semver="${major_version}.${minor_version}.${patch_version}"
if [ "$is_dev" = true ] || [ -n "${beta_number}" ]; then
  semver="${semver}-"
  if [ -n "${beta_number}" ]; then
    semver="${semver}beta.${beta_number}"
  fi
  if [ "$is_dev" = true ] && [ -n "${beta_number}" ]; then
    semver="${semver}."
  fi
  if [ "$is_dev" = true ]; then
    semver="${semver}dev";
  fi
fi

# client name and version in the session's HTTP User-Agent and BEP 10 handshake
if [ -n "${TR_USER_AGENT_NAME:-}" ]; then
  user_agent_name="${TR_USER_AGENT_NAME}"
else
  user_agent_name="$(read_header_define libtransmission/macros.h TR_PROJ_APPNAME_TITLECASE)" || exit 1
fi
user_agent_version="${TR_USER_AGENT_VERSION:-${semver}}"

# derived from above: peer-id prefix. https://www.bittorrent.org/beps/bep_0020.html
# chars 4, 5, 6 are major, minor, patch in https://en.wikipedia.org/wiki/Base62
# char 7 is '0' for a stable release, 'B' for a beta release, or 'Z' for a dev build
# '-RE400B-' (4.0.0 Beta)
# '-RE400Z-' (4.0.0 Dev)
# '-RE4000-' (4.0.0)
if [ -n "${TR_PEER_ID_PREFIX:-}" ]; then
  peer_id_prefix="${TR_PEER_ID_PREFIX}"
else
  BASE62=($(echo {0..9} {A..Z} {a..z}))
  peer_id_code="$(read_header_define libtransmission/macros.h TR_PROJ_PEER_ID_CODE)" || exit 1
  peer_id_prefix="-${peer_id_code}${BASE62[$(( 10#$major_version ))]}${BASE62[$(( 10#$minor_version ))]}${BASE62[$(( 10#$patch_version ))]}"
  if [ "$is_dev" = true ]; then
    peer_id_prefix="${peer_id_prefix}Z"
  elif [ -n "${beta_number}" ]; then
    peer_id_prefix="${peer_id_prefix}B"
  else
    peer_id_prefix="${peer_id_prefix}0"
  fi
  peer_id_prefix="${peer_id_prefix}-"
fi

vcs_revision=
vcs_revision_file=REVISION

if [ -n "$JENKINS_URL" ] && [ -n "$GIT_COMMIT" ]; then
  vcs_revision=$GIT_COMMIT
elif [ -n "$TEAMCITY_PROJECT_NAME" ] && [ -n "$BUILD_VCS_NUMBER" ]; then
  vcs_revision=$BUILD_VCS_NUMBER
elif [ -e ".git" ] && type git > /dev/null 2>&1; then
  vcs_revision=$(git rev-list --max-count=1 HEAD)
elif [ -f "$vcs_revision_file" ]; then
  vcs_revision=$(cat "$vcs_revision_file")
fi

if [ -n "$vcs_revision" ]; then
  [ -f "$vcs_revision_file" ] && [ "$(cat "$vcs_revision_file")" = "$vcs_revision" ] || echo "$vcs_revision" > "$vcs_revision_file"
else
  vcs_revision=0
  rm -f "$vcs_revision_file"
fi

vcs_revision=$(echo $vcs_revision | head -c10)

curl_minimum_major=$(sed -E -n 's/set\(CURL_MINIMUM_MAJOR ([[:digit:]]+)\)/\1/p' CMakeLists.txt)
curl_minimum_minor=$(sed -E -n 's/set\(CURL_MINIMUM_MINOR ([[:digit:]]+)\)/\1/p' CMakeLists.txt)
curl_minimum_patch=$(sed -E -n 's/set\(CURL_MINIMUM_PATCH ([[:digit:]]+)\)/\1/p' CMakeLists.txt)
curl_minimum="${curl_minimum_major}.${curl_minimum_minor}.${curl_minimum_patch}"
curl_minimum_version_num=$(printf '%#x' $((${curl_minimum_major} << 16 | ${curl_minimum_minor} << 8 | ${curl_minimum_patch})))

cat > libtransmission/version.h.new << EOF
#pragma once

#define TR_PEER_ID_PREFIX         "${peer_id_prefix}"
#define TR_USER_AGENT_NAME        "${user_agent_name}"
#define TR_USER_AGENT_VERSION     "${user_agent_version}"
#define TR_USER_AGENT             "${user_agent_name}/${user_agent_version}"
#define SHORT_VERSION_STRING      "${semver}"
#define LONG_VERSION_STRING       "${semver} (${vcs_revision})"
#define VERSION_STRING_INFOPLIST  ${semver}
#define BUILD_STRING_INFOPLIST    $((major_version + 14714)).${minor_version}.$((patch_version * 100 + release_number * 99 + beta_number))
#define MAJOR_VERSION             ${major_version}
#define MINOR_VERSION             ${minor_version}
#define PATCH_VERSION             ${patch_version}

#define TR_CURL_MINIMUM_VERSION      "${curl_minimum}"
#define TR_CURL_MINIMUM_VERSION_NUM  ${curl_minimum_version_num}
EOF

replace_if_differs libtransmission/version.h.new libtransmission/version.h
