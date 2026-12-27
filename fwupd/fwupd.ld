ENTRY(fwupd_main)
MEMORY { RAM (rwx) : ORIGIN = 0x20003000, LENGTH = 0xE00 }
SECTIONS {
  .text : { KEEP(*(.text.entry)) *(.text*) *(.rodata*) } > RAM
  .data : { *(.data*) } > RAM
  .bss  : { *(.bss*) *(COMMON) } > RAM
}
