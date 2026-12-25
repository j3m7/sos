// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A WPA2 network's key from its passphrase, and the check value saved with it (see wifi_psk.h).

#include "net/wifi_psk.h"

#include <string.h>

#include "core/keyprov.h"

void wifi_psk_wipe(void *p, size_t len) {
    volatile uint8_t *v = p;
    while (len--)
        *v++ = 0;
}

void wifi_psk_abort(wifi_psk_job_t *job) {
    wifi_psk_wipe(job, sizeof(*job));
}

// HMAC-SHA1 of two pieces under the job's key, into job->u. The two keyed states are copied, not
// made again, so one HMAC is two SHA-1 blocks.
static bool hmac(wifi_psk_job_t *job, const uint8_t *a, size_t a_len, const uint8_t *b,
                 size_t b_len) {
    return wc_ShaCopy(&job->inner, &job->work) == 0 &&
           wc_ShaUpdate(&job->work, a, (word32)a_len) == 0 &&
           (!b_len || wc_ShaUpdate(&job->work, b, (word32)b_len) == 0) &&
           wc_ShaFinal(&job->work, job->d) == 0 &&
           wc_ShaCopy(&job->outer, &job->work) == 0 &&
           wc_ShaUpdate(&job->work, job->d, sizeof(job->d)) == 0 &&
           wc_ShaFinal(&job->work, job->u) == 0;
}

// The key's state after one of HMAC's pads (RFC 2104).
static bool keyed(wc_Sha *sha, const uint8_t key[WC_SHA_BLOCK_SIZE], uint8_t pad) {
    uint8_t block[WC_SHA_BLOCK_SIZE];
    for (unsigned i = 0; i < sizeof(block); i++)
        block[i] = key[i] ^ pad;
    bool ok = wc_InitSha(sha) == 0 && wc_ShaUpdate(sha, block, sizeof(block)) == 0;
    wifi_psk_wipe(block, sizeof(block));
    return ok;
}

bool wifi_psk_start_raw(wifi_psk_job_t *job, const uint8_t *password, size_t password_len,
                        const uint8_t *salt, size_t salt_len, uint32_t iterations,
                        size_t out_len) {
    uint8_t key[WC_SHA_BLOCK_SIZE] = {0};
    memset(job, 0, sizeof(*job));
    if (!iterations || !out_len || out_len > WIFI_PSK_OUT_MAX || salt_len > WIFI_PSK_SALT_MAX)
        return false;
    bool ok = true;
    if (password_len > sizeof(key))     // RFC 2104: a key longer than a block is hashed first
        ok = wc_InitSha(&job->work) == 0 &&
             wc_ShaUpdate(&job->work, password, (word32)password_len) == 0 &&
             wc_ShaFinal(&job->work, key) == 0;
    else if (password_len)
        memcpy(key, password, password_len);
    ok = ok && keyed(&job->inner, key, 0x36) && keyed(&job->outer, key, 0x5c);
    wifi_psk_wipe(key, sizeof(key));
    if (!ok) {
        wifi_psk_abort(job);
        return false;
    }
    if (salt_len)
        memcpy(job->salt, salt, salt_len);
    job->salt_len = (uint8_t)salt_len;
    job->out_len = (uint8_t)out_len;
    job->iterations = iterations;
    job->running = true;
    return true;
}

bool wifi_psk_start(wifi_psk_job_t *job, const char *passphrase, const char *ssid) {
    size_t pass = strlen(passphrase), name = strlen(ssid);
    if (!pass || pass > CONFIG_PASSWORD_MAX || !name || name > CONFIG_SSID_MAX) {
        memset(job, 0, sizeof(*job));
        return false;
    }
    return wifi_psk_start_raw(job, (const uint8_t *)passphrase, pass, (const uint8_t *)ssid, name,
                              WIFI_PSK_ITERATIONS, WIFI_PSK_LEN);
}

// PBKDF2 (RFC 8018, 5.2), block i:
//   U1 = HMAC(P, salt || INT(i)),  Uj = HMAC(P, U(j-1)),  T = U1 ^ U2 ^ ... ^ Uc
bool wifi_psk_step(wifi_psk_job_t *job, uint32_t max_iterations) {
    if (!job->running)
        return true;
    while (max_iterations-- && !job->failed && job->done < job->out_len) {
        bool ok;
        if (!job->in_block) {
            job->block++;
            const uint8_t index[4] = {0, 0, 0, job->block};
            ok = hmac(job, job->salt, job->salt_len, index, sizeof(index));
            memcpy(job->t, job->u, sizeof(job->t));
            job->left = job->iterations - 1;
            job->in_block = true;
        } else {
            ok = hmac(job, job->u, sizeof(job->u), NULL, 0);
            for (unsigned i = 0; i < sizeof(job->t); i++)
                job->t[i] ^= job->u[i];
            job->left--;
        }
        if (!ok) {
            job->failed = true;
        } else if (!job->left) {
            size_t n = (size_t)(job->out_len - job->done);
            if (n > sizeof(job->t))
                n = sizeof(job->t);
            memcpy(job->out + job->done, job->t, n);
            job->done = (uint8_t)(job->done + n);
            job->in_block = false;
        }
    }
    return job->failed || job->done >= job->out_len;
}

bool wifi_psk_finish(wifi_psk_job_t *job, uint8_t *out) {
    size_t len = job->running ? job->out_len : WIFI_PSK_LEN;
    bool ok = job->running && !job->failed && job->done >= job->out_len;
    memset(out, 0, len);
    if (ok)
        memcpy(out, job->out, len);
    wifi_psk_abort(job);
    return ok;
}

bool wifi_psk_check(const uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN], const char *ssid,
                    const char *passphrase, const uint8_t psk[WIFI_PSK_LEN],
                    uint8_t out[WIFI_PSK_CHECK_LEN]) {
    static const char label[] = "SOS v1 wifi key check";
    uint8_t info[sizeof(label) + 1 + CONFIG_SSID_MAX + CONFIG_PASSWORD_MAX + WIFI_PSK_LEN];
    size_t name = strnlen(ssid, CONFIG_SSID_MAX), pass = strnlen(passphrase, CONFIG_PASSWORD_MAX);
    size_t n = sizeof(label);           // with its NUL
    memcpy(info, label, n);
    info[n++] = (uint8_t)name;
    memcpy(info + n, ssid, name);
    n += name;
    memcpy(info + n, passphrase, pass);
    n += pass;
    memcpy(info + n, psk, WIFI_PSK_LEN);
    n += WIFI_PSK_LEN;
    bool ok = keyprov_hkdf(owner_secret, CONFIG_OWNER_SECRET_LEN, NULL, 0, info, n, out,
                           WIFI_PSK_CHECK_LEN);
    wifi_psk_wipe(info, sizeof(info));
    if (!ok)
        memset(out, 0, WIFI_PSK_CHECK_LEN);
    return ok;
}

bool wifi_psk_usable(const uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN],
                     const config_wifi_net_t *net) {
    uint8_t want[WIFI_PSK_CHECK_LEN];
    if (!owner_secret || !net->password[0] || !config_wifi_has_psk(net) ||
        !wifi_psk_check(owner_secret, net->ssid, net->password, net->psk, want))
        return false;
    uint8_t diff = 0;
    for (unsigned i = 0; i < sizeof(want); i++)
        diff |= (uint8_t)(want[i] ^ net->psk_check[i]);
    wifi_psk_wipe(want, sizeof(want));
    return diff == 0;
}

bool wifi_psk_wanted(const uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN], bool can_save,
                     const config_wifi_net_t *net) {
    return owner_secret && can_save && net->password[0] && !wifi_psk_usable(owner_secret, net);
}

void wifi_psk_hex(const uint8_t psk[WIFI_PSK_LEN], char out[WIFI_PSK_HEX_LEN + 1]) {
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < WIFI_PSK_LEN; i++) {
        out[2 * i] = digits[psk[i] >> 4];
        out[2 * i + 1] = digits[psk[i] & 15];
    }
    out[WIFI_PSK_HEX_LEN] = '\0';
}
