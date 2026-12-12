// census: scan aarch64 Linux ELF files for things lxconv must rewrite or fix (spike S8).
// Usage: census FILE...   -> one TSV line per aarch64 ET_EXEC/ET_DYN file on stdout (see HEADER).
// static = no PT_INTERP and no DT_NEEDED. Non-ELF, non-aarch64 and ET_REL files are skipped silently.
#include <capstone/capstone.h>
#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define HEADER "path\ttype\tstatic\ttext_bytes\tsvc0\tsvc_other\tx18\tx18_write\ttpidr_mrs\ttpidr_msr\tmapsyms\tbad_congruence\tmin_align\ttextrel\texec_span\tx18_mnem"
#define MAXMN 64

static csh cs;

struct range { uint64_t lo, hi; };  // file-offset ranges of $d data inside code
struct mn { char name[32]; unsigned n; };

struct stats {
	uint64_t text, svc0, svc_other, x18, x18w, mrs, msr;
	struct mn mn[MAXMN]; int nmn;
};

static void count_mnem(struct stats *s, const char *m) {
	for (int i = 0; i < s->nmn; i++)
		if (!strcmp(s->mn[i].name, m)) { s->mn[i].n++; return; }
	if (s->nmn < MAXMN) { snprintf(s->mn[s->nmn].name, 32, "%s", m); s->mn[s->nmn++].n = 1; }
}

static int is_r18(uint16_t r) { return r == ARM64_REG_X18 || r == ARM64_REG_W18; }

// Linear sweep over one code range [off, off+len) of the file; skips $d ranges.
static void scan(const uint8_t *f, uint64_t off, uint64_t len, uint64_t vaddr,
                 const struct range *d, int nd, struct stats *s) {
	cs_insn *in = cs_malloc(cs);
	s->text += len;
	for (uint64_t i = 0; i + 4 <= len; i += 4) {
		uint64_t fo = off + i;
		int skip = 0;
		for (int k = 0; k < nd; k++) if (fo >= d[k].lo && fo < d[k].hi) { skip = 1; break; }
		if (skip) continue;
		uint32_t w; memcpy(&w, f + fo, 4);
		if (w == 0xd4000001) { s->svc0++; continue; }                 // svc #0
		if ((w & 0xffe0001f) == 0xd4000001) { s->svc_other++; continue; } // svc #imm, imm != 0
		if ((w & 0xffffffe0) == 0xd53bd040) { s->mrs++; continue; }   // mrs xN, tpidr_el0
		if ((w & 0xffffffe0) == 0xd51bd040) { s->msr++; continue; }   // msr tpidr_el0, xN
		// Every A64 GPR operand field sits at bit 0, 5, 10 or 16: decode only words that could name x18.
		if ((w & 31) != 18 && (w >> 5 & 31) != 18 && (w >> 10 & 31) != 18 && (w >> 16 & 31) != 18) continue;
		const uint8_t *p = f + fo; size_t sz = 4; uint64_t a = vaddr + i;
		if (!cs_disasm_iter(cs, &p, &sz, &a, in)) continue;
		cs_regs rr, ww; uint8_t nr = 0, nw = 0; int hit = 0, wr = 0;
		if (cs_regs_access(cs, in, rr, &nr, ww, &nw) != CS_ERR_OK) continue;
		for (int k = 0; k < nr; k++) hit |= is_r18(rr[k]);
		for (int k = 0; k < nw; k++) if (is_r18(ww[k])) hit = wr = 1;
		if (hit) { s->x18++; s->x18w += wr; count_mnem(s, in->mnemonic); }
	}
	cs_free(in, 1);
}

static int one(const char *path) {
	int fd = open(path, O_RDONLY);
	if (fd < 0) { perror(path); return 1; }
	struct stat st; fstat(fd, &st);
	if ((size_t)st.st_size < sizeof(Elf64_Ehdr)) { close(fd); return 0; }
	uint8_t *f = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (f == MAP_FAILED) { perror(path); return 1; }
	size_t fsz = st.st_size;
	Elf64_Ehdr *eh = (Elf64_Ehdr *)f;
	if (memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS64 ||
	    eh->e_machine != EM_AARCH64 || (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) ||
	    eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > fsz ||
	    eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > fsz) {
		munmap(f, fsz); return 0;
	}
	Elf64_Phdr *ph = (Elf64_Phdr *)(f + eh->e_phoff);
	Elf64_Shdr *sh = eh->e_shnum ? (Elf64_Shdr *)(f + eh->e_shoff) : NULL;
	struct stats s = {0};
	int interp = 0, needed = 0, textrel = 0, bad = 0, mapsyms = 0;
	uint64_t minalign = UINT64_MAX, xlo = UINT64_MAX, hi = 0;

	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type == PT_INTERP) interp = 1;
		if (ph[i].p_type == PT_LOAD) {
			if ((ph[i].p_offset ^ ph[i].p_vaddr) & 0x3fff) bad++;
			if (ph[i].p_align < minalign) minalign = ph[i].p_align;
			if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
			if ((ph[i].p_flags & PF_X) && ph[i].p_vaddr < xlo) xlo = ph[i].p_vaddr;
		}
		if (ph[i].p_type == PT_DYNAMIC && ph[i].p_offset + ph[i].p_filesz <= fsz) {
			Elf64_Dyn *d = (Elf64_Dyn *)(f + ph[i].p_offset);
			for (size_t k = 0; k < ph[i].p_filesz / sizeof *d && d[k].d_tag != DT_NULL; k++) {
				needed |= d[k].d_tag == DT_NEEDED;
				if (d[k].d_tag == DT_TEXTREL || (d[k].d_tag == DT_FLAGS && (d[k].d_un.d_val & DF_TEXTREL)))
					textrel = 1;
			}
		}
	}

	// Mapping symbols ($x/$d) from .symtab: collect $d ranges (as file offsets) per executable section.
	struct range d[4096]; int nd = 0;
	for (int i = 0; sh && i < eh->e_shnum; i++) {
		if (sh[i].sh_type != SHT_SYMTAB || sh[i].sh_link >= eh->e_shnum) continue;
		if (sh[i].sh_offset + sh[i].sh_size > fsz) continue;
		Elf64_Sym *sy = (Elf64_Sym *)(f + sh[i].sh_offset);
		const char *str = (const char *)f + sh[sh[i].sh_link].sh_offset;
		size_t n = sh[i].sh_size / sizeof *sy;
		for (size_t k = 0; k < n; k++) {
			const char *nm = str + sy[k].st_name;
			if (nm[0] != '$' || (nm[1] != 'x' && nm[1] != 'd') || (nm[2] && nm[2] != '.')) continue;
			mapsyms = 1;
			uint16_t sx = sy[k].st_shndx;
			if (nm[1] != 'd' || sx == 0 || sx >= eh->e_shnum || !(sh[sx].sh_flags & SHF_EXECINSTR)) continue;
			// $d runs until the next mapping symbol in the same section (or section end).
			uint64_t end = sh[sx].sh_addr + sh[sx].sh_size;
			for (size_t j = 0; j < n; j++) {
				const char *nj = str + sy[j].st_name;
				if (sy[j].st_shndx == sx && nj[0] == '$' && (nj[1] == 'x' || nj[1] == 'd') &&
				    sy[j].st_value > sy[k].st_value && sy[j].st_value < end) end = sy[j].st_value;
			}
			// shortcut: fixed cap on $d ranges; extra ones are scanned as code (overcounts), raise if it matters.
			if (nd < 4096) {
				uint64_t base = sh[sx].sh_offset - sh[sx].sh_addr;
				d[nd++] = (struct range){ base + sy[k].st_value, base + end };
			}
		}
	}

	int code_secs = 0;
	for (int i = 0; sh && i < eh->e_shnum; i++)
		if (sh[i].sh_type == SHT_PROGBITS && (sh[i].sh_flags & SHF_EXECINSTR) &&
		    sh[i].sh_offset + sh[i].sh_size <= fsz) {
			scan(f, sh[i].sh_offset, sh[i].sh_size, sh[i].sh_addr, d, nd, &s);
			code_secs++;
		}
	if (!code_secs)  // no section headers: fall back to executable segments
		for (int i = 0; i < eh->e_phnum; i++)
			if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X) && ph[i].p_offset + ph[i].p_filesz <= fsz)
				scan(f, ph[i].p_offset, ph[i].p_filesz, ph[i].p_vaddr, NULL, 0, &s);

	printf("%s\t%s\t%d\t%lu\t%lu\t%lu\t%lu\t%lu\t%lu\t%lu\t%d\t%d\t%lu\t%d\t%lu\t", path,
	       eh->e_type == ET_EXEC ? "exec" : "dyn", !interp && !needed, s.text, s.svc0, s.svc_other, s.x18, s.x18w,
	       s.mrs, s.msr, mapsyms, bad, minalign == UINT64_MAX ? 0 : minalign, textrel,
	       xlo == UINT64_MAX ? 0 : hi - xlo);
	for (int i = 0; i < s.nmn; i++) printf("%s%s:%u", i ? "," : "", s.mn[i].name, s.mn[i].n);
	putchar('\n');
	munmap(f, fsz);
	return 0;
}

int main(int argc, char **argv) {
	if (cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &cs) != CS_ERR_OK) { fputs("cs_open failed\n", stderr); return 2; }
	cs_option(cs, CS_OPT_DETAIL, CS_OPT_ON);
	if (argc > 1 && !strcmp(argv[1], "--header")) { puts(HEADER); return 0; }
	int rc = 0;
	for (int i = 1; i < argc; i++) rc |= one(argv[i]);
	cs_close(&cs);
	return rc;
}
