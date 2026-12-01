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
#     previous release's (a downgrade past a schema bump loses the configuration), and dev-1's
#     minimum image (tools/board/min-image).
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
floor=$(git show "$commit:tools/board/min-image" | grep -vE '^#|^$' | tail -1)
echo "- dev-1's minimum image (tools/board/min-image): \`$floor\`."
echo
echo "### Images"
echo
echo "- Every image is an optimised build: Release (\`-O3\`), minsize MinSizeRel (\`-Os\`)."
echo "- \`sos-$tag-<preset>.uf2\`, \`.bin\`, \`.elf\` for release, minsize, offline, pico2 and headless:"
echo "  **unsigned**. A board with secure boot runs only an image signed with its key: seal one"
echo "  for your board from its \`.unsealed.elf\` with \`tools/release/seal.sh\` in the tools"
echo "  tarball, which needs picotool 2.3.1 and the arm-none-eabi binutils on your machine"
echo "  (docs/releasing.md, \"Seal a release for your board\")."
echo "  The \`.elf\` keeps the symbols for addr2line against a fault record."
echo "- \`sos-$tag-release-dev-INSECURE.*\`: the release preset signed with the **public**"
echo "  development key (keys/dev-INSECURE-1.pem), for development boards that trust it only."
echo "- \`sos-$tag-man.bundle\`, \`sos-$tag-tz.bundle\`: \`man install --from\`, \`time zone install --from\`."
echo "- \`sos-$tag-tools.tar.gz\`: flash.sh, provision.sh, seal.sh, tools/board/ and tools/host/."
echo
echo "Check what you downloaded:"
echo
echo '```sh'
echo "sha256sum -c --ignore-missing SHA256SUMS"
echo "gh attestation verify sos-$tag-release.uf2 --repo $repo"
echo '```'
echo
echo "### Dependencies"
echo
cat "$deps"
