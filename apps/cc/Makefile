# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The C compiler, made on a board by the one that is installed: README.md. (sdk/tools/build-self.sh puts the directory together in
# which this runs, and runs it on a PC.)
#
# The compiler is one file that takes in the others, and needs more memory than cc asks for itself; `native` wants the
# program's path. For a cc in your own bin:  make CC="native -m 4M /home/<you>/bin/cc" cc
CC = native -m 4M /var/bin/cc

cc: cc.o tcc.o
	$(CC) -heap-size=2097152 cc.o tcc.o -o $@

# The same with the C library in it, and so are the programs it makes: for repairs, when /var/lib/libc.so.1 is missing or damaged.
cc.static: cc.o tcc.o
	$(CC) -static-pie -heap-size=2097152 cc.o tcc.o -o $@

cc.o: cc.c
	$(CC) -c cc.c -o $@

tcc.o: tinycc/tcc.c compile.opts
	$(CC) @compile.opts -c tinycc/tcc.c -o $@
