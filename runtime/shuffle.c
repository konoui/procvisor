// SPDX-License-Identifier: GPL-2.0
/*
 * --shuffle: put the functions of the program in a random order.
 *
 * Only for programs built for it: static PIE, -ffunction-sections,
 * -falign-functions=16, -fno-jump-tables, linked with --emit-relocs and
 * --no-relax (see demo/Makefile). Everything else is refused.
 *
 * The code segment is replaced by anonymous memory. Each function moves as a
 * whole, so only references that leave a function, found through the
 * relocations, and pointers to functions in data (.rela.dyn, applied later by
 * the program itself) have to change. The order is known only to pv-run's
 * memory, which is gone before the program starts.
 */
#include <linux/elf.h>
#include <linux/mman.h>
#include <asm/stat.h>

#include "rt.h"

#define SHT_RELR_		19
#define R_PC32			2
#define R_PLT32			4
#define R_RELATIVE		8
#define R_GOTPCREL		9
#define R_GOTPCRELX		41
#define R_REX_GOTPCRELX		42
#define ALIGN16(x)		(((x) + 15) & ~15UL)
#define MAX_FUNCS		8192

static u64 old_start[MAX_FUNCS + 1];	/* sorted; the last one is the end */
static u64 new_start[MAX_FUNCS];
static u32 order[MAX_FUNCS];
static u32 nr_funcs;
static const char *prog;

__attribute__((noreturn)) static void bad(const char *why)
{
	rt_print("pv-run: --shuffle: ");
	rt_print(why);
	rt_print("\n");
	rt_die("cannot shuffle", prog, 0);
}

static int in_text(u64 a)
{
	return a >= old_start[0] && a < old_start[nr_funcs];
}

/* How far the function at @a moves. */
static u64 delta(u64 a)
{
	u32 lo = 0, hi = nr_funcs;

	if (!in_text(a))
		return 0;
	while (hi - lo > 1) {
		u32 mid = (lo + hi) / 2;

		if (old_start[mid] <= a)
			lo = mid;
		else
			hi = mid;
	}
	return new_start[lo] - old_start[lo];
}

static void add_func(u64 a)
{
	u32 i = nr_funcs;

	if (nr_funcs == MAX_FUNCS)
		bad("too many functions");
	while (i && old_start[i - 1] > a) {
		old_start[i] = old_start[i - 1];
		i--;
	}
	if (i && old_start[i - 1] == a) {	/* an alias: undo */
		for (; i < nr_funcs; i++)
			old_start[i] = old_start[i + 1];
		return;
	}
	old_start[i] = a;
	nr_funcs++;
}

static u64 random_below(u64 n)
{
	u64 r;

	if (SYS(getrandom, &r, sizeof(r), 0) != sizeof(r))
		bad("no random numbers");
	return r % n;
}

static void choose_order(void)
{
	u64 at = old_start[0];
	u32 i, j, t;

	for (i = 0; i < nr_funcs; i++)
		order[i] = i;
	for (i = nr_funcs - 1; i; i--) {
		j = random_below(i + 1);
		t = order[i];
		order[i] = order[j];
		order[j] = t;
	}
	for (i = 0; i < nr_funcs; i++) {
		j = order[i];
		new_start[j] = at;
		at += old_start[j + 1] - old_start[j];
	}
}

/* References from @sec. A PC-relative field changes if either end moves. */
static void fix_code(const Elf64_Shdr *sec, const Elf64_Rela *r, u64 n, u64 bias)
{
	for (; n--; r++) {
		u64 at = r->r_offset, to;
		int *field;

		switch (ELF64_R_TYPE(r->r_info)) {
		case R_PC32:
		case R_PLT32:
		case R_GOTPCREL:
		case R_GOTPCRELX:
		case R_REX_GOTPCRELX:
			break;
		default:
			bad("unexpected relocation in the code");
		}
		if (at < sec->sh_addr || at + 4 > sec->sh_addr + sec->sh_size)
			bad("bad relocation offset");
		field = (int *)(bias + at + delta(at));
		to = at + 4 + *field;
		*field += (int)(delta(to) - delta(at));
	}
}

u64 rt_shuffle_code(const char *path, int fd, u64 bias)
{
	const Elf64_Shdr *sh, *text = 0, *sym = 0;
	const Elf64_Sym *s;
	const Elf64_Ehdr *eh;
	u64 start, len, i, j, fsize;
	struct stat st;
	long file, r;

	prog = path;
	r = SYS(fstat, fd, &st);
	if (r)
		rt_die("cannot stat", path, r);
	fsize = st.st_size;
	file = SYS(mmap, 0, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
	if (IS_ERR(file))
		rt_die("cannot map", path, file);
	eh = (void *)file;
	if (eh->e_type != ET_DYN || !eh->e_shnum || eh->e_shentsize != sizeof(*sh) ||
	    eh->e_shoff > fsize || eh->e_shnum * sizeof(*sh) > fsize - eh->e_shoff)
		bad("not a static PIE with section headers");
	sh = (void *)(file + eh->e_shoff);
	for (i = 0; i < eh->e_shnum; i++) {
		if (sh[i].sh_type != SHT_NOBITS &&
		    (sh[i].sh_offset > fsize || sh[i].sh_size > fsize - sh[i].sh_offset))
			bad("bad section");
		if ((sh[i].sh_flags & SHF_ALLOC) && (sh[i].sh_flags & SHF_EXECINSTR)) {
			if (text)
				bad("more than one code section");
			text = &sh[i];
		}
		if (sh[i].sh_type == SHT_SYMTAB)
			sym = &sh[i];
		if (sh[i].sh_type == SHT_RELR_)
			bad("SHT_RELR is not supported");
	}
	if (!text || !sym || text->sh_type != SHT_PROGBITS)
		bad("no code section or no symbols");

	s = (void *)(file + sym->sh_offset);
	for (i = 0; i < sym->sh_size / sizeof(*s); i++)
		if (ELF64_ST_TYPE(s[i].st_info) == STT_FUNC && &sh[s[i].st_shndx] == text)
			add_func(s[i].st_value);
	if (!nr_funcs || old_start[0] != text->sh_addr)
		bad("code outside of functions");
	old_start[nr_funcs] = ALIGN16(text->sh_addr + text->sh_size);
	for (i = 0; i < nr_funcs; i++)
		if (old_start[i] % 16 || old_start[i] >= old_start[i + 1])
			bad("functions are not aligned to 16 bytes");
	choose_order();

	start = PG_DOWN(bias + text->sh_addr);
	len = PG_UP(bias + text->sh_addr + text->sh_size) - start;
	r = SYS(mmap, start, len, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if (IS_ERR(r))
		rt_die("cannot allocate memory", NULL, r);
	memset((void *)start, 0xcc, len);
	for (i = 0; i < nr_funcs; i++) {
		u64 end = old_start[i + 1];

		if (end > text->sh_addr + text->sh_size)
			end = text->sh_addr + text->sh_size;
		memcpy((void *)(bias + new_start[i]),
		       (void *)(file + text->sh_offset + old_start[i] - text->sh_addr),
		       end - old_start[i]);
	}

	j = 0;
	for (i = 0; i < eh->e_shnum; i++) {
		const Elf64_Rela *rel = (void *)(file + sh[i].sh_offset);
		u64 n = sh[i].sh_size / sizeof(*rel), k, from, size;

		if (sh[i].sh_type != SHT_RELA)
			continue;
		if (!(sh[i].sh_flags & SHF_ALLOC)) {
			if (sh[i].sh_info >= eh->e_shnum)
				bad("bad relocation section");
			if (&sh[sh[i].sh_info] == text) {
				fix_code(text, rel, n, bias);
				j = 1;
			} else if (sh[sh[i].sh_info].sh_flags & SHF_ALLOC) {
				/* Absolute pointers are in .rela.dyn as well. */
				for (k = 0; k < n; k++)
					if (ELF64_R_TYPE(rel[k].r_info) != 1 /* R_X86_64_64 */)
						bad("unexpected relocation in data");
			}
			continue;
		}
		/* .rela.dyn: patch what the program is going to apply. */
		from = PG_DOWN(bias + sh[i].sh_addr);
		size = PG_UP(bias + sh[i].sh_addr + sh[i].sh_size) - from;
		r = SYS(mprotect, from, size, PROT_READ | PROT_WRITE);
		for (k = 0; k < n && !r; k++) {
			Elf64_Rela *m = (Elf64_Rela *)(bias + sh[i].sh_addr) + k;

			if (ELF64_R_TYPE(m->r_info) != R_RELATIVE)
				bad("unexpected dynamic relocation");
			m->r_addend += delta(m->r_addend);
		}
		r = r ? r : SYS(mprotect, from, size, PROT_READ);
		if (r)
			rt_die("cannot patch", path, r);
	}
	if (!j)
		bad("no relocations for the code (link with --emit-relocs)");

	r = SYS(mprotect, start, len, rt_xom ? PROT_NONE : PROT_READ | PROT_EXEC);
	if (r)
		rt_die("cannot protect the code", path, r);
	i = eh->e_entry + delta(eh->e_entry);
	SYS(munmap, file, fsize);
	return bias + i;
}
