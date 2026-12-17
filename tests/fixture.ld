/* Lays the fixture out like an NSO: page-aligned text, rodata (with the dynamic tables), data + bss. */
PHDRS
{
	text PT_LOAD FLAGS(5);
	rodata PT_LOAD FLAGS(4);
	data PT_LOAD FLAGS(6);
	dynamic PT_DYNAMIC;
}

SECTIONS
{
	. = 0;
	.text : { KEEP(*(.text.start)) *(.text .text.*) *(.plt .plt.*) } :text
	. = ALIGN(0x1000);
	.rodata : { KEEP(*(.rodata.mod0)) *(.rodata .rodata.*) } :rodata
	.dynsym : { *(.dynsym) } :rodata
	.dynstr : { *(.dynstr) } :rodata
	.hash : { *(.hash) } :rodata
	.rela.dyn : { *(.rela.dyn) } :rodata
	.rela.plt : { *(.rela.plt) } :rodata
	. = ALIGN(0x1000);
	.data.rel.ro : { *(.data.rel.ro .data.rel.ro.*) } :data
	.dynamic : { *(.dynamic) } :data :dynamic
	.got : { *(.got) *(.got.plt) } :data
	.data : { *(.data .data.*) } :data
	HIDDEN(__fixture_bss_start = .);
	.bss : { *(.bss .bss.*) *(COMMON) } :data
	HIDDEN(__fixture_bss_end = .);
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.gnu.hash) }
}
