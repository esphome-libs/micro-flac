/* Memory map for the RISC-V simulator. It has no caches, so the addresses only have to be the ones
   it maps; libc's memcpy() and the like stand in for the ROM's. */
MEMORY {
  text   (rx)  : ORIGIN = 0x42000020, LENGTH = 4M
  rodata (r)   : ORIGIN = 0x3C040020, LENGTH = 3M
  iram   (rx)  : ORIGIN = 0x42400000, LENGTH = 64K
  dram   (rwx) : ORIGIN = 0x3FC96500, LENGTH = 32K
}
INCLUDE sections.ld
