// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wolfSSH's FatFs port (WOLFSSH_FATFS, wolfssh/port.h) includes <ff.h>: on the host that is the
// tests' FatFs stand-in, the one src/ssh/sftp_fs.c is tested over. Only ff.h is on the path from
// here: tests/stubs/ also has a wolfssh/ssh.h stand-in that must not hide the real one.
#pragma once
#include "../../stubs/ff.h"
