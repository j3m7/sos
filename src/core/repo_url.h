// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where the installs that write /sys from any shell fetch their content (`man install`,
// `timectl zone install`): the SOS repository on GitHub at the commit this firmware was built from,
// nothing else (#498, docs/design/fs-layout.md §3.1). A fixed source in content as well as in
// place: a push to main changes nothing a board installs. A build that isn't a pushed commit
// installs from a file on the console (`--from`).

#ifndef SOS_REPO_URL_H
#define SOS_REPO_URL_H

#include <stdbool.h>
#include <stddef.h>

#define REPO_NAME    "j3m7/sos"
#define REPO_RAW_FMT "https://raw.githubusercontent.com/" REPO_NAME "/%s/%s"

// The raw URL of `path` in the repository at `version`, the firmware's commit (12 hex digits,
// as sos_version holds it). False, with nothing in url, for any other version (a build from a
// dirty tree) or a URL longer than cap.
bool repo_url(const char *version, const char *path, char *url, size_t cap);

#endif
