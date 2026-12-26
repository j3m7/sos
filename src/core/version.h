#pragma once

#include <stdbool.h>
#include <stddef.h>

// The commit this firmware was built from: a 12-digit hash, "-dirty" appended when the tree had
// uncommitted changes, or "unknown" when it wasn't built from a git checkout. Generated at build
// time by cmake/version.cmake.
//
// It names the SOS commit only. Libraries taken from outside the tree (WOLFSSL_ROOT, WOLFSSH_ROOT,
// LUA_ROOT, ZLIB_ROOT in local.cmake) must be at the commits that commit pins (cmake/deps.cmake),
// but changes made in such a tree aren't covered, nor is a build with SOS_DEPS_UNPINNED: two
// images with the same clean hash can still differ in those libraries. The SD driver and lwext4
// are in the tree (lib/sdcard, lib/lwext4).
extern const char *const sos_version;     // in the image after "SOS-COMMIT=" (tools/flash.sh)

// Where that commit stands among the release tags (vMAJOR.MINOR.PATCH, docs/building.md): `git
// describe` as "v0.3.0", "v0.3.0-14-g<12 hex>" (14 commits after v0.3.0) or the bare hash before
// any tag, with "-dirty" as above; "unknown" without git. Generated with sos_version.
extern const char *const sos_describe;    // in the image after "SOS-VERSION="

// The release tag in a describe string, and how many commits the build is past it. False, with an
// empty tag and 0, when there is none (no tag yet, "unknown") or the tag doesn't fit in tag_cap.
bool version_tag(const char *describe, char *tag, size_t tag_cap, unsigned *since);

// What `version`, the greeting and the boot log call the firmware: "<describe> (<commit>)", or the
// commit alone when describe names no tag. Cut to cap like snprintf.
#define VERSION_NAME_MAX 96         // a tag, "-<n>-g<hash>-dirty", " (<commit>)" and room to spare
void version_name(char *buf, size_t cap, const char *describe, const char *commit);
