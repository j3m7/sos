# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Builds mail on a board, with its `make` and `cc`: README.md. (On a PC: build.sh, which has the same files.)
#
# The options are in files because a line of SOS's shell has 256 bytes; a new source file goes into OBJS and link.opts.

OBJS = \
  ../../sdk/view/view.o \
  ../../sdk/view/page.o \
  ../../src/edit/screen.o \
  ../../src/edit/prompt.o \
  ../../src/edit/list.o \
  ../../src/edit/pager.o \
  ../../src/edit/editor.o \
  ../../src/shell/charwidth.o \
  ../../src/shell/termtext.o \
  ../../src/shell/keys.o \
  mail.o \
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
  proto/summary.o \
  proto/index.o \
  proto/header.o \
  proto/maildir.o \
  proto/session.o \
  proto/imap_parse.o \
  proto/imap_cmd.o \
  proto/folder.o \
  proto/folderlist.o \
  proto/limit.o \
  proto/mutf7.o \
  proto/draft.o \
  proto/message.o \
  proto/smtp.o \
  proto/smtp_reply.o \
  proto/starttls.o \
  proto/reply.o \
  proto/reply_mark.o \
  proto/mime_enc.o \
  proto/mime_hdr.o \
  proto/mime_qp.o \
  proto/mime_b64.o \
  proto/mime_cs.o \
  proto/mime_text.o \
  proto/mime_parse.o \
  proto/mime_html.o \
  ../../src/time/timeconv.o \
  ../../src/time/tzrule.o \
  ../../src/files/path.o

mail: $(OBJS) link.opts
	$(CC) @link.opts -o $@

%.o: %.c compile.opts
	$(CC) @compile.opts -c $< -o $@

.PHONY: clean
clean:
	-rm *.o *.d
	-rm ../../sdk/view/*.o ../../sdk/view/*.d
	-rm ../../src/edit/*.o ../../src/edit/*.d
	-rm ../../src/shell/*.o ../../src/shell/*.d
	-rm proto/*.o proto/*.d
	-rm ../../src/time/*.o ../../src/time/*.d
	-rm ../../src/files/*.o ../../src/files/*.d
	-rm mail

-include $(OBJS:.o=.d)
