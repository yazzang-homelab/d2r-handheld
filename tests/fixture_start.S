// Module prologue in the Switch layout: a branch at offset 0, the MOD0 offset at offset 4.
	.section .text.start, "ax"
	.global __start
	.hidden __start
__start:
	b	fixture_main
	.word	__mod0 - __start

// Never executed: instructions the static scan in tools/nsotool.py has to find.
	.section .text.scan, "ax"
fixture_scan_targets:
	svc	#0x26
	svc	#0x26
	svc	#0x01
	mrs	x1, tpidrro_el0
	mrs	x2, tpidr_el0
	ret

	.section .rodata.mod0, "a"
	.balign	4
__mod0:
	.ascii	"MOD0"
	.word	_DYNAMIC - __mod0
	.word	__fixture_bss_start - __mod0
	.word	__fixture_bss_end - __mod0
	.word	0, 0, 0
