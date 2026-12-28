/*
 * pv-run lives at a fixed address, far from where programs are linked or
 * mapped, as one contiguous range [rt_start, rt_end) that it unmaps before the
 * program starts. The kernel puts the heap (brk) right after it.
 */
ENTRY(_start)
PHDRS
{
	text PT_LOAD FILEHDR PHDRS FLAGS(5);
	data PT_LOAD FLAGS(6);
	stack PT_GNU_STACK FLAGS(6);
}
SECTIONS
{
	. = 0x10000000000;		/* 1 TiB; inside the VM's low slots */
	rt_start = .;
	. += SIZEOF_HEADERS;
	.text : { *(.text .text.*) } :text
	.rodata : { *(.rodata .rodata.* .lrodata .lrodata.*) } :text
	. = ALIGN(4096);
	.data : { *(.data .data.* .ldata .ldata.*) } :data
	.bss : { *(.bss .bss.* .lbss .lbss.* COMMON) } :data
	. = ALIGN(4096);
	rt_end = .;
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
ASSERT(rt_loop_call - rt_loop_resumed == rt_loop_call_offset, "PV_LOOP_CALL in kmod/pv_loop.h")
