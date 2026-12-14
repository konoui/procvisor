// SPDX-License-Identifier: GPL-2.0
/* Map an ELF program and its interpreter, like the kernel's execve does. */
#include <linux/elf.h>
#include <linux/fcntl.h>
#include <linux/mman.h>

#include "rt.h"

#define MAX_PHDRS	64

struct elf {
	u64 bias, entry, phdr;
	unsigned int phnum;
	char interp[256];
};

static long map(u64 addr, u64 len, int prot, int flags, int fd, u64 off)
{
	return SYS(mmap, addr, len, prot, flags, fd, off);
}

static void map_segment(const char *path, int fd, const Elf64_Phdr *p, u64 bias,
			struct rt_image *img)
{
	u64 va = bias + p->p_vaddr, start = PG_DOWN(va), file_end = va + p->p_filesz;
	u64 end = PG_UP(va + p->p_memsz), map_end = PG_UP(file_end);
	int prot = (p->p_flags & PF_R ? PROT_READ : 0) | (p->p_flags & PF_W ? PROT_WRITE : 0) |
		   (p->p_flags & PF_X ? PROT_EXEC : 0);
	long r;

	if (rt_xom && (prot & PROT_EXEC) && !(prot & PROT_WRITE)) {
		if (img->nr_code == sizeof(img->code) / sizeof(img->code[0]))
			rt_die("too many code segments:", path, 0);
		img->code[img->nr_code++] = (struct pv_range){ start, end - start };
		prot = PROT_NONE;	/* the module makes it executable */
	}
	if (p->p_filesz) {
		r = map(start, map_end - start, prot, MAP_PRIVATE | MAP_FIXED, fd,
			PG_DOWN(p->p_offset));
		if (IS_ERR(r))
			rt_die("cannot map", path, r);
	} else {
		map_end = start;
	}
	if (p->p_memsz > p->p_filesz) {		/* .bss */
		if (p->p_filesz && (prot & PROT_WRITE))
			memset((void *)file_end, 0, map_end - file_end);
		if (end > map_end) {
			r = map(map_end, end - map_end, prot,
				MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
			if (IS_ERR(r))
				rt_die("cannot map", path, r);
		}
	}
}

static void load_one(const char *path, int fd, struct elf *e, struct rt_image *img)
{
	static Elf64_Phdr ph[MAX_PHDRS];
	u64 lo = ~0ULL, hi = 0, align = PG, size;
	Elf64_Ehdr eh;
	unsigned int i;
	long r;

	r = SYS(pread64, fd, &eh, sizeof(eh), 0);
	if (r != sizeof(eh) || eh.e_ident[0] != 0x7f || eh.e_ident[1] != 'E' ||
	    eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F' || eh.e_ident[4] != ELFCLASS64 ||
	    eh.e_machine != EM_X86_64 || (eh.e_type != ET_EXEC && eh.e_type != ET_DYN))
		rt_die("not an x86-64 ELF program:", path, 0);
	size = (u64)eh.e_phnum * sizeof(ph[0]);
	if (!eh.e_phnum || eh.e_phnum > MAX_PHDRS || eh.e_phentsize != sizeof(ph[0]) ||
	    SYS(pread64, fd, ph, size, eh.e_phoff) != (long)size)
		rt_die("bad program headers:", path, 0);

	e->interp[0] = 0;
	for (i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_INTERP) {
			if (ph[i].p_filesz < 2 || ph[i].p_filesz > sizeof(e->interp) ||
			    SYS(pread64, fd, e->interp, ph[i].p_filesz, ph[i].p_offset) !=
			    (long)ph[i].p_filesz || e->interp[ph[i].p_filesz - 1])
				rt_die("bad PT_INTERP:", path, 0);
		}
		if (ph[i].p_type != PT_LOAD || !ph[i].p_memsz)
			continue;
		if (ph[i].p_filesz > ph[i].p_memsz || ph[i].p_vaddr >> 47 || ph[i].p_memsz >> 47 ||
		    (ph[i].p_vaddr - ph[i].p_offset) % PG)
			rt_die("bad segment:", path, 0);
		if (PG_DOWN(ph[i].p_vaddr) < lo)
			lo = PG_DOWN(ph[i].p_vaddr);
		if (PG_UP(ph[i].p_vaddr + ph[i].p_memsz) > hi)
			hi = PG_UP(ph[i].p_vaddr + ph[i].p_memsz);
		if (ph[i].p_align > align && !(ph[i].p_align & (ph[i].p_align - 1)) &&
		    ph[i].p_align <= 1UL << 30)
			align = ph[i].p_align;
	}
	if (lo >= hi)
		rt_die("nothing to load:", path, 0);

	/* Reserve the whole image first, so the segments land on nothing else. */
	if (eh.e_type == ET_EXEC) {
		r = map(lo, hi - lo, PROT_NONE,
			MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
		if (IS_ERR(r) || (u64)r != lo)
			rt_die("cannot reserve the address range of", path, r);
		e->bias = 0;
	} else {
		u64 want = hi - lo + align - PG, at;

		r = map(0, want, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (IS_ERR(r))
			rt_die("cannot reserve memory for", path, r);
		at = (r + align - 1) & ~(align - 1);
		if (at != (u64)r)
			SYS(munmap, r, at - r);
		if (at + (hi - lo) != r + want)
			SYS(munmap, at + (hi - lo), r + want - at - (hi - lo));
		e->bias = at - lo;
	}

	e->phdr = 0;
	for (i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD || !ph[i].p_memsz)
			continue;
		map_segment(path, fd, &ph[i], e->bias, img);
		if (eh.e_phoff >= ph[i].p_offset && eh.e_phoff - ph[i].p_offset < ph[i].p_filesz)
			e->phdr = e->bias + ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset);
	}
	e->entry = e->bias + eh.e_entry;
	e->phnum = eh.e_phnum;
}

void rt_load(const char *path, int fd, struct rt_image *img)
{
	static struct elf prog, interp;

	img->nr_code = 0;
	load_one(path, fd, &prog, img);
	if (rt_shuffle) {
		if (prog.interp[0])
			rt_die("--shuffle needs a static program:", path, 0);
		prog.entry = rt_shuffle_code(path, fd, prog.bias);
	}
	img->entry = img->start = prog.entry;
	img->phdr = prog.phdr;
	img->phnum = prog.phnum;
	img->base = 0;
	if (prog.interp[0]) {
		long ifd = SYS(openat, AT_FDCWD, prog.interp, O_RDONLY | O_CLOEXEC);

		if (ifd < 0)
			rt_die("cannot open the interpreter", prog.interp, ifd);
		load_one(prog.interp, ifd, &interp, img);
		SYS(close, ifd);
		img->base = interp.bias;
		img->start = interp.entry;
	}
}
