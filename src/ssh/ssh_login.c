// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SSH login decision: see ssh_login.h and docs/design/users.md §5.

#include "ssh/ssh_login.h"

#include <string.h>

ssh_login_result_t ssh_login_check(const sos_config_t *cfg, const uint8_t *name, size_t name_len,
                                   const uint8_t *key, size_t key_len, uint16_t *uid) {
    // A name is 1 to CONFIG_USER_NAME_MAX characters. An embedded NUL would end the C string the
    // lookup reads early ("root\0x" is not root).
    if (!name || name_len == 0 || name_len > CONFIG_USER_NAME_MAX || memchr(name, '\0', name_len))
        return SSH_LOGIN_NO_USER;
    char text[CONFIG_USER_NAME_MAX + 1];
    memcpy(text, name, name_len);
    text[name_len] = '\0';
    int user = config_user_find(cfg, text);
    if (user < 0)
        return SSH_LOGIN_NO_USER;
    if (!key || key_len == 0)
        return SSH_LOGIN_KEY_NOT_LISTED;
    if (key_len > SSH_LOGIN_KEY_MAX)
        return SSH_LOGIN_KEY_TOO_LONG;
    if (!config_key_listed(cfg, key, key_len, (uint16_t)user))
        return SSH_LOGIN_KEY_NOT_LISTED;
    if (uid)
        *uid = (uint16_t)user;
    return SSH_LOGIN_OK;
}

const char *ssh_login_why(ssh_login_result_t r) {
    switch (r) {
    case SSH_LOGIN_OK:
        return "allowed";
    case SSH_LOGIN_NO_USER:
        return "no such user";
    case SSH_LOGIN_KEY_NOT_LISTED:
        return "key not listed for that user";
    case SSH_LOGIN_KEY_TOO_LONG:
        return "key too long to record";
    }
    return "refused";
}

bool ssh_login_valid(const sos_config_t *cfg, uint16_t uid, const uint8_t *key, size_t key_len) {
    return key && key_len > 0 && key_len <= SSH_LOGIN_KEY_MAX && config_user_name(cfg, uid) &&
           config_key_listed(cfg, key, key_len, uid);
}
