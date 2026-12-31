ENTRY(reset)
MEMORY { CODE (rx) : ORIGIN = 0x10000000, LENGTH = 512K  RAM (rwx) : ORIGIN = 0x30000000, LENGTH = 128K }
SECTIONS {
  .text : { __flash_binary_start = .; KEEP(*(.vectors)) *(.text*) *(.rodata*) *(.ARM.*) . = ALIGN(32); __flash_binary_end = .; } > CODE
  .data : ALIGN(32) { _sdata = .; *(.ramfunc*) *(.data*) . = ALIGN(4); _edata = .; } > RAM AT > CODE
  _sidata = LOADADDR(.data);
  .bss (NOLOAD) : ALIGN(32) { _sbss = .; *(.bss*) *(COMMON) . = ALIGN(8); _ebss = .; } > RAM
  _stack_top = ORIGIN(RAM) + LENGTH(RAM);
}
