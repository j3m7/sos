#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The curated part of a release's notes (issue #658); GitHub appends the generated list of pull
# requests after it (gh release create --generate-notes). In order:
#
#   - The tag's message past its subject line: the upgrade notes and known issues you write when
#     you tag (docs/releasing.md). The gate refuses a tag without them.
#   - Upgrade facts read from the tree: the config schema this release writes, against the
#     previous release's (a downgrade past a schema bump loses the configuration). A board's
#     minimum image is the machine's (boards.conf, docs/development.md), not the release's.
#   - Which image is which, and how to check them.
#   - The dependency table (tools/release/deps.sh's output, DEPS).
#
#   tools/release/notes.sh TAG COMMIT DEPS > notes.md

set -euo pipefail
cd "$(dirname "$0")/../.."

if [[ $# -ne 3 ]]; then
    sed -n '17,17p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
fi
tag=$1 commit=$2 deps=$3
repo=${GITHUB_REPOSITORY:-j3m7/sos}

# schema <rev>: the config schema the firmware at <rev> writes (src/core/config.h, the normal
# build's, not the test bump's); empty before the define existed.
schema() {
    git show "$1:src/core/config.h" 2>/dev/null |
        sed -nE 's/^#define CONFIG_SCHEMA ([0-9]+)$/\1/p' | head -1
}

echo "## SOS $tag"
echo
if [[ $(git cat-file -t "refs/tags/$tag" 2>/dev/null) == tag ]]; then
    git cat-file tag "refs/tags/$tag" | sed -e '1,/^$/d' -e '/^-----BEGIN .* SIGNATURE-----$/,$d' |
        sed '1d'
else
    echo "_(No tag message: a dry run.)_"
fi
echo
echo "### Upgrade facts"
echo
now=$(schema "$commit")
prev=$(git describe --tags --abbrev=0 --match 'v[0-9]*' "$commit^" 2>/dev/null || true)
echo "- Saved configuration: this release writes config schema ${now:-?}."
if [[ -z $prev ]]; then
    echo "- The first release: no earlier one to compare with."
else
    was=$(schema "$prev")
    if [[ -n $now && $now == "$was" ]]; then
        echo "- $prev wrote the same schema: going back to $prev keeps the configuration."
    else
        echo "- **$prev wrote schema ${was:-older}: going back to $prev or older loses the saved configuration** (back up the config sectors first, docs/configuration.md)."
    fi
fi
echo
echo "### Images"
echo
echo "- \`sos-$tag-offline.*\` (Pico 2 W without networking) and \`sos-$tag-pico2.*\` (plain Pico 2):"
echo "  \`.uf2\`, \`.bin\`, \`.elf\`, optimised (Release, \`-O2\`) and **unsigned**. A board with secure"
echo "  boot runs only an image signed with its key: seal one for your board from its"
echo "  \`.unsealed.elf\` with \`tools/release/seal.sh\` in the tools tarball, which needs picotool"
echo "  2.3.1 and the arm-none-eabi binutils on your machine (docs/releasing.md, \"Seal a release for"
echo "  your board\"). The \`.elf\` keeps the symbols for addr2line against a fault record."
echo "- **No image with Wi-Fi is published.** The Wi-Fi driver's licenses allow redistribution only"
echo "  with Raspberry Pi chips, or only for non-commercial use, which may conflict with the GPL"
echo "  (THIRD_PARTY.md). Build one yourself from this tag: \`tools/release/build.sh release $tag dist\`"
echo "  (docs/building.md)."
echo "- \`sos-$tag-man.bundle\`, \`sos-$tag-tz.bundle\`: \`man install --from\`, \`time zone install --from\`."
echo "- \`sos-$tag-tools.tar.gz\`: flash.sh, provision.sh, seal.sh, tools/board/ and tools/host/."
echo "- \`sos-$tag-licenses.tar.gz\`: SOS's license, THIRD_PARTY.md and the license of each library"
echo "  the images are built from. They come with the images: keep them with any copy you pass on."
echo
echo "Check what you downloaded:"
echo
echo '```sh'
echo "sha256sum -c --ignore-missing SHA256SUMS"
echo "gh attestation verify sos-$tag-offline.uf2 --repo $repo"
echo '```'
echo
echo "### Dependencies"
echo
echo "The libraries the release was built from; each image links the ones its features use."
echo
cat "$deps"
