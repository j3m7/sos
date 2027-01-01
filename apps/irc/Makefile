# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Builds irc on a board, with its `make` and `cc`: README.md. (On a PC: build.sh, which has the same files.)
#
# The options are in files because a line of SOS's shell has 256 bytes; a new source file goes into OBJS and link.opts.

OBJS = \
  irc.o \
  setup.o \
  irc_conf.o \
  irc_view.o \
  irc_client.o \
  irc_session.o \
  irc_msg.o \
  ../../sdk/view/view.o \
  ../../sdk/view/line.o \
  ../../src/edit/screen.o \
  ../../src/edit/prompt.o \
  ../../src/edit/list.o \
  ../../src/shell/lineedit.o \
  ../../src/shell/keys.o \
  ../../src/shell/termtext.o \
  ../../src/shell/charwidth.o

irc: $(OBJS) link.opts
	$(CC) @link.opts -o $@

%.o: %.c compile.opts
	$(CC) @compile.opts -c $< -o $@

.PHONY: clean
clean:
	-rm *.o *.d
	-rm ../../sdk/view/*.o ../../sdk/view/*.d
	-rm ../../src/edit/*.o ../../src/edit/*.d
	-rm ../../src/shell/*.o ../../src/shell/*.d
	-rm irc

-include $(OBJS:.o=.d)
