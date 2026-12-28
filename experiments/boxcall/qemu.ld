ENTRY(reset)
MEMORY { CODE (rx) : ORIGIN = 0x10000000, LENGTH = 512K  RAM (rwx) : ORIGIN = 0x30000000, LENGTH = 128K }
SECTIONS {
  .text : { _code_start = .; KEEP(*(.vectors)) *(.text*) *(.time_critical*) *(.rodata*) *(.ARM.*) . = ALIGN(32); _code_end = .; } > CODE
  .data : ALIGN(32) { _sdata = .; *(.data*) . = ALIGN(4); _edata = .; } > RAM AT > CODE
  _sidata = LOADADDR(.data);
  .bss (NOLOAD) : ALIGN(32) { _sbss = .; *(.bss*) *(COMMON) . = ALIGN(8); _ebss = .; } > RAM
  _stack_top = ORIGIN(RAM) + LENGTH(RAM);
}
