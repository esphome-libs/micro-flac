/* Memory map of the simulated ESP32-S3 (addresses as on the chip). Code and constants are cached
   flash; .data, .bss and the stack are internal RAM. */
MEMORY {
  text   (rx)  : ORIGIN = 0x42000020, LENGTH = 8M
  rodata (r)   : ORIGIN = 0x3C040020, LENGTH = 3M
  iram   (rx)  : ORIGIN = 0x40380000, LENGTH = 64K
  dram   (rwx) : ORIGIN = 0x3FC96500, LENGTH = 32K
}
INCLUDE sections.ld
