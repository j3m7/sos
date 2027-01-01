#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# levels.sh <compiler's directory>: the levels of optimisation to test. Our own compiler has one: with -O0 it
# leaves out what it does for speed, which its own tests cover.
if [ -x "${1:?usage: levels.sh <compiler\'s directory>}/thumb-tcc" ]; then echo "-O2"; else echo "-O0 -O2"; fi
