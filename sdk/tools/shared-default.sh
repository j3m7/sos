# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Read by cc.sh and build-self.sh. 1: programs share the C library (/var/lib/libc.so.1), and so do those that `cc` makes on a
# board. Empty: each has the library in it. SOS_SHARED in the environment goes before this.
# shellcheck shell=bash
SOS_SHARED=${SOS_SHARED-1}
