ENTRY(sim_start)
SECTIONS {
  /* ESP-IDF's builds for ESP32 chips before revision 3.0 take memcpy() and the like from libc, in
     IRAM. The other chips' are in ROM */
  .iram : { *libc.a:*(.literal .text .literal.* .text.*) } > iram
  .text : { *(.literal .text .literal.* .text.* .init .fini) } > text
  .rodata : { *(.rodata .rodata.* .gnu.linkonce.r.* .sdata2.* .srodata .srodata.*)
              *(.eh_frame .eh_frame.* .gcc_except_table .gcc_except_table.*) } > rodata
  .data : { *(.data .data.* .sdata .sdata.*) } > dram
  .bss (NOLOAD) : { *(.bss .bss.* COMMON .sbss .sbss.*) } > dram
  /* Tells objdump which bytes of .text are padding and literals */
  .xt.lit 0 : { KEEP(*(.xt.lit .xt.lit.* .gnu.linkonce.p.*)) }
  .xt.prop 0 : { KEEP(*(.xt.prop .xt.prop.* .gnu.linkonce.prop.*)) }
  /DISCARD/ : { *(.fini_array .fini_array.* .init_array .init_array.* .ctors .dtors .dtors.*) }
}
