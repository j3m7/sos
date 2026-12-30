# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Builds Tetris on a board, with its `make` and `cc`: apps/README.md. (On a PC: sdk/tools/cc.sh.)

OBJS = tetris.o rules.o

tetris: $(OBJS)
	cc -heap-size=16384 $(OBJS) -o $@

%.o: %.c
	cc -O2 -MD -MP -c $< -o $@

.PHONY: clean
clean:
	-rm $(OBJS) $(OBJS:.o=.d) tetris

-include $(OBJS:.o=.d)
