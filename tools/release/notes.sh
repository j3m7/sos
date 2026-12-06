#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The curated part of a release's notes (issue #658); GitHub appends the generated list of pull
# requests after it (gh release create --generate-notes). In order:
#
#   - The tag's message past its subject line: the upgrade notes and known issues you write when
#     you tag (docs/releasing.md). The gate refuses a tag without them.
#   - Upgrade facts read from the tree: the config schema this release writes, against the last
#     release's that isn't a candidate (and, for a candidate, the candidate before it): a
#     downgrade past a schema bump loses the configuration. A board's
#     minimum image is the machine's (boards.conf, docs/development.md), not the release's.
#   - Which image is which, and how to check them: the tag's signature (against main's
#     keys/allowed_signers, as the gate takes them), then every file's attestation, pinned to
#     the release workflow at the tag and to the commit the signed tag names.
#   - The dependency table (tools/release/deps.sh's output, DEPS).
#
#   tools/release/notes.sh TAG COMMIT DEPS > notes.md
#
# COMMIT is any revision (the workflow passes HEAD, the tag checked out); the notes print it as
# the full hash a reader's `tag -v` check prints. With a real tag it must be the tag's commit.

set -euo pipefail
usage='tools/release/notes.sh TAG COMMIT DEPS > notes.md'
cd "$(dirname "$0")/../.."

if [[ $# -ne 3 ]]; then
    echo "usage: $usage" >&2
    exit 2
fi
tag=$1 commit=$2 deps=$3
commit=$(git rev-parse --verify --quiet "$commit^{commit}") ||
    { echo "notes: no commit $2" >&2; exit 1; }
tagged=$(git rev-parse --verify --quiet "refs/tags/$tag^{commit}" || true)
if [[ -n $tagged && $tagged != "$commit" ]]; then
    echo "notes: $tag names ${tagged:0:12}, not ${commit:0:12}" >&2
    exit 1
fi
repo=${GITHUB_REPOSITORY:-j3m7/sos}
# The release signing key's fingerprint, for the tag check the notes print.
fpr=$(ssh-keygen -lf keys/release-signing.pub | awk '{print $2}')
[[ $fpr == SHA256:* ]] || { echo "notes: no fingerprint for keys/release-signing.pub" >&2; exit 1; }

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
# Compared with the last release that isn't a candidate: where people upgrade from. A candidate
# is also compared with the candidate before it, if there is one since that release.
release=$(git describe --tags --abbrev=0 --match 'v[0-9]*' --exclude '*-rc.*' "$commit^" 2>/dev/null || true)
prevs=()
[[ -n $release ]] && prevs+=("$release")
if [[ $tag == *-rc.* ]]; then
    cand=$(git describe --tags --abbrev=0 --match 'v[0-9]*-rc.*' "$commit^" 2>/dev/null || true)
    # Only one made after that release: not the candidate the release itself was tagged on.
    if [[ -n $cand ]] && { [[ -z $release ]] || ! git merge-base --is-ancestor "$cand" "$release"; }; then
        prevs+=("$cand")
    fi
fi
echo "- Saved configuration: this release writes config schema ${now:-?}."
if [[ -z $release ]]; then
    echo "- The first release: no earlier one to compare with."
fi
for prev in "${prevs[@]}"; do
    was=$(schema "$prev")
    if [[ -n $now && $now == "$was" ]]; then
        echo "- $prev wrote the same schema: going back to $prev keeps the configuration."
    else
        echo "- **$prev wrote schema ${was:-older}: going back to $prev or older loses the saved configuration** (back up the config sectors first, docs/configuration.md)."
    fi
done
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
echo "- \`sos-$tag-man.tar.gz\`, \`sos-$tag-tz.bundle\`: \`man install --from\`, \`timectl zone install --from\`."
echo "- \`sos-$tag-tools.tar.gz\`: flash.sh, provision.sh, seal.sh, tools/board/ and tools/host/."
echo "- \`sos-$tag-licenses.tar.gz\`: SOS's license, THIRD_PARTY.md and the license of each library"
echo "  the images are built from. They come with the images: keep them with any copy you pass on."
echo
echo "Check what you downloaded, in the directory with the files. First the tag: it is signed with"
echo "the release key, and it names the commit this release was built from. With a clone of the"
echo "repository beside the files (\`sos\`):"
echo
echo '```sh'
echo "git clone -q https://github.com/$repo sos"
echo "git -C sos fetch -q origin tag $tag"
echo "git -C sos show origin/main:keys/allowed_signers >release_signers"
echo "commit="
echo "git -C sos -c gpg.ssh.allowedSignersFile=\"\$PWD/release_signers\" tag -v $tag &&"
echo "    commit=\$(git -C sos rev-parse \"$tag^{commit}\") && echo \"\$commit\""
echo '```'
echo
echo "It should say \`Good \"git\" signature for sos-release with ED25519 key $fpr\`"
echo "(the key \`keys/README.md\` names), then print \`$commit\`. The signers come from \`main\`,"
echo "not from the tag, as the release workflow's own check takes them. If the signature doesn't"
echo "check, \`commit\` stays empty and the next step verifies nothing."
echo
echo "Then every file's attestation: from the release workflow, at this tag, and built from that"
echo "commit. Check each file you use, not only the checksums (SHA256SUMS is a list, not a"
echo "signature):"
echo
echo '```sh'
echo "fail=0"
echo "if [ -z \"\$commit\" ]; then echo \"NOT VERIFIED: the tag's signature didn't check\"; fail=1"
echo "else for f in sos-$tag-*; do"
echo "    if gh attestation verify \"\$f\" --repo $repo \\"
echo "        --signer-workflow $repo/.github/workflows/release.yml --source-ref refs/tags/$tag \\"
echo "        --source-digest \"\$commit\" >/dev/null"
echo "    then echo \"verified: \$f\"; else echo \"NOT VERIFIED: \$f\"; fail=1; fi"
echo "done; fi"
echo "[ \$fail = 0 ] && echo 'all files verified'"
echo '```'
echo
echo "Any \`NOT VERIFIED\` line means that file is not the one the release workflow built from the"
echo "signed tag's commit: don't use it."
echo
echo "### Dependencies"
echo
echo "The libraries the release was built from; each image links the ones its features use."
echo
cat "$deps"
echo
echo "The source of these images: this tag with its submodules at the commits above (their URLs are"
echo "in \`.gitmodules\`), and the Pico SDK from <https://github.com/raspberrypi/pico-sdk> at the commit"
echo "above. GitHub's \"Source code\" archives below leave the submodules out; get it all with"
echo "\`git clone --recurse-submodules --branch $tag https://github.com/$repo\` and"
echo "\`git clone --recurse-submodules https://github.com/raspberrypi/pico-sdk\` at that commit. The"
echo "license texts are in \`sos-$tag-licenses.tar.gz\`."
