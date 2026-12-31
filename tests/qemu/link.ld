ENTRY(reset)
MEMORY { CODE (rx) : ORIGIN = 0x10000000, LENGTH = 512K  RAM (rwx) : ORIGIN = 0x30000000, LENGTH = 128K }
SECTIONS {
  .text : { __flash_binary_start = .; KEEP(*(.vectors)) *(.text*) *(.rodata*) *(.ARM.*) . = ALIGN(32); __flash_binary_end = .; } > CODE
  /* The loader's routine, alone at the start of a page: QEMU 11 aborts at an instruction that goes on in the next page if the
     memory protection covers only a part of the first (translator.c, record_save). */
  native_fix : ALIGN(4096) { *(native_fix) } > CODE
  .data : ALIGN(32) { _sdata = .; *(.ramfunc*) *(.data*) . = ALIGN(4); _edata = .; } > RAM AT > CODE
  _sidata = LOADADDR(.data);
  .bss (NOLOAD) : ALIGN(32) { _sbss = .; *(.bss*) *(COMMON) . = ALIGN(8); _ebss = .; } > RAM
  _stack_top = ORIGIN(RAM) + LENGTH(RAM);
}
