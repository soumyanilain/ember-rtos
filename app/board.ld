/* MPS2 AN385: code at 0, SRAM at 0x20000000. */
MEMORY {
  FLASH (rx)  : ORIGIN = 0x00000000, LENGTH = 4M
  SRAM  (rwx) : ORIGIN = 0x20000000, LENGTH = 4M
}
ENTRY(reset_handler)
SECTIONS {
  .text   : { KEEP(*(.vectors)) *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH
  .ARM.exidx : { *(.ARM.exidx*) } > FLASH
  .data   : { data_start = .; *(.data*) . = ALIGN(4); data_end = .; } > SRAM AT > FLASH
  data_load = LOADADDR(.data);
  .stacks (NOLOAD) : { *(.stacks*) } > SRAM
  .bss (NOLOAD) : { bss_start = .; *(.bss*) *(COMMON) . = ALIGN(8); bss_end = .; end = .; } > SRAM
  stack_top = ORIGIN(SRAM) + 0x100000;
}
