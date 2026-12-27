// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `wifi ap` (man/wifi.txt): the board's own Wi-Fi network, net/wifi_ap.h.

#ifndef SOS_WIFI_AP_CMD_H
#define SOS_WIFI_AP_CMD_H

#include "shell/shell.h"

// args: what follows `wifi ap`, changed.
void wifi_ap_command(shell_t *sh, char *args);
extern const shell_word_t wifi_ap_words[];

#endif
