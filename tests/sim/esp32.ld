/* Memory map of the simulated ESP32 */
MEMORY {
  text   (rx)  : ORIGIN = 0x400D0020, LENGTH = 3M
  rodata (r)   : ORIGIN = 0x3F400020, LENGTH = 256K
  iram   (rx)  : ORIGIN = 0x40080400, LENGTH = 64K
  dram   (rwx) : ORIGIN = 0x3FFB0000, LENGTH = 32K
}
INCLUDE sections.ld
