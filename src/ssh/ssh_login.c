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

ssh_admit_t ssh_login_admit(bool root, bool has_cred, unsigned ordinary_held, unsigned max_sessions) {
    if (root)
        return SSH_ADMIT_OK;
    if (!has_cred)
        return SSH_ADMIT_NO_CRED;
    if (ordinary_held + 1 >= max_sessions)
        return SSH_ADMIT_LAST_FOR_ROOT;
    return SSH_ADMIT_OK;
}

ssh_admit_t ssh_login_admit_slots(const bool *ordinary, unsigned n, unsigned self, bool root,
                                  bool has_cred) {
    unsigned held = 0;
    for (unsigned k = 0; k < n; k++)
        if (k != self && ordinary[k])
            held++;
    return ssh_login_admit(root, has_cred, held, n);
}

const char *ssh_admit_why(ssh_admit_t r) {
    switch (r) {
    case SSH_ADMIT_OK:
        return "allowed";
    case SSH_ADMIT_LAST_FOR_ROOT:
        return "the last session is kept for root";
    case SSH_ADMIT_NO_CRED:
        return "no credential record for the user (the table is full)";
    }
    return "refused";
}

const char *ssh_admit_tell(ssh_admit_t r) {
    switch (r) {
    case SSH_ADMIT_LAST_FOR_ROOT:
        return "no session for you now: the last session is kept for root";
    case SSH_ADMIT_NO_CRED:
        return "cannot log you in: the board needs a restart (it has no room for another user's record)";
    default:
        return "login refused";
    }
}
