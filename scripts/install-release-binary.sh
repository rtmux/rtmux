#!/bin/sh

# Install one binary out of a GitHub release, checked against the digest the
# release records.
#
# The digest is read from the API rather than pinned here, so an upstream
# republish needs no edit; it checks the transfer, since the digest does not
# come from the CDN path the tarball travels. It does not freeze a version:
# that is the caller's choice, which is why the tag is an argument.
#
# A CI installer, not a general one: it writes to /usr/local/bin through sudo,
# which a runner's PATH already covers and a runner grants without a password.
# It needs gh (with GH_TOKEN set), jq, curl and sha256sum.

set -eu

if [ "$#" -ne 4 ]; then
    echo "usage: ${0##*/} REPO TAG ASSET BINARY" >&2
    exit 2
fi

repo=$1
tag=$2
asset=$3
binary=$4

meta=$(gh api "repos/$repo/releases/tags/$tag")

digest=$(printf '%s' "$meta" |
    jq -r --arg n "$asset" '.assets[] | select(.name == $n) | .digest // ""')
url=$(printf '%s' "$meta" |
    jq -r --arg n "$asset" \
        '.assets[] | select(.name == $n) | .browser_download_url // ""')
if [ -z "$digest" ] || [ -z "$url" ]; then
    echo "no digest or download URL recorded for $asset" >&2
    exit 1
fi

archive=$(mktemp)
trap 'rm -f "$archive"' EXIT

curl -fsSL -o "$archive" "$url"
echo "${digest#sha256:}  $archive" | sha256sum -c -

# BINARY is its path inside the archive; one inside a directory still lands in
# /usr/local/bin under its own name.
depth=$(printf '%s' "$binary" | tr -cd / | wc -c)
sudo tar -xzf "$archive" -C /usr/local/bin --strip-components="$depth" "$binary"
