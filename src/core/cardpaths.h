// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where SOS keeps its data on the SD card (docs/design/fs-layout.md §2). One place for every
// path, so a store moves by changing one line. Two trees:
//
//   /sys        system data, which SOS manages: the logs, the manual pages, the time zone bundle.
//               SSH, SFTP and Lua can read it but never write it (files/path.h).
//   /var        the owner's settings and data. /var/conf (settings: trusted roots, mail
//               accounts) is console-only; /var/mail, /var/lua and /var/inbox are writable from
//               any shell. `--from` installs take their file from /sys or /var/conf only.
//
// Everything else on the card is the user's own. SOS mounts exFAT cards only, whose entries have
// one name each and no 8.3 alias: a protected component is matched by itself, in any case
// (files/path.c).

#ifndef SOS_CARDPATHS_H
#define SOS_CARDPATHS_H

// --- /sys -------------------------------------------------------------------------------------
#define CARD_SYS            "/sys"
#define CARD_LOG_DIR        CARD_SYS "/log"         // syslog, kern.log, ... (core/logfile.h)
#define CARD_MAN_DIR        CARD_SYS "/man"         // <topic>.txt (man/man.c)
#define CARD_MAN_ARCHIVE    CARD_SYS "/man.tgz"     // the last complete install's archive (#979)
#define CARD_TZ_DIR         CARD_SYS "/tz"          // zones.bundle (time/tzzone.h)
#define CARD_SYS_TMP        CARD_SYS "/tmp"         // staging for /sys
#define CARD_SD_TEST_FILE   CARD_SYS_TMP "/sd-test" // `sd test`'s file (files/sdcard.c)

// --- /var -------------------------------------------------------------------------------------
#define CARD_VAR            "/var"
#define CARD_CONF           CARD_VAR "/conf"        // settings: console-only
#define CARD_TLS_DIR        CARD_CONF "/tls"
#define CARD_ROOTS_FILE     CARD_TLS_DIR "/roots.pem"   // extra trusted roots (tls/certstore.h)
#define CARD_MAIL_ACCOUNTS  CARD_CONF "/mail"       // one file per account (src/mail/)
#define CARD_CONF_TMP       CARD_CONF "/tmp"        // staging for /var/conf
#define CARD_MAIL           CARD_VAR "/mail"        // the account Maildirs: <this>/<name>/
#define CARD_MAIL_STATE     CARD_MAIL "/_state"     // sync state: <this>/<name>/<folder>.state
#define CARD_MAIL_DRAFTS    CARD_MAIL "/_drafts"    // drafts: <this>/<name>/<draft> (email-send §2)
#define CARD_MAIL_OUT       CARD_MAIL "/_out"       // sent messages' record: <this>/<name>/<id>.eml
#define CARD_MAIL_SAVED     CARD_MAIL "/_saved"     // `mail save`: <this>/<name>/<file> (email-mime §7)
#define CARD_LUA            CARD_VAR "/lua"
#define CARD_LUA_LIB        CARD_LUA "/lib"         // modules (lua/lua_port.h)
#define CARD_AUTORUN        CARD_LUA "/autorun.lua" // run after boot (lua/lua_host.c)
#define CARD_INBOX          CARD_VAR "/inbox"       // uploads; the console moves one to /var/conf, checks its hash, then --from
#define CARD_USER_MAN       CARD_VAR "/man"         // the user's own pages (man/man.c, #979)
#define CARD_VAR_TMP        CARD_VAR "/tmp"         // staging for /var/mail and /var/lua

#endif
