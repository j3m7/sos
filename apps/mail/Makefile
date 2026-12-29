# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Builds pmail on a board, with its `make` and `cc`: README.md. (On a PC: build.sh, which has the same files.)
#
# The options are in files because a line of SOS's shell has 256 bytes; a new source file goes into OBJS and link.opts.
# `native -m`: the largest files need more memory than cc takes by itself. A cc of your own: make "CC=native -m 6M <path>/bin/cc"
CC = native -m 6M /var/bin/cc

OBJS = \
  ../../sdk/view/view.o \
  ../../src/edit/screen.o \
  ../../src/edit/prompt.o \
  ../../src/edit/list.o \
  ../../src/edit/pager.o \
  ../../src/edit/editor.o \
  ../../src/shell/charwidth.o \
  ../../src/shell/termtext.o \
  ../../src/shell/keys.o \
  pmail.o \
  conn.o \
  account.o \
  send.o \
  settings.o \
  store.o \
  sync.o \
  index.o \
  box.o \
  folders.o \
  render.o \
  drafts.o \
  compose.o \
  reader.o \
  ../../src/mail/summary.o \
  ../../src/mail/index.o \
  ../../src/mail/header.o \
  ../../src/mail/maildir.o \
  ../../src/mail/session.o \
  ../../src/mail/imap_parse.o \
  ../../src/mail/imap_cmd.o \
  ../../src/mail/folder.o \
  ../../src/mail/folderlist.o \
  ../../src/mail/limit.o \
  ../../src/mail/mutf7.o \
  ../../src/mail/draft.o \
  ../../src/mail/message.o \
  ../../src/mail/smtp.o \
  ../../src/mail/smtp_reply.o \
  ../../src/mail/starttls.o \
  ../../src/mail/reply.o \
  ../../src/mail/reply_mark.o \
  ../../src/mail/mime_enc.o \
  ../../src/mail/mime_hdr.o \
  ../../src/mail/mime_qp.o \
  ../../src/mail/mime_b64.o \
  ../../src/mail/mime_cs.o \
  ../../src/mail/mime_text.o \
  ../../src/mail/mime_parse.o \
  ../../src/mail/mime_html.o \
  ../../src/time/timeconv.o \
  ../../src/time/tzrule.o \
  ../../src/files/path.o

pmail: $(OBJS) link.opts
	$(CC) @link.opts -o $@

%.o: %.c compile.opts
	$(CC) @compile.opts -c $< -o $@

.PHONY: clean
clean:
	-rm *.o *.d
	-rm ../../sdk/view/*.o ../../sdk/view/*.d
	-rm ../../src/edit/*.o ../../src/edit/*.d
	-rm ../../src/shell/*.o ../../src/shell/*.d
	-rm ../../src/mail/*.o ../../src/mail/*.d
	-rm ../../src/time/*.o ../../src/time/*.d
	-rm ../../src/files/*.o ../../src/files/*.d
	-rm pmail

-include $(OBJS:.o=.d)
