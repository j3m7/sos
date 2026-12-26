# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The C compiler, compiled and linked by itself with SOS's `make`, on a board: tcc makes new/tcc (the
# linker writes a program's own name into it, so another name is another file).
# ../tests/self-ref.sh puts together the directory this runs in (out/board), and checks there that GNU make and the
# PC's compiler get the same files from it: make -r CC=<compiler's directory>/armv8m-tcc
#
# `native -m 7600K`: the largest files need 7 MB, and 8 aren't free in one piece. The options are in files because a
# line of SOS's shell has 256 bytes. Headers aren't named here, nor the
# compiler: after a change to one of those, make -B.
CC = native -m 7600K ./tcc
FP = lib/tcc/fp/libtcc1-fp-vfpv4-sp-armv8m.a

OBJS = \
  self/source/driver/tcc.o \
  self/source/driver/libtcc.o \
  self/source/unity/frontend_gen_builtin.o \
  self/source/unity/frontend_gen_core.o \
  self/source/unity/frontend_gen_decl.o \
  self/source/unity/frontend_gen_expr.o \
  self/source/unity/frontend_gen_inline.o \
  self/source/unity/frontend_gen_op.o \
  self/source/unity/frontend_gen_stmt.o \
  self/source/unity/frontend_gen_store.o \
  self/source/unity/frontend_gen_sym.o \
  self/source/unity/frontend_gen_type.o \
  self/source/unity/frontend_gen_value.o \
  self/source/frontend/tccpp.o \
  self/source/frontend/tccasm.o \
  self/source/frontend/svalue.o \
  self/source/frontend/gen/decl/decl.o \
  self/source/frontend/gen/init/alloc.o \
  self/source/frontend/gen/init/initializer.o \
  self/source/frontend/gen/nested/nested.o \
  self/source/frontend/gen/type/compare.o \
  self/source/unity/opt_analysis.o \
  self/source/unity/opt_engine.o \
  self/source/unity/opt_flat_cfg.o \
  self/source/unity/opt_flat_dce.o \
  self/source/unity/opt_flat_fusion.o \
  self/source/unity/opt_flat_ipa.o \
  self/source/unity/opt_flat_loop.o \
  self/source/unity/opt_flat_loop_iv.o \
  self/source/unity/opt_flat_memory.o \
  self/source/unity/opt_flat_memory_cse.o \
  self/source/unity/opt_flat_memory_dse.o \
  self/source/unity/opt_flat_memory_fwd.o \
  self/source/unity/opt_flat_scalar.o \
  self/source/unity/opt_flat_scalar_const.o \
  self/source/unity/opt_flat_scalar_known.o \
  self/source/unity/opt_ra.o \
  self/source/unity/opt_ssa_cfg.o \
  self/source/unity/opt_ssa_dce.o \
  self/source/unity/opt_ssa_engine.o \
  self/source/unity/opt_ssa_loop.o \
  self/source/unity/opt_ssa_memory.o \
  self/source/unity/opt_ssa_scalar.o \
  self/source/unity/opt_ssa_scalar_prop.o \
  self/source/unity/opt_ssa_string.o \
  self/source/unity/opt_util.o \
  self/source/opt/function_pipeline.o \
  self/source/opt/ssa/cfg/or_bool_diamond.o \
  self/source/opt/ssa/cfg/cmp_eq.o \
  self/source/unity/ir.o \
  self/source/unity/ir_frame.o \
  self/source/unity/ir_gen.o \
  self/source/unity/ir_regalloc.o \
  self/source/unity/ir_regalloc_ssa.o \
  self/source/ir/stack.o \
  self/source/ir/codegen.o \
  self/source/ir/tccir_operand.o \
  self/source/unity/backend_generators.o \
  self/source/backend/generators/regalloc.o \
  self/source/backend/generators/icf.o \
  self/source/unity/machine_s1.o \
  self/source/unity/obj_elf_s1.o \
  self/source/unity/obj_s1.o \
  self/source/support/tccdebug.o \
  self/source/unity/memory_s1.o \
  self/source/memory/hot_arena.o \
  self/source/backend/arch/fpu/arm/fpv5-sp-d16.o \
  self/source/backend/arch/fpu/arm/fpv5-d16.o \
  self/source/backend/arch/fpu/arm/rp2350-dcp.o \
  self/source/unity/arm.o \
  self/source/unity/arm_s1.o \
  self/source/backend/arch/arm/thumb/arm-thumb-asm.o \
  self/source/unity/arm_thumb.o \
  self/source/unity/arm_thumb_call.o \
  self/source/unity/arm_thumb_emit.o \
  self/source/unity/arm_thumb_gen.o \
  self/source/unity/arm_thumb_s1.o

new/tcc: $(OBJS) link.opts lib/tcc/sos.o lib/tcc/libc.a lib/tcc/libtcc1.a $(FP)
	$(CC) @link.opts -o $@

# Without its own library the compiler makes other code, and says nothing.
%.o: %.c compile.opts lib/tcc/libtcc1.a
	$(CC) @compile.opts -c $< -o $@
