/* link_big.ld — link.ld for programs with more data than fits below tohost.
 *
 * Code and initialised data stay at 0x80000000 and must end below tohost
 * (0x80040000, where gem5 polls); .bss, and after it the harts' stacks
 * (crt.S puts them at _end), go above it, from 0x80100000. */
OUTPUT_ARCH( "riscv" )
ENTRY(_start)

SECTIONS
{
  . = 0x80000000;

  .text.init : { *(.text.init) }
  .text      : { *(.text) *(.text.*) }
  .rodata    : { *(.rodata .rodata.*) }

  .data  : { *(.data) }
  .sdata : {
    __global_pointer$ = . + 0x800;
    *(.srodata*) *(.sdata .sdata.* .gnu.linkonce.s.*)
  }
  .tdata : { _tls_data = .; *(.tdata.begin) *(.tdata) *(.tdata.end) }
  .tbss  : { *(.tbss) *(.tbss.end) }
  __low_end = .;
  ASSERT(__low_end <= 0x80040000, "code and data overlap tohost")

  . = 0x80040000;
  .tohost : { *(.tohost) }

  . = 0x80100000;
  __bss_start = .;
  .bss : {
    . = ALIGN(16);
    *(.sbss .sbss.* .gnu.linkonce.sb.*) *(.scommon)
    *(.bss .bss.*) *(COMMON)
  }
  __bss_end = .;

  . = ALIGN(64);
  _end = .;
}
