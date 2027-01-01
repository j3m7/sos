// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where SOS keeps its data on the SD card (docs/design/fs-layout.md §2). One place for every
// path, so a store moves by changing one line. Two trees:
//
//   /sys        system data, which SOS manages: the logs, the manual pages, the time zone bundle.
//               Everyone can read it; only root writes it (files/path.h).
//   /var        the owner's settings and data. /var/conf (settings: trusted roots, mail
//               accounts) and /var/lua are root's; /var/mail/<uid> is each user's own; /var/inbox is
//               writable from any shell. `--from` installs take their file from /sys or /var/conf only.
//
// Everything else on the card is root's to hand out: each user has a home, /home/<name>,
// and root has /root (docs/design/permissions.md §5). A protected component is matched by its bytes,
// as ext4 names are (files/path.c): `/SYS` and `/sys.` are other names.

#ifndef SOS_CARDPATHS_H
#define SOS_CARDPATHS_H

// --- /sys -------------------------------------------------------------------------------------
#define CARD_SYS            "/sys"
#define CARD_LOG_DIR        CARD_SYS "/log"         // kern.log, auth.log, ... (core/logfile.h)
#define CARD_MAN_DIR        CARD_SYS "/man"         // <topic>.txt (man/man.c)
#define CARD_MAN_ARCHIVE    CARD_SYS "/man.tgz"     // the last complete install's archive (#979)
#define CARD_TZ_DIR         CARD_SYS "/tz"          // zones.bundle (time/tzzone.h)
#define CARD_SYS_TMP        CARD_SYS "/tmp"         // staging for /sys
#define CARD_OWNERS         CARD_SYS "/owners"      // the configuration's id (files/owners.h)
#define CARD_SD_TEST_FILE   CARD_SYS_TMP "/sd-test" // `sd test`'s file (files/sdcard.c)
#define CARD_SYS_BIN        CARD_SYS "/bin"         // the runtimes' gates, one file each (files/stage.h)
#define CARD_GATE_NATIVE    CARD_SYS_BIN "/native"  // ... programs compiled from C: root only, until root opens it
#define CARD_GATE_PYTHON    CARD_SYS_BIN "/python"  // ... Python: the same (micropython.md §6)
#define CARD_GATE_LUA       CARD_SYS_BIN "/lua"     // who may start Lua: by its mode (groups.md §5)

// --- the top ----------------------------------------------------------------------------------
#define CARD_HOME           "/home"                 // the users' homes: <this>/<name>
#define CARD_ROOT_HOME      "/root"                 // root's own home, 0700: not in /home, whose entries are users'
#define CARD_LOST_FOUND     "/lost+found"           // ext4's own (lwext4's format makes it)

// --- /var -------------------------------------------------------------------------------------
#define CARD_VAR            "/var"
#define CARD_CONF           CARD_VAR "/conf"        // settings: root only
#define CARD_TLS_DIR        CARD_CONF "/tls"
#define CARD_ROOTS_FILE     CARD_TLS_DIR "/roots.pem"   // extra trusted roots (tls/certstore.h)
#define CARD_MAIL_ACCOUNTS  CARD_CONF "/mail"       // an account's file: <this>/<uid>/<name> (apps/mail/proto/)
#define CARD_HTTPD_CONF     CARD_CONF "/httpd.conf"  // the web server's rules (httpd/httpd_rules.c)
#define CARD_PKG_CONF       CARD_CONF "/pkg"        // packages (src/pkg/): root's
#define CARD_PKG_KEYS       CARD_PKG_CONF "/keys"   // ... the keys trusted to sign them
#define CARD_PKG_SOURCE     CARD_PKG_CONF "/source" // ... the repository's URL, if not the built-in one
#define CARD_SECRETS        CARD_CONF "/secrets"    // users' secrets for servers: <this>/<uid>/<name> (core/secrets.h)
#define CARD_CONF_TMP       CARD_CONF "/tmp"        // staging for /var/conf
#define CARD_MAIL           CARD_VAR "/mail"        // a user's mail: <this>/<uid>/ (apps/mail/README.md)
// What is inside one user's /var/mail/<uid>, one level down from the account's name (the
// Maildir is <name>/ itself): <name>/, _state/<name>/, _drafts/<name>/, _out/<name>/, _saved/<name>/.
#define CARD_MAIL_STATE_NAME  "_state"              // sync state: <name>/<folder>.state
#define CARD_MAIL_DRAFTS_NAME "_drafts"             // drafts: <name>/<draft> (email-send §2)
#define CARD_MAIL_OUT_NAME    "_out"                // sent messages' record: <name>/<id>.eml
#define CARD_MAIL_SAVED_NAME  "_saved"              // saved attachments: <name>/<file> (email-mime §7)
// The old shape's /var/mail/_state: an account's state at the top of the mail tree, from before
// mail was per user. A card with one is refused, an empty one removed at mount (permissions.md §9).
#define CARD_MAIL_OLD_STATE   CARD_MAIL "/" CARD_MAIL_STATE_NAME
#define CARD_BIN            CARD_VAR "/bin"         // scripts run by name: root's (docs/design/run-by-name.md)
#define CARD_APPS           CARD_VAR "/apps"        // apps of several files, one directory each (run-by-name.md §7)
#define CARD_LIB            CARD_VAR "/lib"         // shared libraries, root's: the only place they are looked for (shared-code.md)
#define CARD_WWW            CARD_VAR "/www"         // the web server's own pages, root's (docs/design/httpd.md)
#define CARD_LUA            CARD_VAR "/lua"
#define CARD_LUA_LIB        CARD_LUA "/lib"         // modules (lua/lua_port.h)
#define CARD_PYTHON         CARD_VAR "/python"
#define CARD_PYTHON_LIB     CARD_PYTHON "/lib"      // Python's modules (python/py_core1.c)
#define CARD_AUTORUN        CARD_LUA "/autorun.lua" // run after boot (script/script_host.c)
#define CARD_INBOX          CARD_VAR "/inbox"       // uploads: every user may write here
#define CARD_USER_MAN       CARD_VAR "/man"         // the user's own pages (man/man.c, #979)
#define CARD_VAR_TMP        CARD_VAR "/tmp"         // staging for /var/mail and /var/lua: <this>/<uid>

#endif
