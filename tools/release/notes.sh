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
#   - What the release holds (no image: THIRD_PARTY.md), how to build each target from the tag,
#     with the Pico SDK commit from DEPS, and how to check the files: the tag's signature
#     (against main's keys/allowed_signers, as the gate takes them), then every file's
#     attestation, pinned to the release workflow at the tag and to the commit the tag names.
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

# The Pico SDK's version and commit, from the dependency table (tools/release/deps.sh's first
# row): the source archive leaves the SDK out, so the notes say which to clone.
sdk_row=$(grep -m1 '^| Pico SDK |' "$deps" || true)
sdk_v=$(awk -F' *[|] *' '{print $3}' <<<"$sdk_row")
sdk_c=$(awk -F' *[|] *' '{print $4}' <<<"$sdk_row")
[[ $sdk_v =~ ^[0-9]+\.[0-9]+\.[0-9]+$ && $sdk_c =~ ^[0-9a-f]{40}$ ]] ||
    { echo "notes: no Pico SDK version and commit in $deps" >&2; exit 1; }

# stored <rev>: how the firmware at <rev> stores the settings: "settings format N" (src/core/setrec.h)
# or, before that, "config schema N" (src/core/config.h); empty before either existed.
stored() {
    local n
    n=$(git show "$1:src/core/setrec.h" 2>/dev/null |
        sed -nE 's/^#define SETREC_FORMAT +([0-9]+)u?$/\1/p' | head -1)
    # In the tree before it was in use: then the old one is still there.
    local old
    old=$(git show "$1:src/core/config.h" 2>/dev/null |
        sed -nE 's/^#define CONFIG_SCHEMA ([0-9]+)$/\1/p' | head -1)
    if [[ -n $old ]]; then echo "config schema $old"
    elif [[ -n $n ]]; then echo "settings format $n"; fi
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
now=$(stored "$commit")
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
echo "- Saved configuration: this release writes ${now:-?}."
if [[ -z $release ]]; then
    echo "- The first release: no earlier one to compare with."
fi
for prev in "${prevs[@]}"; do
    was=$(stored "$prev")
    if [[ -n $now && $now == "$was" ]]; then
        echo "- $prev wrote the same: going back to $prev keeps the configuration."
    else
        echo "- **$prev wrote ${was:-an older format}: going back to $prev or older loses the saved configuration** (back up the config sectors first, docs/configuration.md)."
        if [[ $now == settings* && $was != settings* ]]; then
            echo "- **This release can't read what $prev saved:** set the board up or provision it again."
        fi
    fi
done
echo
echo "### What this release holds"
echo
echo "**No firmware image.** An SOS image links the Pico SDK's Wi-Fi driver, and in"
echo "the SDK this release builds with, the driver's terms allow redistribution only with Raspberry Pi"
echo "chips, or only for non-commercial use, which may conflict with the GPL. The driver is MIT since"
echo "v2.0.0, but no Pico SDK release carries that yet: until one does, releases publish no image"
echo "(THIRD_PARTY.md). Build the image"
echo "for your board from this tag, as below."
echo
echo "- \`sos-$tag-source.tar.gz\`: this tag's source with the libraries it takes as submodules, at"
echo "  their commits. Not the Pico SDK: clone it as below. It has no \`.git\`: an image built from it"
echo "  says its version is \`unknown\`, and \`tools/release/build.sh\` refuses it. Build from a clone"
echo "  of the tag."
echo "- \`sos-$tag-licenses.tar.gz\`: SOS's license, THIRD_PARTY.md and the license of each library an"
echo "  image built from this tag links, the Wi-Fi driver's two among them. Keep them with any image"
echo "  you pass on."
echo "- \`sos-$tag-man.tar.gz\`, \`sos-$tag-tz.bundle.gz\`: \`man install --from\`, \`timectl zone install --from\`."
echo "- \`sos-$tag-provision.conf.example\`: the board settings file \`tools/provision.sh\` reads."
echo
echo "### Building"
echo
echo "The Pico SDK $sdk_v at commit \`$sdk_c\`, and this tag with its submodules (docs/building.md lists"
echo "the toolchain):"
echo
echo '```sh'
echo "git clone -q https://github.com/raspberrypi/pico-sdk && git -C pico-sdk checkout -q $sdk_c &&"
echo "    git -C pico-sdk submodule update -q --init"
echo "git clone -q --recurse-submodules --branch $tag https://github.com/$repo sos && cd sos"
echo "export PICO_SDK_PATH=\$PWD/../pico-sdk"
echo '```'
echo
echo "Then one target, as the release workflow builds each (Release, unsigned, the tag in the image):"
echo
echo "| Target | Command |"
echo "|---|---|"
echo "| Pico 2 W, without Lua and mail (docs/building.md, \"Build features\") | \`tools/release/build.sh release $tag dist --describe $tag\` |"
echo "| Pico 2 W, the same, built for size (\`-Os\`) | \`tools/release/build.sh minsize $tag dist --describe $tag\` |"
echo "| Pimoroni Pico Plus 2 W, without Lua and Python (docs/building.md, \"Build features\") | \`tools/release/build.sh plus2w $tag dist --describe $tag\` |"
echo
echo "Each writes \`dist/sos-$tag-<target>.uf2\`, \`.bin\`, \`.elf\` and \`.unsealed.elf\`. Without secure"
echo "boot, flash a Pico 2 W's \`.uf2\` as it is. **For a Pico Plus 2 W use the \`.bin\`:**"
echo "\`tools/flash.sh dist/sos-$tag-plus2w.bin\`. A board with update slots refuses a \`.uf2\`"
echo "(docs/building.md, \"Flashing\"). A board with secure boot runs only an image signed with its key:"
echo "seal the \`.unsealed.elf\` with \`tools/release/seal.sh\` (docs/releasing.md, \"Seal a release for your"
echo "board\"). The \`.elf\` keeps the symbols for addr2line against a fault record."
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
echo "The libraries this tag builds with; each image links the ones its target uses."
echo
cat "$deps"
echo
echo "The SDK's own libraries (lwIP, TinyUSB, the Wi-Fi driver) are at the SDK's commit. The"
echo "license texts are in \`sos-$tag-licenses.tar.gz\`."
