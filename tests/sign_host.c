// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sign` and `verify` as the board runs them, on real files: tools/sign-cross.sh compares them with
// picotool.
//
// Usage: sign_host sign <in> <out> <key.pem>
//        sign_host verify <image> <key.pem>

#include "files/sign.h"
#include "files/verify.h"

#include "sign_fixture.h"

static size_t load(const char *from, const char *to) {
    static uint8_t buf[IMG_MAX];
    FILE *f = fopen(from, "rb");
    size_t n = f ? fread(buf, 1, sizeof(buf), f) : 0;
    if (f)
        fclose(f);
    if (!n || fs_mem_put(to, buf, n) != FS_OK || fs_set_mode(&FS_ROOT, to, 0600) != FS_OK) {
        fprintf(stderr, "sign_host: %s: can't be read\n", from);
        exit(2);
    }
    return n;
}

int main(int argc, char **argv) {
    bool sign = argc == 5 && !strcmp(argv[1], "sign");
    if (!sign && !(argc == 4 && !strcmp(argv[1], "verify"))) {
        fprintf(stderr, "usage: sign_host sign <in> <out> <key.pem> | verify <image> <key.pem>\n");
        return 2;
    }
    wolfCrypt_Init();
    board_reset();
    run_firmware(NULL);
    load(argv[2], "/in.bin");
    load(argv[argc - 1], "/key.pem");
    bool ok = sign ? run_in(sign_commands, "sign in.bin out.bin key.pem")
                   : run_in(verify_commands, "verify in.bin key.pem");
    fputs(out, stdout);
    fputs(err, stderr);
    if (ok && sign) {
        static uint8_t made[IMG_MAX];
        size_t n = 0;
        FILE *f = fopen(argv[3], "wb");
        ok = f && fs_mem_get("/out.bin", made, sizeof(made), &n) == FS_OK && fwrite(made, 1, n, f) == n;
        if (f && fclose(f))
            ok = false;
    }
    fs_mem_reset();
    return !ok;
}
