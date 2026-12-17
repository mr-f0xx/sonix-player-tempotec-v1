/* The minimal ARMv7 interpreter for the obfuscated ADI core. See the
 * header for why it exists. The decode covers the executed classes
 * (131 (cond, op-byte) classes; 76 base mnemonics incl. the NEON subset
 * the cipher path uses); anything outside aborts loudly. */
#include "arminterp.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define AI_MAX_IMAGES 12
#define AI_MAX_EXT    2048

struct ai_image {
	uint8_t *base;           /* host pointer of the mapped segment set */
	uint32_t bias;           /* the address the image's vaddr 0 sits at */
	uint32_t len;            /* mapped length (MemSiz of the PT_LOADs) */
	const void *elf;         /* the original ELF bytes (for .dynsym) */
	size_t elf_len;
};

struct ai_ext {
	/* the C++ mangled names routinely run past 64 bytes (the libc++
	 * shared_weak_count/type_info names), and a truncated name never
	 * matches its lookup again -- size the slot for the real names. */
	char name[256];
	uint32_t (*fn)(arm_interp_t *, void *ud);
	void *ud;
};

struct arm_interp {
	struct ai_image imgs[AI_MAX_IMAGES];
	int nimgs;
	uint32_t img_len;        /* the bias-0 image length (the stack window
				  * sits directly above it in the same block) */
	struct ai_ext ext[AI_MAX_EXT];
	int next_ext;
	uint32_t heap_top;       /* bump pointer in the heap region */
	uint32_t r[16];          /* r0..r12, sp, lr, pc */
	uint32_t cpsr;           /* N Z C V in bits 31..28 */
	uint32_t fpscr;          /* VFP N Z C V in bits 31..28 */
	uint64_t d[32];          /* the NEON/FP d registers (q = pairs) */
	uint32_t *regs;          /* scratch: the caller's stack region */
	uint32_t ret_sentinel;
	uint32_t it_cond, it_mask; /* the Thumb IT block state */
	int running;
	int call_depth;            /* host external handlers may re-enter */
};

/* ---- the ARM address space: images, a heap, and a stack -------------- */

static void ai_ring_dump(arm_interp_t *ai);

/* the last-decoded ring: the fault dump shows the path that led there */
#define AI_RING 32
static uint32_t g_ring_pc[AI_RING], g_ring_w[AI_RING];
static int g_ring_i;


/* The stack sits between the heap and SSC. Besides providing normal
 * sp-relative frames, this preserves the ARM process's unsigned pointer
 * ordering; the obfuscated dispatch compares stack and image addresses. */
#define AI_STACK_BASE 0x0ff00000u
#define AI_STACK_SIZE 0x00100000u

static uint8_t *ai_ptr(arm_interp_t *ai, uint32_t addr, uint32_t len) {
	for (int i = 0; i < ai->nimgs; i++) {
		uint32_t off = addr - ai->imgs[i].bias;
		if (off < ai->imgs[i].len && len <= ai->imgs[i].len - off)
			return ai->imgs[i].base + off;
	}
	if (addr >= AI_HEAP_BASE && addr - AI_HEAP_BASE < AI_HEAP_SIZE &&
	    len <= AI_HEAP_SIZE - (addr - AI_HEAP_BASE))
		return ai->imgs[0].base + ai->imgs[0].len + AI_STACK_SIZE +
		       (addr - AI_HEAP_BASE);
	return NULL;
}

static uint8_t *ai_stack_ptr(arm_interp_t *ai, uint32_t addr, uint32_t len) {
	if (addr >= AI_STACK_BASE && addr - AI_STACK_BASE < AI_STACK_SIZE &&
	    len <= AI_STACK_SIZE - (addr - AI_STACK_BASE))
		return ai->imgs[0].base + ai->imgs[0].len +
		       (addr - AI_STACK_BASE);
	return NULL;
}

static uint32_t g_watch_addr;
static int g_watch_addr_init;

static uint8_t *ai_mem(arm_interp_t *ai, uint32_t addr, uint32_t len) {
	if (!g_watch_addr_init) {
		g_watch_addr_init = 1;
		const char *e = getenv("AI_WATCH_ADDR");
		if (e) g_watch_addr = (uint32_t)strtoul(e, NULL, 16);
	}
	if (g_watch_addr && addr >= g_watch_addr && addr < g_watch_addr + 64)
		fprintf(stderr, "MEM %08x len=%u pc=%08x lr=%08x\n", addr, len, ai->r[15], ai->r[14]);
	uint8_t *p = ai_ptr(ai, addr, len);
	if (p)
		return p;
	return ai_stack_ptr(ai, addr, len);
}

static uint32_t ai_ld(arm_interp_t *ai, uint32_t addr) {
	uint8_t *p = ai_mem(ai, addr, 4);
	if (!p) {
		fprintf(stderr, "arminterp: load fault at %#x (pc=%#x)\n",
			addr, ai->r[15]);
		ai_ring_dump(ai);
		ai->running = 0;
		return 0;
	}
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ai_st(arm_interp_t *ai, uint32_t addr, uint32_t v) {
	if (g_watch_addr && addr >= g_watch_addr && addr < g_watch_addr + 64)
		fprintf(stderr, "ST %08x = %08x pc=%08x\n", addr, v, ai->r[15]);
	uint8_t *p = ai_mem(ai, addr, 4);
	if (!p) {
		fprintf(stderr, "arminterp: store fault at %#x (pc=%#x)\n",
			addr, ai->r[15]);
		ai_ring_dump(ai);
		ai->running = 0;
		return;
	}
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

/* ---- flags ----------------------------------------------------------- */

static void ai_setnz(arm_interp_t *ai, uint32_t v) {
	ai->cpsr &= ~0xC0000000u;
	if (v & 0x80000000u)
		ai->cpsr |= 0x80000000u;
	if (v == 0)
		ai->cpsr |= 0x40000000u;
}

static void ai_set_add_flags(arm_interp_t *ai, uint32_t a, uint32_t b,
			     uint32_t res) {
	ai_setnz(ai, res);
	ai->cpsr = (ai->cpsr & ~(3u << 28)) |
		   ((res < a) ? 1u : 0u) << 29 |
		   (((~(a ^ b) & (a ^ res)) & 0x80000000u) ? 1u : 0u) << 28;
}

static void ai_set_sub_flags(arm_interp_t *ai, uint32_t a, uint32_t b,
			     uint32_t res) {
	ai_setnz(ai, res);
	ai->cpsr = (ai->cpsr & ~(3u << 28)) |
		   ((a >= b) ? 1u : 0u) << 29 |
		   ((((a ^ b) & (a ^ res)) & 0x80000000u) ? 1u : 0u) << 28;
}

static int ai_cond(arm_interp_t *ai, uint32_t cond) {
	uint32_t f = ai->cpsr >> 28;
	int N = (f >> 3) & 1, Z = (f >> 2) & 1, C = (f >> 1) & 1, V = f & 1;
	switch (cond) {
	case 0: return Z;
	case 1: return !Z;
	case 2: return C;
	case 3: return !C;
	case 4: return N;
	case 5: return !N;
	case 6: return V;
	case 7: return !V;
	case 8: return C && !Z;
	case 9: return !C || Z;
	case 10: return N == V;
	case 11: return N != V;
	case 12: return !Z && (N == V);
	case 13: return Z || (N != V);
	case 14: return 1;
	default: return 0;
	}
}

/* ---- the barrel shifter (with carry) ---------------------------------- */

static uint32_t ai_shf(arm_interp_t *ai, uint32_t v, uint32_t type,
		       uint32_t amt, int *carry) {
	amt &= 0xff;
	if (type == 0) { /* LSL */
		if (amt == 0) return v;
		if (amt > 32) { if (carry) *carry = 0; return 0; }
		if (carry) *carry = amt <= 32 ? ((v >> (32 - amt)) & 1) : 0;
		return amt == 32 ? 0 : v << amt;
	}
	if (type == 1) { /* LSR */
		if (amt == 0) { if (carry) *carry = (v >> 31) & 1; return 0; }
		if (amt >= 32) {
			if (carry) *carry = amt == 32 ? (v >> 31) & 1 : 0;
			return 0;
		}
		if (carry) *carry = (v >> (amt - 1)) & 1;
		return v >> amt;
	}
	if (type == 2) { /* ASR */
		if (amt == 0) {
			if (carry) *carry = (v >> 31) & 1;
			return (v & 0x80000000u) ? 0xffffffffu : 0;
		}
		if (amt >= 32) {
			if (carry) *carry = (v >> 31) & 1;
			return (v & 0x80000000u) ? 0xffffffffu : 0;
		}
		if (carry) *carry = (v >> (amt - 1)) & 1;
		return (uint32_t)((int32_t)v >> amt);
	}
	/* ROR / RRX */
	if (amt == 0) { /* RRX */
		uint32_t c = carry ? *carry : ((ai->cpsr >> 29) & 1);
		if (carry) *carry = v & 1;
		return (v >> 1) | (c << 31);
	}
	if (carry) *carry = (v >> ((amt - 1) & 31)) & 1;
	amt &= 31;
	return (v >> amt) | (v << ((32 - amt) & 31));
}

/* ---- the interpreter loop --------------------------------------------- */

static uint32_t ai_ror_imm(arm_interp_t *ai, uint32_t imm12, int *carry) {
	uint32_t r = imm12 & 0xff, s = (imm12 >> 8) & 0xf;
	if (s == 0)
		return r; /* rotate 0: the value unchanged (not RRX) */
	return ai_shf(ai, r, 3, s * 2, carry);
}

/* NEON helpers: the executed subset operates on q/d registers as bytes. */
static uint8_t *ai_dreg(arm_interp_t *ai, int d) {
	return (uint8_t *)&ai->d[d & 31];
}

static uint32_t ai_sget(arm_interp_t *ai, uint32_t s) {
	uint32_t halves[2];
	memcpy(halves, &ai->d[(s >> 1) & 31], sizeof(halves));
	return halves[s & 1];
}

static void ai_sset(arm_interp_t *ai, uint32_t s, uint32_t v) {
	uint32_t halves[2];
	uint64_t *dst = &ai->d[(s >> 1) & 31];
	memcpy(halves, dst, sizeof(halves));
	halves[s & 1] = v;
	memcpy(dst, halves, sizeof(halves));
}

static float ai_sfloat(arm_interp_t *ai, uint32_t s) {
	uint32_t v = ai_sget(ai, s);
	float f;
	memcpy(&f, &v, sizeof(f));
	return f;
}

static void ai_sset_float(arm_interp_t *ai, uint32_t s, float f) {
	uint32_t v;
	memcpy(&v, &f, sizeof(v));
	ai_sset(ai, s, v);
}

static void ai_ring_dump(arm_interp_t *ai) {
	fprintf(stderr, "arminterp: ring (pc, w):\n");
	for (int k = 0; k < AI_RING; k++) {
		int i = (g_ring_i + k) % AI_RING;
		if (!g_ring_pc[i])
			continue;
		fprintf(stderr, "  pc=%08x w=%08x\n", g_ring_pc[i],
			g_ring_w[i]);
	}
	fprintf(stderr, "  r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x\n",
		ai->r[0], ai->r[1], ai->r[2], ai->r[3], ai->r[4], ai->r[5]);
}


static void ai_undef_op(arm_interp_t *ai, uint32_t w) {
	fprintf(stderr, "arminterp: unhandled instruction %#x at pc=%#x\n",
		w, ai->r[15]);
	ai_ring_dump(ai);
	ai->running = 0;
}

/* ---- the Thumb / Thumb-2 subset ----------------------------------------
 * The C++ runtime closure (the ctors and the helpers the obfuscated
 * entry points reach) is compiled Thumb. The decoder covers the
 * compiler-generated subset: the 16-bit moves/loads/stores/branches,
 * cbz/cbnz, the IT block condition tracking, and the 32-bit T2 data
 * processing, load/store (immediate/pre/post), ldm/stm, ldrd/strd and
 * the branch family. Anything else stops loudly. */

static uint16_t ai_ldh(arm_interp_t *ai, uint32_t addr) {
	uint8_t *p = ai_mem(ai, addr, 2);
	if (!p) {
		fprintf(stderr,
			"arminterp: load16 fault at %#x (pc=%#x)\n",
			addr, ai->r[15]);
		ai_ring_dump(ai);
		ai->running = 0;
		return 0;
	}
	return (uint16_t)(p[0] | (p[1] << 8));
}

/* flag helpers shared with the Thumb decode */
static void ai_setnzcv(arm_interp_t *ai, uint32_t res, int carry,
		       int carry_in) {
	(void)carry_in;
	ai_setnz(ai, res);
	if (carry >= 0)
		ai->cpsr = (ai->cpsr & ~(1u << 29)) |
			   (uint32_t)(carry ? 1u : 0u) << 29;
}

static void ai_thumb_undef(arm_interp_t *ai, uint32_t pc, uint16_t hw1,
			   uint16_t hw2) {
	fprintf(stderr,
		"arminterp: unhandled Thumb %#04x%04x at pc=%#x\n",
		hw1, hw2, pc);
	ai_ring_dump(ai);
	ai->running = 0;
}

static uint32_t g_watch_pc;
static int g_watch_init;
static int g_watch_hits;

static void ai_step_thumb(arm_interp_t *ai) {
	uint32_t pc0 = ai->r[15] & ~1u; /* the Thumb pc: current + 4 base */
	uint16_t hw = ai_ldh(ai, pc0);
	if (!ai->running)
		return;
	if (!g_watch_init) {
		g_watch_init = 1;
		const char *e = getenv("AI_WATCH_PC");
		if (e)
			g_watch_pc = (uint32_t)strtoul(e, NULL, 16);
	}
	if (g_watch_pc && (pc0 == g_watch_pc || (pc0 | 1u) == g_watch_pc) &&
	    g_watch_hits < 8) {
		g_watch_hits++;
		fprintf(stderr,
			"TWATCH pc=%08x: r0=%08x r1=%08x r2=%08x r3=%08x "
			"r4=%08x r5=%08x r7=%08x r8=%08x r9=%08x sp=%08x lr=%08x "
			"it_cond=%x it_mask=%x cpsr=%08x\n",
			pc0, ai->r[0], ai->r[1], ai->r[2], ai->r[3], ai->r[4],
			ai->r[5], ai->r[7], ai->r[8], ai->r[9], ai->r[13],
			ai->r[14], ai->it_cond, ai->it_mask, ai->cpsr);
		fprintf(stderr, "  hw=%04x\n", hw);
		for (int k = 0; k < 8; k++) {
			uint32_t v = 0;
			arm_interp_read(ai, ai->r[0] + (uint32_t)k * 4, &v, 4);
			fprintf(stderr, "  [r0+%02x] = %08x\n", k * 4, v);
		}
		if (g_watch_hits == 1 && getenv("AI_WATCH_RING"))
			ai_ring_dump(ai);
	}
	g_ring_pc[g_ring_i] = pc0;
	g_ring_w[g_ring_i] = hw;
	g_ring_i = (g_ring_i + 1) % AI_RING;
	uint32_t next = pc0 + ((hw & 0xE000) == 0xE000 &&
			       (hw & 0x1800) != 0x0000
			       ? 4 : 2); /* 32-bit T2 instructions */
	uint32_t nextpc = next;

	/* The IT mask's low set bit is its end marker. Above that bit are
	 * the condition-bit-0 values for instructions 2..4. Keep an
	 * instruction index in it_cond[7:4]; the first instruction always
	 * uses firstcond, including when the mask's top bit is set. */
	uint32_t cond = 0xe;
	int in_it = ai->it_mask != 0;
	if (ai->it_mask) {
		uint32_t idx = ai->it_cond >> 4;
		uint32_t first = ai->it_cond & 0xf;
		uint32_t count = (ai->it_mask & 1) ? 4 :
				 (ai->it_mask & 2) ? 3 :
				 (ai->it_mask & 4) ? 2 : 1;
		cond = idx ? (first & 0xe) |
			     ((ai->it_mask >> (4 - idx)) & 1) : first;
		if (idx + 1 == count) {
			ai->it_cond = 0;
			ai->it_mask = 0;
		} else {
			ai->it_cond += 0x10;
		}
	}
	if (cond != 0xf && !ai_cond(ai, cond)) {
		/* a conditional-fail still consumes 32-bit forms */
		ai->r[15] = nextpc | 1u;
		return;
	}

	/* ---- 32-bit Thumb-2 ---- */
	if ((hw & 0xE000) == 0xE000 && (hw & 0x1800) != 0x0000) {
		uint16_t hw2 = ai_ldh(ai, pc0 + 2);
		if (!ai->running)
			return;
		if (g_ring_i > 0) {
			g_ring_w[(g_ring_i + AI_RING - 1) % AI_RING] |=
				((uint32_t)hw2 << 16);
		}
		uint32_t w = ((uint32_t)hw << 16) | hw2;
		uint32_t rn = (w >> 16) & 0xf;
		uint32_t rd = (w >> 8) & 0xf;
		uint32_t rm = w & 0xf;
		/* Memory barriers and CLREX have no ordering work to do in
		 * this single-threaded interpreter, but must not enter the
		 * wide conditional-branch decoder below. */
		if (hw == 0xF3BF &&
		    ((hw2 & 0xFFF0) == 0x8F20 ||
		     (hw2 & 0xFFF0) == 0x8F40 ||
		     (hw2 & 0xFFF0) == 0x8F50 ||
		     (hw2 & 0xFFF0) == 0x8F60)) {
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* the branch family: hw2 bits 15..14 = 11 (BL/BLX) or
		 * 10 (B.W T3/T4); the DP/load-store use 00/01 */
		if ((hw & 0xF800) == 0xF000 &&
		    (hw2 & 0xC000) == 0xC000) {
			/* BL (bit 12 = 1, the Thumb target) / BLX (bit
			 * 12 = 0, the ARM target) */
			int32_t off = ((w >> 26) & 1) << 24;
			off |= ((~((hw2 >> 13) & 1) ^ ((w >> 26) & 1)) & 1)
				       << 23;
			off |= ((~((hw2 >> 11) & 1) ^ ((w >> 26) & 1)) & 1)
				       << 22;
			off |= (hw & 0x3ff) << 12;
			off |= (hw2 & 0x7ff) << 1;
			if (off & 0x1000000)
				off -= 0x2000000;
			ai->r[14] = nextpc | 1u;
			uint32_t base = pc0 + 4;
			if (!(hw2 & 0x1000))
				base &= ~3u; /* BLX immediate uses Align(PC, 4) */
			ai->r[15] = (base + off) | ((hw2 & 0x1000) ? 1u : 0u);
			return;
		}
		if ((hw & 0xF800) == 0xF000 &&
		    (hw2 & 0xC000) == 0x8000) {
			if (hw2 & 0x1000) {
				/* B.W (T4) */
				int32_t off = ((w >> 26) & 1) << 24;
				off |= ((~((hw2 >> 13) & 1) ^
					 ((w >> 26) & 1)) & 1)
					       << 23;
				off |= ((~((hw2 >> 11) & 1) ^
					 ((w >> 26) & 1)) & 1)
					       << 22;
				off |= (hw & 0x3ff) << 12;
				off |= (hw2 & 0x7ff) << 1;
				if (off & 0x1000000)
					off -= 0x2000000;
				ai->r[15] = (pc0 + 4 + off) | 1u;
				return;
			}
			/* B<cc>.W (T3); AL/NV encodings belong to other
			 * system instructions, not this branch form. */
			uint32_t c = (hw >> 6) & 0xf;
			if (c >= 0xe) {
				ai_thumb_undef(ai, pc0, hw, hw2);
				return;
			}
			int32_t off = ((w >> 26) & 1) << 20;
			/* T3 uses J1/J2 directly; the NOT(J^S) transform
			 * belongs to the T4/BL encodings above. */
			off |= ((hw2 >> 13) & 1) << 19;
			off |= ((hw2 >> 11) & 1) << 18;
			off |= (hw & 0x3f) << 12;
			off |= (hw2 & 0x7ff) << 1;
			if (off & 0x100000)
				off -= 0x200000;
			if (ai_cond(ai, c)) {
				ai->r[15] = (pc0 + 4 + off) | 1u;
				return;
			}
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* VLD1/VST1.64, one or two consecutive D registers, no
		 * writeback. This is the block-copy form used by libc++. */
		if ((hw & 0xFF80) == 0xF900 && (hw2 & 0xf) == 0xf) {
			uint32_t L = (hw >> 5) & 1;
			uint32_t vd = ((hw >> 2) & 0x10) | ((hw2 >> 12) & 0xf);
			uint32_t type = (hw2 >> 8) & 0xf;
			uint32_t count = type == 7 ? 1 : type == 0xa ? 2 : 0;
			if (!count) {
				ai_thumb_undef(ai, pc0, hw, hw2);
				return;
			}
			uint32_t addr = ai->r[rn];
			for (uint32_t k = 0; k < count; k++) {
				uint8_t *p = ai_mem(ai, addr, 8);
				if (!p) {
					ai->running = 0;
					return;
				}
				if (L)
					memcpy(ai_dreg(ai, vd + k), p, 8);
				else
					memcpy(p, ai_dreg(ai, vd + k), 8);
				addr += 8;
			}
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* LDM / STM (T2): bit 6 = 0 (the dual forms have 1) */
		if ((hw & 0xFE40) == 0xE800) {
			uint32_t P = (hw >> 8) & 1, U = (hw >> 7) & 1;
			uint32_t Wb = (hw >> 5) & 1, L = (hw >> 4) & 1;
			uint32_t list = hw2;
			int cnt = __builtin_popcount(list);
			uint32_t addr = ai->r[rn];
			uint32_t wb = addr;
			if (P && !U) { /* DB */
				addr -= cnt * 4;
				wb = addr;
			}
			for (int i = 0; i < 16; i++) {
				if (!(list & (1u << i)))
					continue;
				if (L) {
					uint32_t v = ai_ld(ai, addr);
					ai->r[i] = v; /* pc keeps bit 0 */
				} else {
					ai_st(ai, addr, i == 15 ? pc0 + 4
								: ai->r[i]);
				}
				addr += 4;
			}
			if (Wb && rn != 15)
				ai->r[rn] = (!P && U) ? wb + cnt * 4 : wb;
			if (!(list & 0x8000))
				ai->r[15] = nextpc | 1u;
			return;
		}
		/* LDREX / STREX word. Calls are single-threaded, so the
		 * exclusive monitor always succeeds; keep the shared-memory
		 * read/modify/write sequence and return a zero STREX status. */
		if ((hw & 0xFFF0) == 0xE850 && (hw2 & 0x0F00) == 0x0F00) {
			uint32_t rt = (hw2 >> 12) & 0xf;
			uint32_t addr = ai->r[rn] + (hw2 & 0xff) * 4;
			ai->r[rt] = ai_ld(ai, addr);
			ai->r[15] = nextpc | 1u;
			return;
		}
		if ((hw & 0xFFF0) == 0xE840 && !(hw2 & 0x00F0)) {
			uint32_t rt = (hw2 >> 12) & 0xf;
			uint32_t status = (hw2 >> 8) & 0xf;
			uint32_t addr = ai->r[rn] + (hw2 & 0xff) * 4;
			ai_st(ai, addr, ai->r[rt]);
			ai->r[status] = 0;
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* LDRD / STRD (T1) */
		if ((hw & 0xFE40) == 0xE840) {
			uint32_t P = (hw >> 8) & 1, U = (hw >> 7) & 1;
			uint32_t Wb = (hw >> 5) & 1, L = (hw >> 4) & 1;
			uint32_t rt = (hw2 >> 12) & 0xf;
			uint32_t rt2 = (hw2 >> 8) & 0xf;
			int32_t imm = ((hw2 >> 0) & 0xff);
			if (imm & 0x80)
				imm -= 0x100;
			imm *= 4;
			uint32_t addr = ai->r[rn] + (P ? (U ? imm : -imm)
						       : 0);
			if (L) {
				ai->r[rt] = ai_ld(ai, addr);
				ai->r[rt2] = ai_ld(ai, addr + 4);
			} else {
				ai_st(ai, addr, ai->r[rt]);
				ai_st(ai, addr + 4, ai->r[rt2]);
			}
			if (Wb)
				ai->r[rn] = ai->r[rn] + (U ? imm : -imm);
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* Load/store single: immediate T3/T4 and register T2.
		 * Bits 6..5 select byte/halfword/word, bit 4 is L, and
		 * bit 8 selects the signed-load forms. */
		if ((hw & 0xFE00) == 0xF800 && ((hw >> 5) & 3) != 3) {
			uint32_t rt = (hw2 >> 12) & 0xf;
			uint32_t size = 1u << ((hw >> 5) & 3);
			uint32_t L = (hw >> 4) & 1;
			uint32_t sgn = L && ((hw >> 8) & 1);
			uint32_t P, U, Wb, off;
			if (hw & 0x80) { /* immediate T3: imm12 */
				P = 1;
				U = 1;
				Wb = 0;
				off = hw2 & 0xfff;
			} else if (!(hw2 & 0x0fc0)) { /* register T2 */
				P = 1;
				U = 1;
				Wb = 0;
				off = ai->r[rm] << ((hw2 >> 4) & 3);
			} else { /* immediate T4: pre/post-indexed imm8 */
				P = (hw2 >> 10) & 1;
				U = (hw2 >> 9) & 1;
				Wb = (hw2 >> 8) & 1;
				off = hw2 & 0xff;
			}
			uint32_t rnv = rn == 15 ? ((pc0 + 4) & ~3u) : ai->r[rn];
			uint32_t addr = P ? rnv + (U ? off : -off) : rnv;
			if (L) {
				uint32_t v;
				if (size == 4)
					v = ai_ld(ai, addr);
				else if (size == 1) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) {
						ai->running = 0;
						return;
					}
					v = sgn ? (uint32_t)(int32_t)(int8_t)*q : *q;
				} else {
					uint16_t h = ai_ldh(ai, addr);
					if (!ai->running)
						return;
					v = sgn ? (uint32_t)(int32_t)(int16_t)h : h;
				}
				ai->r[rt] = v; /* a PC load keeps its target state */
			} else {
				uint32_t v = ai->r[rt];
				if (size == 4)
					ai_st(ai, addr, v);
				else if (size == 1) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) {
						ai->running = 0;
						return;
					}
					*q = v & 0xff;
				} else {
					uint8_t *q = ai_mem(ai, addr, 2);
					if (!q) {
						ai->running = 0;
						return;
					}
					q[0] = v & 0xff;
					q[1] = (v >> 8) & 0xff;
				}
			}
			if (Wb && rn != 15)
				ai->r[rn] = rnv + (U ? off : -off);
			if (!(L && rt == 15))
				ai->r[15] = nextpc | 1u;
			return;
		}
		/* VFP status transfer and the single-precision core/memory
		 * moves used by the media formatting paths. */
		if (hw == 0xEEF1 && hw2 == 0xFA10) { /* VMRS APSR, FPSCR */
			ai->cpsr = (ai->cpsr & 0x0fffffffu) |
				   (ai->fpscr & 0xf0000000u);
			ai->r[15] = nextpc | 1u;
			return;
		}
		if ((hw & 0xFFE0) == 0xEE00 && (hw2 & 0x007F) == 0x0010) {
			uint32_t s = ((hw & 0xf) << 1) | ((hw2 >> 7) & 1);
			uint32_t rt = (hw2 >> 12) & 0xf;
			if ((hw >> 4) & 1)
				ai->r[rt] = ai_sget(ai, s);
			else
				ai_sset(ai, s, ai->r[rt]);
			ai->r[15] = nextpc | 1u;
			return;
		}
		if ((hw & 0xFF20) == 0xED00) { /* VLDR/VSTR single */
			uint32_t s = ((hw2 >> 11) & 0x1e) | ((hw >> 6) & 1);
			uint32_t off = (hw2 & 0xff) * 4;
			uint32_t addr = ai->r[rn] + (((hw >> 7) & 1) ? off : -off);
			if ((hw >> 4) & 1)
				ai_sset(ai, s, ai_ld(ai, addr));
			else
				ai_st(ai, addr, ai_sget(ai, s));
			ai->r[15] = nextpc | 1u;
			return;
		}
		if ((hw & 0xFF08) == 0xEE08) { /* VCVT integer <-> float */
			uint32_t vd = ((hw2 >> 11) & 0x1e) | ((hw >> 6) & 1);
			uint32_t vm = ((hw2 & 0xf) << 1) | ((hw2 >> 5) & 1);
			if (hw & 0x4) {
				float f = ai_sfloat(ai, vm);
				uint32_t v = (hw & 1) ? (uint32_t)(int32_t)f :
						       (uint32_t)f;
				ai_sset(ai, vd, v);
			} else {
				float f = (hw2 & 0x40) ?
					(float)(int32_t)ai_sget(ai, vm) :
					(float)ai_sget(ai, vm);
				ai_sset_float(ai, vd, f);
			}
			ai->r[15] = nextpc | 1u;
			return;
		}
		if (((hw & 0xFFF0) == 0xEE20 || (hw & 0xFFF0) == 0xEE80) &&
		    !(hw2 & 0x00F0)) { /* VMUL/VDIV f32 */
			uint32_t vd = ((hw2 >> 11) & 0x1e) | ((hw >> 6) & 1);
			uint32_t vn = (hw & 0xf) << 1;
			uint32_t vm = ((hw2 & 0xf) << 1) | ((hw2 >> 5) & 1);
			float a = ai_sfloat(ai, vn), b = ai_sfloat(ai, vm);
			ai_sset_float(ai, vd, (hw & 0xFFF0) == 0xEE20 ? a * b : a / b);
			ai->r[15] = nextpc | 1u;
			return;
		}
		if ((hw & 0xFFF0) == 0xEEB0 && (hw2 & 0x00F0) == 0x00C0) {
			uint32_t vd = ((hw2 >> 11) & 0x1e) | ((hw >> 6) & 1);
			uint32_t vm = ((hw2 & 0xf) << 1) | ((hw2 >> 5) & 1);
			float a = ai_sfloat(ai, vd), b = ai_sfloat(ai, vm);
			uint32_t flags;
			if (a != a || b != b)
				flags = (1u << 29) | (1u << 28); /* unordered */
			else
				flags = (a < b ? 1u << 31 : 0) |
					(a == b ? 1u << 30 : 0) |
					(a >= b ? 1u << 29 : 0);
			ai->fpscr = flags;
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* VMOV immediate zero to a D or Q register. */
		if ((hw & 0xFFBF) == 0xEF80 && (hw2 & 0x0FBF) == 0x0010) {
			uint32_t vd = ((hw >> 2) & 0x10) | ((hw2 >> 12) & 0xf);
			uint32_t q = (hw2 >> 6) & 1;
			ai->d[vd & 31] = 0;
			if (q)
				ai->d[(vd + 1) & 31] = 0;
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* CLZ (T1): count leading zero bits, with a defined zero input. */
		if ((hw & 0xFFF0) == 0xFAB0 && (hw2 & 0xF0F0) == 0xF080) {
			uint32_t v = ai->r[rm];
			ai->r[rd] = v ? (uint32_t)__builtin_clz(v) : 32;
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* MUL.W: low 32 bits of Rn * Rm. */
		if ((hw & 0xFFF0) == 0xFB00 && (hw2 & 0xF0F0) == 0xF000) {
			ai->r[rd] = ai->r[rn] * ai->r[rm];
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* data processing (shifted register, T2): 0xea00-0xebff */
		if ((hw & 0xFE00) == 0xEA00) {
			uint32_t op = (hw >> 5) & 0xf;
			uint32_t S = (hw >> 4) & 1;
			int carry = (int)((ai->cpsr >> 29) & 1);
			uint32_t imm3 = (hw2 >> 12) & 7;
			uint32_t imm2 = (hw2 >> 6) & 3;
			uint32_t sh_t = (hw2 >> 4) & 3;
			uint32_t b = ai_shf(ai, ai->r[rm], sh_t,
					    (imm3 << 2) | imm2, &carry);
			uint32_t a = rn == 15 ? pc0 + 4 : ai->r[rn];
			uint32_t res = 0;
			switch (op) {
			case 0: res = a & b; break;      /* AND */
			case 1: res = a & ~b; break;     /* BIC */
			case 2: res = a | b; break;      /* ORR */
			case 3: res = a | ~b; break;     /* ORN */
			case 4: res = a ^ b; break;      /* EOR */
			case 8: /* ADD / CMN */
				res = a + b;
				if (rd == 15 || S)
					ai_set_add_flags(ai, a, b, res);
				break;
			case 9: /* ADC */
				res = a + b + (uint32_t)carry;
				if (S)
					ai_set_add_flags(ai, a, b, res);
				break;
			case 11: /* SBC */
				res = a - b - (1 - (uint32_t)carry);
				if (S)
					ai_set_sub_flags(ai, a, b, res);
				break;
			case 13: /* SUB / CMP */
				res = a - b;
				if (rd == 15 || S)
					ai_set_sub_flags(ai, a, b, res);
				break;
			case 14: /* RSB */
				res = b - a;
				if (S)
					ai_set_sub_flags(ai, b, a, res);
				break;
			default:
				ai_thumb_undef(ai, pc0, hw, hw2);
				return;
			}
			if (S)
				ai_setnz(ai, res);
			ai->r[rd] = res;
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* MOVW / MOVT (T2): hw1 = 11110 i 0 11 00 Rd */
		if ((hw & 0xFBF0) == 0xF240 || (hw & 0xFBF0) == 0xF2C0) {
			uint32_t rdt = (hw2 >> 8) & 0xf;
			uint32_t imm16 = ((hw & 0xf) << 12) |
					 (((hw >> 10) & 1) << 11) |
					 (((hw2 >> 12) & 7) << 8) |
					 (hw2 & 0xff);
			if ((hw & 0xFBF0) == 0xF240)
				ai->r[rdt] = imm16;
			else
				ai->r[rdt] = (imm16 << 16) |
					     (ai->r[rdt] & 0xffff);
			ai->r[15] = nextpc | 1u;
			return;
		}
		/* data processing (modified immediate, T2): hw1 =
		 * 11110xxx with hw2 bits 15..14 < 10 (the branches are
		 * handled above) */
		if ((hw & 0xF800) == 0xF000) {
			int carry = (int)((ai->cpsr >> 29) & 1);
			/* the imm12: i:imm3:imm8 rotate-expansion */
			uint32_t i = (hw >> 10) & 1;
			uint32_t imm3 = (hw2 >> 12) & 7;
			uint32_t imm8 = hw2 & 0xff;
			uint32_t imm12 = (i << 11) | (imm3 << 8) | imm8;
			uint32_t b;
			if ((imm12 >> 10) == 0) {
				uint32_t t = (imm12 >> 8) & 3;
				switch (t) {
				case 0: b = imm8; break;
				case 1: b = (imm8 << 16) | imm8; break;
				case 2: b = (imm8 << 24) | (imm8 << 8); break;
				default:
					b = (imm8 << 24) | (imm8 << 16) |
					    (imm8 << 8) | imm8;
					break;
				}
			} else {
				uint32_t rot = (imm12 >> 7) & 0x1f;
				uint32_t v = (imm12 & 0x7f) | 0x80;
				b = (v >> (rot & 31)) |
				    (v << ((32 - rot) & 31));
				if (rot)
					b = (v >> rot) | (v << ((32 - rot) & 31));
			}
			uint32_t op = ((hw >> 5) & 0xf);
			uint32_t S = (hw >> 4) & 1;
			/* ORR with Rn=1111 is MOV.W: there is no PC operand. */
			uint32_t a = rn == 15 ? (op == 2 ? 0 : pc0 + 4) : ai->r[rn];
			uint32_t res = 0;
			switch (op) {
			case 0:                          /* AND / TST */
				res = a & b;
				if (rd == 15) {
					ai_setnz(ai, res);
					ai->r[15] = nextpc | 1u;
					return;
				}
				break;
			case 1: res = a & ~b; break;     /* BIC */
			case 2: res = a | b; break;      /* ORR */
			case 3: res = a | ~b; break;     /* ORN */
			case 4:                          /* EOR / TEQ */
				res = a ^ b;
				if (rd == 15) {
					ai_setnz(ai, res);
					ai->r[15] = nextpc | 1u;
					return;
				}
				break;
			case 8:                          /* ADD / CMN */
				res = a + b;
				if (rd == 15 || S)
					ai_set_add_flags(ai, a, b, res);
				if (rd == 15) {
					ai->r[15] = nextpc | 1u;
					return;
				}
				break;
			case 9: /* ADC */
				res = a + b + (uint32_t)carry;
				if (S)
					ai_set_add_flags(ai, a, b, res);
				break;
			case 11: /* SBC */
				res = a - b - (1 - (uint32_t)carry);
				if (S)
					ai_set_sub_flags(ai, a, b, res);
				break;
			case 13:                         /* SUB / CMP */
				res = a - b;
				if (rd == 15 || S)
					ai_set_sub_flags(ai, a, b, res);
				if (rd == 15) {
					ai->r[15] = nextpc | 1u;
					return;
				}
				break;
			case 14: /* RSB */
				res = b - a;
				if (S)
					ai_set_sub_flags(ai, b, a, res);
				break;
			case 15: res = ~b; break;        /* MVN */
			default:
				ai_thumb_undef(ai, pc0, hw, hw2);
				return;
			}
			if (S)
				ai_setnz(ai, res);
			ai->r[rd] = res;
			ai->r[15] = nextpc | 1u;
			return;
		}
		ai_thumb_undef(ai, pc0, hw, hw2);
		return;
	}

	/* ---- 16-bit ---- */
	switch (hw >> 12) {
	case 0x0: case 0x1: { /* shifts and add/sub */
		if ((hw & 0x1800) != 0x1800) { /* LSL/LSR/ASR imm */
			uint32_t op = (hw >> 11) & 3;
			uint32_t rd = hw & 7, rm = (hw >> 3) & 7;
			uint32_t imm = (hw >> 6) & 0x1f;
			int carry = (int)((ai->cpsr >> 29) & 1);
			uint32_t res = ai_shf(ai, ai->r[rm], op,
					      imm ? imm : (op == 0 ? 0 : 32),
					      &carry);
			if (!in_it)
				ai_setnzcv(ai, res, carry, 0);
			ai->r[rd] = res;
		} else { /* ADD/SUB reg or imm3 */
			uint32_t sub = (hw >> 9) & 1;
			uint32_t immf = (hw >> 10) & 1;
			uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
			uint32_t b = immf ? ((hw >> 6) & 7) : ai->r[(hw >> 6) & 7];
			uint32_t a = ai->r[rn];
			uint32_t res = sub ? a - b : a + b;
			if (!in_it) {
				ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(1u << 29)) |
					   ((sub ? a >= b : (a + b) < a) ? 1u : 0u)
						   << 29;
			}
			ai->r[rd] = res;
		}
		break;
	}
	case 0x2: case 0x3: { /* MOV/CMP/add/sub imm8 */
		uint32_t op = (hw >> 11) & 3;
		uint32_t rd = (hw >> 8) & 7;
		uint32_t b = hw & 0xff;
		if (op == 0) { /* MOVS */
			ai->r[rd] = b;
			if (!in_it)
				ai_setnz(ai, b);
		} else if (op == 1) { /* CMP */
			uint32_t a = ai->r[rd];
			uint32_t res = a - b;
			ai_set_sub_flags(ai, a, b, res);
		} else if (op == 2) { /* ADDS */
			uint32_t a = ai->r[rd];
			uint32_t res = a + b;
			if (!in_it)
				ai_set_add_flags(ai, a, b, res);
			ai->r[rd] = res;
		} else if (op == 3) { /* SUBS */
			uint32_t a = ai->r[rd];
			uint32_t res = a - b;
			if (!in_it)
				ai_set_sub_flags(ai, a, b, res);
			ai->r[rd] = res;
		}
		break;
	}
	case 0x4: { /* DP reg / special / bx / literal */
		/* DP reg is 0100 00xx only. The old mask tested just bit 15,
		 * which also claimed the high-register ADD/CMP/MOV space
		 * (0100 01xx) and LDR literal (0100 1xxx) -- those got
		 * decoded as low-register DP ops with the wrong operands. */
		if ((hw & 0xFC00) == 0x4000) { /* 0100 00xx: DP reg */
			uint32_t op = (hw >> 6) & 0xf;
			uint32_t rd = hw & 7, rm = (hw >> 3) & 7;
			int carry = (int)((ai->cpsr >> 29) & 1);
			uint32_t a = ai->r[rd], b = ai->r[rm];
			uint32_t res = 0;
			switch (op) {
			case 0: res = a & b; break;
			case 1: res = a ^ b; break;
			case 2: res = ai_shf(ai, a, 0, b, &carry); break;
			case 3: res = b ? ai_shf(ai, a, 1, b, &carry) : a; break;
			case 4: res = b ? ai_shf(ai, a, 2, b, &carry) : a; break;
			case 5: res = a + b + carry; break;
			case 6: res = a - b - (1 - carry); break;
			case 7: res = b ? ai_shf(ai, a, 3, b, &carry) : a; break;
			case 8: ai_setnz(ai, a & b); break;
			case 9: res = b - a; break;
			case 10: { /* CMP */
				uint32_t r = a - b;
				ai_setnz(ai, r);
				ai->cpsr = (ai->cpsr & ~(1u << 29)) |
					   (a >= b ? 1u : 0u) << 29;
				break;
			}
			case 11: { /* CMN */
				uint32_t r = a + b;
				ai_setnz(ai, r);
				ai->cpsr = (ai->cpsr & ~(1u << 29)) |
					   (r < a ? 1u : 0u) << 29;
				break;
			}
			case 12: res = a | b; break;
			case 13: res = a * b; break;
			case 14: res = a & ~b; break;
			case 15: res = ~b; break;
			}
			if (op != 8 && op != 10 && op != 11) {
				if (!in_it && (op <= 7 || op >= 12))
					ai_setnz(ai, res);
				ai->r[rd] = res;
			}
			break;
		}
		if ((hw & 0xFF00) == 0x4700) { /* BX/BLX reg */
			uint32_t target = ai->r[(hw >> 3) & 0xf];
			if (hw & 0x80)
				ai->r[14] = nextpc | 1u; /* BLX: return in Thumb */
			ai->r[15] = target; /* bit 0 = the state */
			return;
		}
		/* LDR literal lives at 0100 1xxx (0x4800..0x4fff). The old
		 * mask tested 0100 01xx -- the high-register ADD/CMP/MOV
		 * space -- so `add r0, pc` was decoded as an LDR and the
		 * actual LDR literal fell through unhandled. */
		if ((hw & 0xF800) == 0x4800) {
			/* ldr literal */
			uint32_t rd = (hw >> 8) & 7;
			uint32_t off = (hw & 0xff) * 4;
			uint32_t la = (pc0 + 4 + off) & ~3u;
			uint32_t lv = ai_ld(ai, la);
			ai->r[rd] = lv;
			break;
		}
		if ((hw & 0xFC00) == 0x4400) { /* ADD/CMP/MOV hi */
			uint32_t op = (hw >> 8) & 3;
			uint32_t rd = (hw & 7) | ((hw >> 4) & 8);
			uint32_t rm = ((hw >> 3) & 0xf);
			/* ADD hi with rm == pc reads current+4 with NO
			 * alignment (only ADR aligns down): masking here
			 * shifted GOT addresses by 2 and made them
			 * unaligned, which read garbage pointers. */
			uint32_t rmv = (rm == 15) ? (pc0 + 4) : ai->r[rm];
			if (op == 0)
				ai->r[rd] = ai->r[rd] + rmv;
			else if (op == 1) { /* CMP */
				uint32_t a = ai->r[rd], b = ai->r[rm];
				uint32_t res = a - b;
				ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(1u << 29)) |
					   (a >= b ? 1u : 0u) << 29;
			} else if (op == 2)
				ai->r[rd] = rmv;
			break;
		}
		if ((hw & 0xF800) == 0xB000) { /* SXTH/SXTB/UXTH/UXTB */
			uint32_t rd = hw & 7, rm = (hw >> 3) & 7;
			uint32_t op = (hw >> 6) & 3;
			uint32_t v = ai->r[rm] & 0xffff;
			switch (op) {
			case 0: ai->r[rd] = (uint32_t)(int32_t)(int16_t)v; break;
			case 1: ai->r[rd] = (uint32_t)(int32_t)(int8_t)v; break;
			case 2: ai->r[rd] = v; break;
			case 3: ai->r[rd] = v & 0xff; break;
			}
			break;
		}
		if ((hw & 0xFE00) == 0x5600) {
			/* LDRSB/LDRSH reg */
			uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
			uint32_t rm = (hw >> 6) & 7;
			uint32_t addr = ai->r[rn] + ai->r[rm];
			uint8_t *q = ai_mem(ai, addr, 2);
			if (!q) {
				ai->running = 0;
				return;
			}
			ai->r[rd] = ((hw & 0x0200) && (hw & 0x0400))
					    ? (uint32_t)(int32_t)(int16_t)
						      (q[0] | (q[1] << 8))
				    : (uint32_t)(int32_t)(int8_t)q[0];
			break;
		}
		if ((hw & 0xF000) == 0x5000) { /* load/store reg-offset */
			uint32_t op = (hw >> 9) & 7;
			uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
			uint32_t rm = (hw >> 6) & 7;
			uint32_t addr = ai->r[rn] + ai->r[rm];
			uint8_t *q;
			switch (op) {
			case 0: ai_st(ai, addr, ai->r[rd]); break;
			case 1: { /* STRH */
				q = ai_mem(ai, addr, 2);
				if (!q) { ai->running = 0; return; }
				q[0] = ai->r[rd] & 0xff;
				q[1] = (ai->r[rd] >> 8) & 0xff;
				break;
			}
			case 2: { /* STRB */
				q = ai_mem(ai, addr, 1);
				if (!q) { ai->running = 0; return; }
				*q = ai->r[rd] & 0xff;
				break;
			}
			case 3: { /* LDRSB */
				q = ai_mem(ai, addr, 1);
				if (!q) { ai->running = 0; return; }
				ai->r[rd] = (uint32_t)(int32_t)(int8_t)*q;
				break;
			}
			case 4: ai->r[rd] = ai_ld(ai, addr); break;
			case 5: { /* LDRH */
				uint16_t h = ai_ldh(ai, addr);
				if (!ai->running) return;
				ai->r[rd] = h;
				break;
			}
			case 6: { /* LDRB */
				q = ai_mem(ai, addr, 1);
				if (!q) { ai->running = 0; return; }
				ai->r[rd] = *q;
				break;
			}
			case 7: { /* LDRSH */
				uint16_t h = ai_ldh(ai, addr);
				if (!ai->running) return;
				ai->r[rd] = (uint32_t)(int32_t)(int16_t)h;
				break;
			}
			}
			break;
		}
		ai_thumb_undef(ai, pc0, hw, 0);
		return;
	}
	case 0x5: { /* load/store register-offset (the op = bits 11..9) */
		uint32_t op = (hw >> 9) & 7;
		uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
		uint32_t rm = (hw >> 6) & 7;
		uint32_t addr = ai->r[rn] + ai->r[rm];
		uint8_t *q;
		switch (op) {
		case 0: ai_st(ai, addr, ai->r[rd]); break;
		case 1: { /* STRH */
			q = ai_mem(ai, addr, 2);
			if (!q) { ai->running = 0; return; }
			q[0] = ai->r[rd] & 0xff;
			q[1] = (ai->r[rd] >> 8) & 0xff;
			break;
		}
		case 2: { /* STRB */
			q = ai_mem(ai, addr, 1);
			if (!q) { ai->running = 0; return; }
			*q = ai->r[rd] & 0xff;
			break;
		}
		case 3: { /* LDRSB */
			q = ai_mem(ai, addr, 1);
			if (!q) { ai->running = 0; return; }
			ai->r[rd] = (uint32_t)(int32_t)(int8_t)*q;
			break;
		}
		case 4: ai->r[rd] = ai_ld(ai, addr); break;
		case 5: { /* LDRH */
			uint16_t h = ai_ldh(ai, addr);
			if (!ai->running) return;
			ai->r[rd] = h;
			break;
		}
		case 6: { /* LDRB */
			q = ai_mem(ai, addr, 1);
			if (!q) { ai->running = 0; return; }
			ai->r[rd] = *q;
			break;
		}
		case 7: { /* LDRSH */
			uint16_t h = ai_ldh(ai, addr);
			if (!ai->running) return;
			ai->r[rd] = (uint32_t)(int32_t)(int16_t)h;
			break;
		}
		}
		break;
	}
	case 0x6: case 0x7: { /* STR/LDR imm (word/byte) */
		uint32_t L = (hw >> 11) & 1;
		uint32_t B = (hw >> 12) & 1;
		uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
		uint32_t imm = ((hw >> 6) & 0x1f) * (B ? 1 : 4);
		uint32_t addr = ai->r[rn] + imm;
		if (B) {
			uint8_t *q = ai_mem(ai, addr, 1);
			if (!q) { ai->running = 0; return; }
			if (L)
				ai->r[rd] = *q;
			else
				*q = ai->r[rd] & 0xff;
		} else {
			if (L)
				ai->r[rd] = ai_ld(ai, addr);
			else
				ai_st(ai, addr, ai->r[rd]);
		}
		break;
	}
	case 0x8: { /* STRH/LDRH imm */
		uint32_t L = (hw >> 11) & 1;
		uint32_t rd = hw & 7, rn = (hw >> 3) & 7;
		uint32_t imm = ((hw >> 6) & 0x1f) * 2;
		uint32_t addr = ai->r[rn] + imm;
		uint8_t *q = ai_mem(ai, addr, 2);
		if (!q) { ai->running = 0; return; }
		if (L)
			ai->r[rd] = q[0] | (q[1] << 8);
		else {
			q[0] = ai->r[rd] & 0xff;
			q[1] = (ai->r[rd] >> 8) & 0xff;
		}
		break;
	}
	case 0x9: { /* STR/LDR sp-relative */
		uint32_t L = (hw >> 11) & 1;
		uint32_t rd = (hw >> 8) & 7;
		uint32_t off = (hw & 0xff) * 4;
		uint32_t addr = ai->r[13] + off;
		if (L)
			ai->r[rd] = ai_ld(ai, addr);
		else
			ai_st(ai, addr, ai->r[rd]);
		break;
	}
	case 0xa: { /* ADR / ADD Rd, sp, imm */
		uint32_t rd = (hw >> 8) & 7;
		uint32_t off = (hw & 0xff) * 4;
		ai->r[rd] = ((hw & 0x800) ? ai->r[13] : ((pc0 + 4) & ~3u)) + off;
		break;
	}
	case 0xb: { /* misc: extends, add/sub sp, cbz/cbnz, push/pop, it */
		if ((hw & 0xFF00) == 0xB200) { /* SXTH/SXTB/UXTH/UXTB */
			uint32_t rd = hw & 7, rm = (hw >> 3) & 7;
			uint32_t op = (hw >> 6) & 3;
			uint32_t v = ai->r[rm] & 0xffff;
			switch (op) {
			case 0: ai->r[rd] = (uint32_t)(int32_t)(int16_t)v; break;
			case 1: ai->r[rd] = (uint32_t)(int32_t)(int8_t)v; break;
			case 2: ai->r[rd] = v; break;
			case 3: ai->r[rd] = v & 0xff; break;
			}
			break;
		}
		if ((hw & 0xFF80) == 0xB000) { /* ADD sp, imm7 */
			ai->r[13] += ((hw & 0x7f)) * 4;
			break;
		}
		if ((hw & 0xFF80) == 0xB080) { /* SUB sp, imm7 */
			ai->r[13] -= ((hw & 0x7f)) * 4;
			break;
		}
		if ((hw & 0xFD00) == 0xB100) { /* CBZ */
			uint32_t rn = hw & 7;
			uint32_t i = (hw >> 9) & 1;
			uint32_t imm = ((i << 6) | ((hw >> 3) & 0x1f)) << 1;
			if (ai->r[rn] == 0) {
				ai->r[15] = (pc0 + 4 + imm) | 1u;
				return;
			}
			break;
		}
		if ((hw & 0xFD00) == 0xB900) { /* CBNZ */
			uint32_t rn = hw & 7;
			uint32_t i = (hw >> 9) & 1;
			uint32_t imm = ((i << 6) | ((hw >> 3) & 0x1f)) << 1;
			if (ai->r[rn] != 0) {
				ai->r[15] = (pc0 + 4 + imm) | 1u;
				return;
			}
			break;
		}
		if ((hw & 0xFE00) == 0xB400) { /* PUSH */
			uint32_t list = hw & 0xff;
			if (hw & 0x100)
				list |= 1u << 14;
			int cnt = __builtin_popcount(list);
			uint32_t addr = ai->r[13] - cnt * 4;
			for (int i = 0; i < 16; i++) {
				if (!(list & (1u << i)))
					continue;
				ai_st(ai, addr, ai->r[i]);
				addr += 4;
			}
			ai->r[13] = ai->r[13] - cnt * 4;
			break;
		}
		if ((hw & 0xFE00) == 0xBC00) { /* POP */
			uint32_t list = hw & 0xff;
			if (hw & 0x100)
				list |= 1u << 15;
			int cnt = __builtin_popcount(list);
			uint32_t addr = ai->r[13];
			for (int i = 0; i < 16; i++) {
				if (!(list & (1u << i)))
					continue;
				uint32_t v = ai_ld(ai, addr);
				ai->r[i] = v; /* pc keeps bit 0 */
				addr += 4;
			}
			ai->r[13] = ai->r[13] + cnt * 4;
			if (!(list & 0x8000))
				ai->r[15] = nextpc | 1u;
			return;
		}
		if ((hw & 0xFF00) == 0xBF00) { /* IT / NOP / hints */
			if (hw == 0xBF00 || hw == 0xBF30 ||
			    hw == 0xBF20 || hw == 0xBF10) {
				break; /* nop and friends */
			}
			if (hw & 0x0F00) {
				/* ITxxx: firstcond = bits 7..4 */
				ai->it_cond = (hw >> 4) & 0xf;
				ai->it_mask = hw & 0xf;
				break;
			}
			ai_thumb_undef(ai, pc0, hw, 0);
			return;
		}
		ai_thumb_undef(ai, pc0, hw, 0);
		return;
	}
	case 0xc: { /* LDMIA/STMIA reg */
		uint32_t rn = (hw >> 8) & 7;
		uint32_t list = hw & 0xff;
		int cnt = __builtin_popcount(list);
		uint32_t addr = ai->r[rn];
		if (hw & 0x800) { /* LDMIA */
			for (int i = 0; i < 8; i++) {
				if (!(list & (1u << i)))
					continue;
				ai->r[i] = ai_ld(ai, addr);
				addr += 4;
			}
			if (!(list & (1u << rn)))
				ai->r[rn] += cnt * 4;
		} else { /* STMIA */
			for (int i = 0; i < 8; i++) {
				if (!(list & (1u << i)))
					continue;
				ai_st(ai, addr, ai->r[i]);
				addr += 4;
			}
			ai->r[rn] += cnt * 4;
		}
		break;
	}
	case 0xd: { /* B<cc> */
		if ((hw & 0x0F00) == 0x0F00) {
			ai_thumb_undef(ai, pc0, hw, 0); /* SVC */
			return;
		}
		uint32_t c = (hw >> 8) & 0xf;
		int32_t off = hw & 0xff;
		if (off & 0x80)
			off -= 0x100;
		if (ai_cond(ai, c)) {
			ai->r[15] = (pc0 + 4 + off * 2) | 1u;
			return;
		}
		break;
	}
	case 0xe: { /* B (unconditional, ±2KB) */
		if ((hw & 0x0800) == 0) {
			int32_t off = hw & 0x7ff;
			if (off & 0x400)
				off -= 0x800;
			ai->r[15] = (pc0 + 4 + off * 2) | 1u;
			return;
		}
		ai_thumb_undef(ai, pc0, hw, 0);
		return;
	}
	case 0xf: /* 32-bit handled earlier */
	default:
		ai_thumb_undef(ai, pc0, hw, 0);
		return;
	}
	ai->r[15] = nextpc | 1u;
}

static int g_trace = -1;
static long g_steps;

static int g_pctrace = -1;

static void ai_step(arm_interp_t *ai) {
	uint32_t pc = ai->r[15];
	{
		static FILE *rsf;
		static int rsf_init;
		static int rsf_on;
		static uint32_t rsf_start, rsf_stop;
		if (!rsf_init) {
			rsf_init = 1;
			const char *e = getenv("AI_REGSTREAM");
			if (e && e[0]) {
				rsf = fopen(e, "w");
				const char *st = getenv("AI_REGSTREAM_START");
				if (st) rsf_start = (uint32_t)strtoul(st, NULL, 16);
				const char *sp = getenv("AI_REGSTREAM_STOP");
				if (sp) rsf_stop = (uint32_t)strtoul(sp, NULL, 16);
				if (!rsf_start) rsf_on = 1;
			}
		}
		if (rsf) {
			if (!rsf_on && pc == rsf_start) rsf_on = 1;
			if (rsf_on) {
				fprintf(rsf, "%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
					pc, ai->r[0], ai->r[1], ai->r[2], ai->r[3],
					ai->r[4], ai->r[5], ai->r[6], ai->r[7],
					ai->r[8], ai->r[9], ai->r[10], ai->r[11],
					ai->r[12], ai->r[13], ai->r[14], ai->cpsr);
				if (rsf_stop && pc == rsf_stop) {
					fflush(rsf);
					fclose(rsf);
					rsf = NULL;
				}
			}
		}
	}
	if ((pc & ~1u) < 0x1000 && getenv("AI_LOWPC_LOG")) {
		fprintf(stderr, "arminterp: low pc=%#x lr=%#x sp=%#x\n",
			pc, ai->r[14], ai->r[13]);
		ai_ring_dump(ai);
		ai->running = 0;
		return;
	}
	if (pc >= AI_HEAP_BASE && pc < AI_HEAP_BASE + AI_HEAP_SIZE &&
	    getenv("AI_HEAPPC_LOG")) {
		fprintf(stderr, "arminterp: heap pc=%#x lr=%#x sp=%#x\n",
			pc, ai->r[14], ai->r[13]);
		ai_ring_dump(ai);
		ai->running = 0;
		return;
	}
	if (pc & 1) {
		ai->r[15] = pc & ~1u;
		ai_step_thumb(ai);
		return;
	}
	uint32_t w = ai_ld(ai, pc);
	if (!ai->running)
		return;
	{
		static FILE *wf;
		static int wf_init;
		static uint32_t seen[1 << 16];
		static uint32_t wlo, whi;
		if (!wf_init) {
			wf_init = 1;
			const char *e = getenv("AI_WORDLOG");
			if (e && e[0]) wf = fopen(e, "w");
			const char *l = getenv("AI_WORDLOG_LO");
			const char *h = getenv("AI_WORDLOG_HI");
			if (l) wlo = (uint32_t)strtoul(l, NULL, 16);
			if (h) whi = (uint32_t)strtoul(h, NULL, 16);
		}
		if (wf && (!wlo || (pc >= wlo && pc < whi))) {
			uint32_t h = (w * 2654435761u) & 0xffffu;
			while (seen[h] && seen[h] != w) h = (h + 1) & 0xffffu;
			if (!seen[h]) {
				seen[h] = w;
				fprintf(wf, "%08x\n", w);
			}
		}
	}
	if (!g_watch_init) {
		g_watch_init = 1;
		const char *e = getenv("AI_WATCH_PC");
		if (e)
			g_watch_pc = (uint32_t)strtoul(e, NULL, 16);
	}
	if (g_watch_pc && pc == g_watch_pc && g_watch_hits < 8) {
		g_watch_hits++;
		fprintf(stderr,
			"WATCH pc=%08x: r0=%08x r1=%08x r2=%08x r3=%08x "
			"r4=%08x r5=%08x r6=%08x r7=%08x r9=%08x sp=%08x\n",
			pc, ai->r[0], ai->r[1], ai->r[2], ai->r[3], ai->r[4],
			ai->r[5], ai->r[6], ai->r[7], ai->r[9], ai->r[13]);
		for (int k = 0; k < 16; k++) {
			uint32_t v = 0;
			arm_interp_read(ai, ai->r[4] + (uint32_t)k * 4, &v, 4);
			fprintf(stderr, "  [r4+%02x] = %08x\n", k * 4, v);
		}
		for (int k = 0; k < 8; k++) {
			uint32_t v = 0;
			arm_interp_read(ai, ai->r[13] + (uint32_t)k * 4, &v, 4);
			fprintf(stderr, "  [sp+%02x] = %08x\n", k * 4, v);
		}
		if (g_watch_hits == 1 && getenv("AI_WATCH_RING"))
			ai_ring_dump(ai);
	}
	if (g_pctrace < 0)
		g_pctrace = getenv("ARMINT_PCTRACE") ? 1 : 0;
	if (g_pctrace)
		fprintf(stderr, "P:%08x\n", pc);
	g_ring_pc[g_ring_i] = pc;
	g_ring_w[g_ring_i] = w;
	g_ring_i = (g_ring_i + 1) % AI_RING;
	if (g_trace < 0)
		g_trace = getenv("ARMINT_TRACE") ? 1 : 0;
	if (g_trace && g_steps++ < 200)
		fprintf(stderr, "pc=%08x w=%08x op=%02x r0=%08x r1=%08x r2=%08x sp=%08x\n",
			pc, w, (w >> 20) & 0xff, ai->r[0], ai->r[1], ai->r[2],
			ai->r[13]);
	if (!ai->running)
		return;
	uint32_t cond = (w >> 28) & 0xf;
	if (cond != 0xf && !ai_cond(ai, cond)) {
		ai->r[15] = pc + 4;
		return;
	}
	/* ARM barriers and CLREX need no ordering work in this
	 * single-threaded interpreter. In particular, DMB is not an
	 * immediate load into the PC. */
	if ((w & 0xFFFFFFF0) == 0xF57FF040 ||
	    (w & 0xFFFFFFF0) == 0xF57FF050 ||
	    (w & 0xFFFFFFF0) == 0xF57FF060 || w == 0xF57FF02F) {
		ai->r[15] = pc + 4;
		return;
	}
	uint32_t op = (w >> 20) & 0xff; /* bits 27..20 */
	uint32_t rn = (w >> 16) & 0xf, rd = (w >> 12) & 0xf;
	uint32_t rm = w & 0xf, rs = (w >> 8) & 0xf;
	uint32_t S = (w >> 20) & 1;
	int carry = (int)((ai->cpsr >> 29) & 1);
	uint32_t next = pc + 4;
	/* Unconditional SIMD shares opcode bits with scalar data processing. */
	if ((w & 0xfe000000u) == 0xf2000000u)
		goto neon_data;

	/* ---- B / BL (immediate) ------------------------------------- */
	if ((op & 0xE0) == 0xA0) {
		if (g_trace) fprintf(stderr, "   class: B/BL\n");
		uint32_t L = (op >> 4) & 1; /* the L bit is w bit 24 */
		int32_t imm = w & 0x00ffffff;
		if (imm & 0x800000)
			imm -= 0x1000000;
		if (L)
			ai->r[14] = pc + 4;
		ai->r[15] = pc + 8 + imm * 4;
		return;
	}
	/* ---- LDM / STM ----------------------------------------------- */
	if ((op & 0xE0) == 0x80) {
		if (g_trace) fprintf(stderr, "   class: LDM\n");
		uint32_t U = (w >> 23) & 1, Wb = (w >> 21) & 1;
		uint32_t L = (w >> 20) & 1;
		uint32_t list = w & 0xffff;
		uint32_t P = (w >> 24) & 1;
		uint32_t bytes = 4u * __builtin_popcount(list);
		uint32_t base = ai->r[rn];
		/* Registers transfer in ascending address order for IA/IB/DA/DB. */
		uint32_t addr = U ? base + 4 * P : base - bytes + 4 * (1 - P);
		for (int i = 0; i < 16; i++) {
			if (!(list & (1u << i)))
				continue;
			if (L)
				ai->r[i] = ai_ld(ai, addr);
			else
				ai_st(ai, addr, ai->r[i]);
			addr += 4;
		}
		if (Wb && rn != 15)
			ai->r[rn] = U ? base + bytes : base - bytes;
		/* a pc in the list (pop {.., pc}) wins over the fallthrough */
		if (!(list & 0x8000))
			ai->r[15] = next;
		return;
	}
	/* ARM LDREX/STREX word. Calls are single-threaded, so the
	 * exclusive monitor always succeeds. */
	if (op == 0x19 && (w & 0x0fff) == 0x0f9f) {
		ai->r[rd] = ai_ld(ai, ai->r[rn]);
		ai->r[15] = next;
		return;
	}
	if (op == 0x18 && (w & 0x0ff0) == 0x0f90) {
		ai_st(ai, ai->r[rn], ai->r[rm]);
		ai->r[rd] = 0;
		ai->r[15] = next;
		return;
	}
	/* SMMUL/SMMULR: signed high word, with Rd in bits 19:16 and
	 * bits 15:12 reserved. The R form rounds before the high-word take. */
	if ((w & 0x0FF0F0D0) == 0x0750F010) {
		uint32_t dst = (w >> 16) & 0xf;
		int64_t prod = (int64_t)(int32_t)ai->r[rm] *
			       (int64_t)(int32_t)ai->r[rs];
		if (w & 0x20)
			prod += 0x80000000LL;
		ai->r[dst] = (uint32_t)((uint64_t)prod >> 32);
		ai->r[15] = next;
		return;
	}
	/* REV / REV16 / REVSH / RBIT (ARMv6+ byte/halfword/bit reversal). */
	if ((w & 0x0FFF0FF0) == 0x06BF0F30 || (w & 0x0FFF0FF0) == 0x06BF0FB0 ||
	    (w & 0x0FFF0FF0) == 0x06FF0FB0 || (w & 0x0FFF0FF0) == 0x06FF0F30) {
		uint32_t v = ai->r[rm];
		if ((w & 0x0FFF0FF0) == 0x06BF0F30) { /* REV */
			ai->r[rd] = ((v & 0xffu) << 24) | ((v & 0xff00u) << 8) |
				    ((v >> 8) & 0xff00u) | ((v >> 24) & 0xffu);
		} else if ((w & 0x0FFF0FF0) == 0x06BF0FB0) { /* REV16 */
			ai->r[rd] = ((v & 0x00ff00ffu) << 8) |
				    ((v >> 8) & 0x00ff00ffu);
		} else if ((w & 0x0FFF0FF0) == 0x06FF0FB0) { /* REVSH */
			uint32_t r = ((v & 0xffu) << 8) | ((v >> 8) & 0xffu);
			ai->r[rd] = (uint32_t)(int32_t)(int16_t)r;
		} else { /* RBIT */
			uint32_t r = 0;
			for (int i = 0; i < 32; i++)
				r = (r << 1) | ((v >> i) & 1u);
			ai->r[rd] = r;
		}
		ai->r[15] = next;
		return;
	}
	/* Sign/zero extension with an optional rotated source byte/halfword. */
	if ((w & 0x0FFF00F0) == 0x06AF0070 ||
	    (w & 0x0FFF00F0) == 0x06BF0070 ||
	    (w & 0x0FFF00F0) == 0x06EF0070 ||
	    (w & 0x0FFF00F0) == 0x06FF0070) {
		uint32_t rot = ((w >> 10) & 3) * 8;
		uint32_t v = ai->r[rm];
		if (rot)
			v = (v >> rot) | (v << (32 - rot));
		switch ((w >> 20) & 0xf) {
		case 0xa: /* SXTB */
			ai->r[rd] = (uint32_t)(int32_t)(int8_t)v;
			break;
		case 0xb: /* SXTH */
			ai->r[rd] = (uint32_t)(int32_t)(int16_t)v;
			break;
		case 0xe: /* UXTB */
			ai->r[rd] = v & 0xff;
			break;
		default: /* UXTH */
			ai->r[rd] = v & 0xffff;
			break;
		}
		ai->r[15] = next;
		return;
	}
	/* Bitfield operations share the load/store major opcode space and
	 * must be recognized before the generic memory/media decoder. */
	if ((w & 0x0FE00070) == 0x07E00050 ||
	    (w & 0x0FE00070) == 0x07A00050) {
		uint32_t lsb = (w >> 7) & 0x1f;
		uint32_t width = ((w >> 16) & 0x1f) + 1;
		/* SBFX/UBFX encode width-1 in bits 20:16, source in 3:0. */
		uint32_t v = ai->r[rm] >> lsb;
		if ((w & 0x0FE00070) == 0x07A00050) {
			uint32_t sbits = 32 - width;
			ai->r[rd] = (uint32_t)(((int32_t)(v << sbits)) >> sbits);
		} else {
			uint32_t mask = width == 32 ? 0xffffffffu :
					(1u << width) - 1;
			ai->r[rd] = v & mask;
		}
		ai->r[15] = next;
		return;
	}
	if ((w & 0x0FE00070) == 0x07C00010) {
		uint32_t msb = (w >> 16) & 0x1f;
		uint32_t lsb = (w >> 7) & 0x1f;
		uint32_t width = msb - lsb + 1;
		if (msb < lsb) {
			ai_undef_op(ai, w);
			return;
		}
		uint32_t mask = width == 32 ? 0xffffffffu :
				((1u << width) - 1) << lsb;
		if (rm == 15) /* BFC */
			ai->r[rd] &= ~mask;
		else /* BFI: msb occupies bits 19..16; the source is Rm */
			ai->r[rd] = (ai->r[rd] & ~mask) |
				    ((ai->r[rm] << lsb) & mask);
		ai->r[15] = next;
		return;
	}
	/* ---- the 01 space: load/store (immediate + register offset) and
	 * the media family. The split is bit 25: 0 = immediate offset
	 * (the 010 space), 1 = register offset (the 011 space); bit 4
	 * picks the media family only inside the 011 space. ---- */
	if ((op & 0xC0) == 0x40 && (w & 0xFF000000) != 0xF4000000) {
		if (g_trace) fprintf(stderr, "   class: 011\n");
		if (!(op & 0x20)) {
			/* the 010 space: load/store immediate (word/byte);
			 * imm12 occupies bits 11..0 (its bit 4 is data) */
			uint32_t P = (w >> 24) & 1, U = (w >> 23) & 1;
			uint32_t Wb = (w >> 21) & 1, L = (w >> 20) & 1;
			uint32_t B = (w >> 22) & 1;
			uint32_t off = w & 0xfff;
			uint32_t rnv = ai->r[rn];
			if (rn == 15)
				rnv += 8;
			uint32_t addr = P ? rnv + (U ? off : -off) : rnv;
			if (L) {
				if (B) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) { ai->running = 0; return; }
					ai->r[rd] = *q;
				} else {
					ai->r[rd] = ai_ld(ai, addr);
				}
			} else {
				if (B) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) { ai->running = 0; return; }
					*q = ai->r[rd] & 0xff;
				} else {
					ai_st(ai, addr, ai->r[rd]);
				}
			}
			if ((!P || Wb) && rn != 15)
				ai->r[rn] = P ? addr
					      : rnv + (U ? off : -off);
			/* a pc load carries the target (the PLT jump) */
			if (rd != 15)
				ai->r[15] = next;
			return;
		}
		if (!(w & 0x10)) { /* the 011 space: register offset */
			uint32_t P = (w >> 24) & 1, U = (w >> 23) & 1;
			uint32_t Wb = (w >> 21) & 1, L = (w >> 20) & 1;
			uint32_t B = (w >> 22) & 1;
			uint32_t shift_t = (w >> 5) & 3, shift_n = (w >> 7) & 0x1f;
			uint32_t off = ai_shf(ai, ai->r[rm], shift_t, shift_n,
					      &carry);
			uint32_t rnv = ai->r[rn];
			if (rn == 15)
				rnv += 8;
			uint32_t addr = P ? rnv + (U ? off : -off) : rnv;
			if (L) {
				if (B) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) { ai->running = 0; return; }
					ai->r[rd] = *q;
				} else {
					ai->r[rd] = ai_ld(ai, addr);
				}
			} else {
				if (B) {
					uint8_t *q = ai_mem(ai, addr, 1);
					if (!q) { ai->running = 0; return; }
					*q = ai->r[rd] & 0xff;
				} else {
					ai_st(ai, addr, ai->r[rd]);
				}
			}
			if ((!P || Wb) && rn != 15)
				ai->r[rn] = P ? addr
					      : rnv + (U ? off : -off);
			ai->r[15] = next;
			return;
		}
		/* the media family (bit4 = 1) */
		uint32_t sub = op & 0x3f;
		if (sub == 0x3a && !(op & 0x10)) { /* SSAT */
			uint32_t sat = ((w >> 16) & 0x1f) + 1;
			uint32_t shift_t = (w >> 5) & 3, shift_n = (w >> 7) & 0x1f;
			uint32_t v = ai_shf(ai, ai->r[rm], shift_t, shift_n,
					    &carry);
			int64_t ext = (int64_t)(int32_t)v;
			int64_t lo = -((int64_t)1 << (sat - 1));
			int64_t hi = ((int64_t)1 << (sat - 1)) - 1;
			int32_t res;
			int satd = 0;
			if (ext > hi) { res = (int32_t)hi; satd = 1; }
			else if (ext < lo) { res = (int32_t)lo; satd = 1; }
			else res = (int32_t)ext;
			ai->r[rd] = (uint32_t)res;
			if (satd)
				ai->cpsr |= (1u << 27);
			ai->r[15] = next;
			return;
		}
		if (sub == 0x3a && (op & 0x10)) { /* SBFX */
			uint32_t lsb = ((w >> 6) & 0x1f) | ((w >> 7) & 0x20);
			uint32_t width = ((w >> 16) & 0x1f) + 1;
			uint32_t v = ai->r[rm] >> lsb;
			uint32_t sbits = 32 - width;
			ai->r[rd] = (uint32_t)(((int32_t)(v << sbits)) >> sbits);
			ai->r[15] = next;
			return;
		}
		if (sub == 0x3e) { /* UBFX */
			uint32_t lsb = ((w >> 6) & 0x1f) | ((w >> 7) & 0x20);
			uint32_t width = ((w >> 16) & 0x1f) + 1;
			uint32_t v = ai->r[rm] >> lsb;
			uint32_t mask = width == 32 ? 0xffffffffu
						    : ((1u << width) - 1);
			ai->r[rd] = v & mask;
			ai->r[15] = next;
			return;
		}
		if (sub == 0x3c) { /* BFC / BFI */
			uint32_t msb = rd;
			uint32_t lsb = ((w >> 6) & 0x1f) | ((w >> 7) & 0x20);
			uint32_t width = msb - lsb + 1;
			uint32_t mask = width == 32 ? 0xffffffffu
						    : ((1u << width) - 1) << lsb;
			if (rn == 0)
				ai->r[rd] &= ~mask; /* BFC */
			else
				ai->r[rd] = (ai->r[rd] & ~mask) |
					    ((ai->r[rn] << lsb) & mask);
			ai->r[15] = next;
			return;
		}
		if (sub == 0x2c || sub == 0x2d || sub == 0x2e || sub == 0x2f ||
		    sub == 0x6c || sub == 0x6d || sub == 0x6e || sub == 0x6f) {
			/* the extend family: UXTB/UXTH/UXTB16/UXTAB/UXTAH/
			 * UXTAB16 */
			uint32_t rot = ((w >> 10) & 3) * 8;
			uint32_t v = rot == 0 ? ai->r[rm]
					      : ai_shf(ai, ai->r[rm], 3, rot,
						       &carry);
			uint32_t rn2 = (w >> 16) & 0xf;
			uint32_t mask = (op & 0x01)
					    ? 0xffff
					    : (((w >> 5) & 3) == 1
						   ? 0x00ff00ff
						   : ((op & 0x02) ? 0xff
								  : 0x00ff00ff));
			v &= mask;
			if (rn2 == 0xf)
				ai->r[rd] = v;
			else
				ai->r[rd] = ai->r[rn2] + v;
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	/* ---- the multiply / halfword-transfer space (bits 27..25 = 000,
	 * register operand, bit 7 set) ----
	 * The plain DP register forms with an odd immediate shift amount
	 * also set bit 7 (it is imm5[0]), so the sub-classes are pinned by
	 * bit 4 and the opcode bits:
	 *   classic multiplies    bits 7:4 = 1001, bit 24 = 0
	 *   halfword multiplies   bit 24 = 1, bit 4 = 0,
	 *                         bits 23..20 = 0000 (SMLAxy) / 0110 (SMULxy)
	 *   extra load/store      bits 7:4 = 1SH1, SH != 0 (P may be zero)
	 * everything else falls through to the DP space below. */
	if ((op & 0xC0) == 0x00 && !(w & 0x02000000) && (w & 0x80)) {
		int halfmul = !(w & 0x10) && (op & 0x18) == 0x10 &&
			      ((op & 0x0f) == 0x0 || (op & 0x0f) == 0x6);
		int classic = (w & 0x10) && !(w & 0x60) && !(op & 0x10);
		int hword = (w & 0x10) && (w & 0x60);
		if (halfmul || classic || hword) {
			if (g_trace)
				fprintf(stderr, "   class: media-misc\n");
			if (hword) {
				/* STRH/LDRH/LDRSB/LDRSH: L = bit 20,
				 * SH = bits 6..5, immediate offset when
				 * bit 22 = 1 */
				uint32_t SH = (w >> 5) & 3;
				uint32_t P = (w >> 24) & 1;
				uint32_t U = (w >> 23) & 1, Wb = (w >> 21) & 1;
				uint32_t L = (w >> 20) & 1;
				uint32_t off = (w & 0x00400000) ?
					((w & 0xf) | ((w >> 4) & 0xf0)) :
					ai->r[rm];
				uint32_t base = rn == 15 ? pc + 8 : ai->r[rn];
				uint32_t adjusted = base + (U ? off : -off);
				uint32_t addr = P ? adjusted : base;
				uint8_t *p;
				if (!L && SH >= 2) {
					if ((rd & 1) || rd >= 14) { ai->running = 0; return; }
					if (SH == 2) { /* LDRD */
						ai->r[rd] = ai_ld(ai, addr);
						ai->r[rd + 1] = ai_ld(ai, addr + 4);
					} else { /* STRD */
						ai_st(ai, addr, ai->r[rd]);
						ai_st(ai, addr + 4, ai->r[rd + 1]);
					}
				} else if (!L) {
					p = ai_mem(ai, addr, 2);
					if (!p) { ai->running = 0; return; }
					p[0] = ai->r[rd] & 0xff;
					p[1] = (ai->r[rd] >> 8) & 0xff;
				} else if (SH == 2) {
					p = ai_mem(ai, addr, 1);
					if (!p) { ai->running = 0; return; }
					ai->r[rd] =
						(uint32_t)(int32_t)(int8_t)*p;
				} else {
					p = ai_mem(ai, addr, 2);
					if (!p) { ai->running = 0; return; }
					uint32_t v = p[0] | (p[1] << 8);
					ai->r[rd] = (SH == 3) ?
						(uint32_t)(int32_t)(int16_t)v :
						v;
				}
				if ((!P || Wb) && rn != 15)
					ai->r[rn] = adjusted;
				ai->r[15] = next;
				return;
			}
			if (halfmul) {
				/* the halfword multiplies (SMLAxy / SMULxy
				 * on this path): Rd = bits 19..16,
				 * Ra = bits 15..12, Rm = bits 11..8,
				 * Rn = bits 3..0; x = bit 5 (Rn's half),
				 * y = bit 6 (Rm's half) */
				uint32_t subf = (w >> 21) & 7;
				uint32_t xh = (w >> 5) & 1, yh = (w >> 6) & 1;
				int16_t av = (int16_t)(xh ?
					(ai->r[rm] >> 16) :
					(ai->r[rm] & 0xffff));
				int16_t bv = (int16_t)(yh ?
					(ai->r[rs] >> 16) :
					(ai->r[rs] & 0xffff));
				int32_t prod = (int32_t)av * (int32_t)bv;
				if (subf == 0) { /* SMLAxy: Rd = Ra + prod */
					int64_t sum = (int64_t)prod +
						(int64_t)(int32_t)ai->r[rd];
					ai->r[rn] = (uint32_t)sum;
					if (sum > 0x7fffffffLL ||
					    sum < -2147483648LL)
						ai->cpsr |= (1u << 27);
				} else { /* subf == 3: SMULxy: Rd = prod */
					ai->r[rn] = (uint32_t)prod;
				}
				ai->r[15] = next;
				return;
			}
			/* the classic multiplies (bits 7:4 = 1001, bit 24 = 0):
			 * Rd = bits 19..16, the MLA/MLS accumulate operand
			 * Ra = bits 15..12, Rm = bits 3..0, Rs = bits 11..8 */
			{
				uint32_t subf = (w >> 21) & 7;
				uint32_t a = ai->r[rm], b = ai->r[rs];
				if (subf == 0) { /* MUL */
					ai->r[rn] = a * b;
					if (S)
						ai_setnz(ai, ai->r[rn]);
				} else if (subf == 1) { /* MLA */
					ai->r[rn] = ai->r[rd] + a * b;
					if (S)
						ai_setnz(ai, ai->r[rn]);
				} else if (subf == 3) { /* MLS */
					ai->r[rn] = ai->r[rd] - a * b;
				} else { /* the 64-bit: RdLo = bits 15..12,
					  * RdHi = bits 19..16 */
					uint64_t res;
					if (subf & 2) { /* signed */
						res = (uint64_t)(int64_t)(int32_t)a *
						      (uint64_t)(int64_t)(int32_t)b;
					} else {
						res = (uint64_t)a *
						      (uint64_t)b;
					}
					if (subf & 1) /* accumulate */
						res += ((uint64_t)ai->r[rn] << 32) |
						       ai->r[rd];
					ai->r[rd] = (uint32_t)res;
					ai->r[rn] = (uint32_t)(res >> 32);
					if (S)
						ai_setnz(ai, (uint32_t)(res >> 32));
				}
				ai->r[15] = next;
				return;
			}
		}
	}
	/* ---- the DP space (bits 27..26 = 00) -------------------------- */
	if ((op & 0xC0) == 0x00) {
		if (g_trace) fprintf(stderr, "   class: DP\n");
		/* MOVW / MOVT (op bytes 0x30 / 0x34): the 16-bit immediate
		 * is imm4:imm12; the generic DP switch would decode these
		 * as TST/CMP and corrupt the state. */
		if (op == 0x30 || op == 0x34) {
			uint32_t imm16 = ((w >> 4) & 0xf000) | (w & 0xfff);
			uint32_t rdt = (w >> 12) & 0xf;
			if (op == 0x30)
				ai->r[rdt] = imm16;
			else
				ai->r[rdt] = (imm16 << 16) |
					     (ai->r[rdt] & 0xffff);
			ai->r[15] = next;
			return;
		}
		/* MRS / MSR: the flattened code reads and writes the
		 * flags, and so does the differential test harness. */
		if ((w & 0x0FBF0FFF) == 0x010F0000) { /* MRS */
			uint32_t R = (w >> 22) & 1;
			ai->r[rd] = R ? 0 : ai->cpsr;
			ai->r[15] = next;
			return;
		}
		if ((w & 0x0FB0FFF0) == 0x0120F000) { /* MSR (register) */
			uint32_t mask = 0;
			if (w & 0x00080000) mask |= 0xFF000000u;
			if (w & 0x00040000) mask |= 0x00FF0000u;
			if (w & 0x00020000) mask |= 0x0000FF00u;
			if (w & 0x00010000) mask |= 0x000000FFu;
			ai->cpsr = (ai->cpsr & ~mask) | (ai->r[rm] & mask);
			ai->r[15] = next;
			return;
		}
		/* BX/BLX (register): the target's bit 0 carries the
		 * Thumb state -- keep it */
		if ((w & 0x0FFFFFF0) == 0x012FFF10 ||
		    (w & 0x0FFFFFF0) == 0x012FFF30) {
			uint32_t target = ai->r[rm];
			if ((w >> 5) & 1)
				ai->r[14] = pc + 4;
			ai->r[15] = target;
			return;
		}
		/* CLZ */
		if ((w & 0x0FFF0FF0) == 0x016F0F10) {
			uint32_t v = ai->r[rm];
			ai->r[rd] = v ? (uint32_t)__builtin_clz(v) : 32;
			ai->r[15] = next;
			return;
		}
		/* SWP */
		if ((w & 0x0FB00FF0) == 0x01000090) {
			uint32_t v = ai_ld(ai, ai->r[rn]);
			ai_st(ai, ai->r[rn], ai->r[rm]);
			ai->r[rd] = v;
			ai->r[15] = next;
			return;
		}
		uint32_t opc = (op >> 1) & 0x0f; /* bits 24..21 */
		uint32_t is_imm = (w >> 25) & 1;
		uint32_t a = 0, b = 0;
		int sh_carry = carry;
		if (opc == 13 || opc == 15 || (opc >= 8 && opc <= 11 &&
					       is_imm && rn == 0)) {
			a = 0;
		} else {
			a = ai->r[rn];
		}
		uint32_t shift_t = 0, amt = 0;
		if (is_imm) {
			b = ai_ror_imm(ai, w & 0xfff, &sh_carry);
		} else {
			shift_t = (w >> 5) & 3;
			if ((w >> 4) & 1)
				amt = ai->r[rs] & 0xff;
			else
				amt = (w >> 7) & 0x1f;
			uint32_t rmv = ai->r[rm] + (rm == 15 ? 8 : 0);
			/* A register shift count of zero preserves the operand;
			 * immediate zero selects LSR/ASR #32 or RRX in ai_shf. */
			b = ((w & 0x10) && amt == 0) ? rmv :
			    ai_shf(ai, rmv, shift_t, amt, &sh_carry);
		}
		if (g_trace)
			fprintf(stderr, "   decode: opc=%u rd=%u rn=%u rm=%u rs=%u is_imm=%u shift_t=%u amt=%u a=%08x b=%08x\n",
				opc, rd, rn, rm, rs, is_imm, shift_t, amt, a, b);
		/* TST/TEQ/CMP/CMN always read Rn and never write Rd. */
		if (opc >= 8 && opc <= 11)
			a = ai->r[rn];
		if (rn == 15)
			a += 8; /* the ARM pipeline read for Rn==pc */
		uint32_t res = 0;
		int setflags = S;
		switch (opc) {
		case 0: res = a & b; if (setflags) { ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   (uint32_t)(sh_carry ? 1u : 0u) << 29; }
			ai->r[rd] = res; break;
		case 1: res = a ^ b; if (setflags) { ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   (uint32_t)(sh_carry ? 1u : 0u) << 29; }
			ai->r[rd] = res; break;
		case 2: res = a - b;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 28)) |
					   ((a >= b) ? 1u : 0u) << 29 |
					   ((((a ^ b) & (a ^ res)) &
					     0x80000000u) ? 1u : 0u) << 28; }
			ai->r[rd] = res; break;
		case 3: res = b - a;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 28)) |
					   ((b >= a) ? 1u : 0u) << 29 |
					   ((((b ^ a) & (b ^ res)) &
					     0x80000000u) ? 1u : 0u) << 28; }
			ai->r[rd] = res; break;
		case 4: res = a + b;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 28)) |
					   ((res < a) ? 1u : 0u) << 29 |
					   (((~(a ^ b) & (a ^ res)) &
					     0x80000000u) ? 1u : 0u) << 28; }
			ai->r[rd] = res; break;
		case 5: res = a + b + (uint32_t)carry;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 28)) |
					   ((res < a) ? 1u : 0u) << 29 |
					   (((~(a ^ b) & (a ^ res)) &
					     0x80000000u) ? 1u : 0u) << 28; }
			ai->r[rd] = res; break;
		case 6: { uint32_t sub = b + (uint32_t)(1 - carry);
			res = a - sub;
			if (setflags) { ai_setnz(ai, res);
				ai->cpsr = (ai->cpsr & ~(3u << 28)) |
					   ((a >= sub) ? 1u : 0u) << 29 |
					   ((((a ^ b) & (a ^ res)) &
					     0x80000000u) ? 1u : 0u) << 28; }
			ai->r[rd] = res; break; }
		case 7: { uint32_t sub = a + (uint32_t)(1 - carry);
			res = b - sub;
			ai->r[rd] = res; break; }
		case 8: res = a & b; ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(1u << 29)) |
				   (uint32_t)(sh_carry ? 1u : 0u) << 29;
			break;
		case 9: res = a ^ b; ai_setnz(ai, res); break;
		case 10: res = a - b; ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(3u << 28)) |
				   ((a >= b) ? 1u : 0u) << 29 |
				   ((((a ^ b) & (a ^ res)) & 0x80000000u)
					    ? 1u : 0u) << 28;
			break;
		case 11: res = a + b; ai_setnz(ai, res);
			ai->cpsr = (ai->cpsr & ~(3u << 28)) |
				   ((res < a) ? 1u : 0u) << 29 |
				   (((~(a ^ b) & (a ^ res)) & 0x80000000u)
					    ? 1u : 0u) << 28;
			break;
		case 12: res = a | b; if (setflags) ai_setnz(ai, res);
			ai->r[rd] = res; break;
		case 13: res = b; if (setflags) { ai_setnz(ai, res);
			if (!is_imm) {
				ai->cpsr = (ai->cpsr & ~(1u << 29)) |
					   (uint32_t)(sh_carry ? 1u : 0u) << 29;
			} }
			ai->r[rd] = res; break;
		case 14: res = a & ~b; if (setflags) ai_setnz(ai, res);
			ai->r[rd] = res; break;
		case 15: res = ~b; if (setflags) ai_setnz(ai, res);
			ai->r[rd] = res; break;
		}
		if (rd != 15 || (opc >= 8 && opc <= 11))
			ai->r[15] = next;
		return;
	}
	/* ---- the NEON / VFP space ------------------------------------- */
	/* the VFP transfers: VLDR/VSTR (single d/s reg) and the
	 * VPUSH/VPOP (VLDM/VSTM) forms the callee-save prologues use */
	if ((op & 0xE0) == 0xC0 && ((w & 0x0F00) == 0x0A00 ||
				    (w & 0x0F00) == 0x0B00)) {
		uint32_t P = (w >> 24) & 1, U = (w >> 23) & 1;
		uint32_t D = (w >> 22) & 1, Wb = (w >> 21) & 1, L = (w >> 20) & 1;
		uint32_t dbl = (w & 0x0F00) == 0x0B00;
		uint32_t vfirst = dbl ? (((D << 4) | rd) & 31)
				      : (((rd << 1) | D) & 31);
		uint32_t rnv = ai->r[rn];
		uint32_t size = dbl ? 8 : 4;
		if (P && Wb && !L && rn == 13) {
			/* vpush: count regs, pre-decrement */
			uint32_t count = (w & 0xff) / (dbl ? 2 : 1);
			rnv -= count * size;
			ai->r[13] = rnv;
			for (uint32_t k = 0; k < count; k++) {
				uint8_t *p = ai_mem(ai, rnv + k * size, size);
				if (!p) { ai->running = 0; return; }
				memcpy(p, (uint8_t *)&ai->d[(vfirst + k) & 31],
				       size);
			}
			ai->r[15] = next;
			return;
		}
		if (!P && Wb && L && rn == 13) {
			/* vpop: count regs, increment after */
			uint32_t count = (w & 0xff) / (dbl ? 2 : 1);
			for (uint32_t k = 0; k < count; k++) {
				uint8_t *p = ai_mem(ai, rnv + k * size, size);
				if (!p) { ai->running = 0; return; }
				memcpy((uint8_t *)&ai->d[(vfirst + k) & 31], p,
				       size);
			}
			ai->r[13] = rnv + count * size;
			ai->r[15] = next;
			return;
		}
		if (P && !Wb) {
			/* vldr / vstr: Rn ± imm8*4 */
			uint32_t off = (w & 0xff) * 4;
			uint32_t addr = rnv + (U ? off : -off);
			uint8_t *p = ai_mem(ai, addr, size);
			if (!p) { ai->running = 0; return; }
			if (L)
				memcpy((uint8_t *)&ai->d[vfirst & 31], p, size);
			else
				memcpy(p, (uint8_t *)&ai->d[vfirst & 31], size);
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	/* VLD1/VST1: one 32-bit lane, or multiple complete D registers. */
	if ((w & 0xFF000000) == 0xF4000000) {
		uint32_t L = (w >> 21) & 1;
		uint32_t rd_v = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t type = (w >> 8) & 0xf;
		uint32_t rm2 = w & 0xf;
		uint32_t addr = ai->r[rn];
		if (type == 0 || type == 4 || type == 8) {
			/* Single-element VLD1/VST1: 8, 16 or 32-bit lane. */
			int size = type == 8 ? 4 : type == 4 ? 2 : 1;
			int lanes = 8 / size;
			int shift = size == 4 ? 7 : size == 2 ? 6 : 5;
			uint32_t lane = (w >> shift) & (uint32_t)(lanes - 1);
			uint32_t count = 1;
			if (size == 4 && (w & 0x40))
				count = 2; /* the Q form: two consecutive D registers */
			for (uint32_t k = 0; k < count; k++) {
				uint8_t *p = ai_mem(ai, addr + k * (uint32_t)size, (uint32_t)size);
				if (!p) { ai->running = 0; return; }
				uint8_t *dr = ai_dreg(ai, rd_v + k);
				if (L)
					memcpy(dr + lane * size, p, (size_t)size);
				else
					memcpy(p, dr + lane * size, (size_t)size);
			}
			if (rm2 == 0xd)
				ai->r[rn] += (uint32_t)size * count;
			else if (rm2 != 0xf)
				ai->r[rn] += ai->r[rm2];
			ai->r[15] = next;
			return;
		}
		uint32_t nregs;
		switch (type) {
		case 0x2: nregs = 4; break;
		case 0x6: nregs = 3; break;
		case 0xa: nregs = 2; break;
		case 0x7: nregs = 1; break;
		default:
			ai_undef_op(ai, w);
			return;
		}
		for (uint32_t k = 0; k < nregs; k++) {
			uint8_t *dr = ai_dreg(ai, rd_v + k);
			uint8_t *p = ai_mem(ai, addr, 8);
			if (!p) { ai->running = 0; return; }
			if (L)
				memcpy(dr, p, 8);
			else
				memcpy(p, dr, 8);
			addr += 8;
		}
		if (rm2 == 0xd)
			ai->r[rn] += nregs * 8;
		else if (rm2 != 0xf)
			ai->r[rn] += ai->r[rm2];
		ai->r[15] = next;
		return;
	}
	/* VFP double immediate used by CF's wall-clock conversion. */
	if (w == 0xEEB72B00) { /* VMOV.F64 d2, #1.0 */
		double one = 1.0;
		memcpy(&ai->d[2], &one, sizeof(one));
		ai->r[15] = next;
		return;
	}
	/* VCVT between integer S registers and double D registers. */
	if ((w & 0x0FF00FF0) == 0x0EB00B40 ||
	    (w & 0x0FF00FF0) == 0x0EB00BC0) {
		uint32_t vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t vm = (w & 0xf) * 2 + ((w >> 5) & 1);
		if (w & 0x4) { /* double -> signed/unsigned integer */
			double v;
			uint32_t dreg = ((w >> 1) & 0x10) | (w & 0xf);
			memcpy(&v, &ai->d[dreg & 31], sizeof(v));
			ai_sset(ai, vd, (w & 1) ? (uint32_t)(int32_t)v : (uint32_t)v);
		} else {
			double v = (w & 0x40) ? (double)(int32_t)ai_sget(ai, vm) :
						 (double)ai_sget(ai, vm);
			memcpy(&ai->d[vd & 31], &v, sizeof(v));
		}
		ai->r[15] = next;
		return;
	}
	/* VMUL/VDIV double. */
	if ((w & 0x0FF00FF0) == 0x0E200B00 ||
	    (w & 0x0FF00FF0) == 0x0E800B00) {
		uint32_t vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t vn = ((w >> 3) & 0x10) | ((w >> 16) & 0xf);
		uint32_t vm = ((w >> 1) & 0x10) | (w & 0xf);
		double a, b, v;
		memcpy(&a, &ai->d[vn & 31], sizeof(a));
		memcpy(&b, &ai->d[vm & 31], sizeof(b));
		v = (w & 0x0FF00FF0) == 0x0E200B00 ? a * b : a / b;
		memcpy(&ai->d[vd & 31], &v, sizeof(v));
		ai->r[15] = next;
		return;
	}
	/* VLDR/VSTR single and double. */
	if ((w & 0x0F000000) == 0x0D000000 && (w & 0x02000000) == 0 &&
	    (((w >> 8) & 0xf) == 0xa || ((w >> 8) & 0xf) == 0xb)) {
		uint32_t L = (w >> 20) & 1;
		uint32_t Vd = ((w >> 22) & 0x10) | ((w >> 12) & 0xf);
		uint32_t U = (w >> 23) & 1;
		uint32_t imm8 = w & 0xff;
		uint32_t addr = ai->r[rn] + (U ? imm8 * 4 : -imm8 * 4);
		uint32_t size = ((w >> 8) & 0xf) == 0xb ? 8 : 4;
		uint8_t *p = ai_mem(ai, addr, size);
		if (!p) { ai->running = 0; return; }
		if (size == 8) {
			if (L)
				memcpy(&ai->d[Vd & 31], p, 8);
			else
				memcpy(p, &ai->d[Vd & 31], 8);
		} else {
			uint32_t s = Vd * 2;
			if (L)
				ai_sset(ai, s, ai_ld(ai, addr));
			else
				ai_st(ai, addr, ai_sget(ai, s));
		}
		ai->r[15] = next;
		return;
	}
	/* VMOV 2-core<->d, VMOV core<->scalar, VDUP */
	if ((w & 0x0fd00f7f) == 0x0e800b10 ||
	    (w & 0x0fc00f7f) == 0x0e000b10) {
		uint32_t d = rn | ((w >> 3) & 16);
		uint32_t lane = (w >> 21) & 1;
		if (w & (1u << 23)) { /* VDUP.32 */
			uint64_t pair = (uint64_t)ai->r[rd] * 0x100000001ULL;
			ai->d[d] = pair;
			if (lane) ai->d[d | 1] = pair;
		} else if (w & (1u << 20)) {
			ai->r[rd] = ai_sget(ai, 2 * d + lane);
		} else {
			ai_sset(ai, 2 * d + lane, ai->r[rd]);
		}
		ai->r[15] = next;
		return;
	}
	if ((w & 0xFE000000) == 0xEC000000 ||
	    (w & 0xFE000000) == 0xEE000000) {
		uint32_t L = (w >> 20) & 1;
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		/* VMOV 2-core <-> d (bits 7..4 = 0011 with opc 0) */
		if ((w & 0x0F10) == 0x0010 && ((w >> 8) & 0xf) == 0x0 &&
		    (w & 0x60) == 0x40 && (w & 0x100) == 0) {
			uint32_t rt = rd, rt2 = rn;
			if (L) {
				ai->r[rt] = (uint32_t)(ai->d[Vd & 31] &
						       0xffffffffu);
				ai->r[rt2] = (uint32_t)(ai->d[Vd & 31] >> 32);
			} else {
				ai->d[Vd & 31] = (uint64_t)ai->r[rt] |
						 ((uint64_t)ai->r[rt2] << 32);
			}
			ai->r[15] = next;
			return;
		}
		/* VMOV core<->scalar byte/word (opc1/2 select the lane) */
		if ((w & 0x0F000000) == 0x0E000000) {
			uint32_t rt = rd;
			uint32_t opc1 = (w >> 21) & 7, opc2 = (w >> 5) & 3;
			uint32_t off = ((opc1 & 1) << 2) | (opc2 & 3);
			uint32_t isbyte = (w >> 16) & 1;
			if (opc1 & 1) { /* 32-bit lane at byte offset `off` */
				uint32_t word;
				if (L) {
					memcpy(&word, ai_dreg(ai, Vd & 31) + off, 4);
					ai->r[rt] = word;
				} else {
					memcpy(ai_dreg(ai, Vd & 31) + off, &ai->r[rt], 4);
				}
			} else if (isbyte) {
				if (L)
					ai->r[rt] = ai_dreg(ai, Vd & 31)[off];
				else
					ai_dreg(ai, Vd & 31)[off] = ai->r[rt] & 0xff;
			} else {
				uint32_t word;
				memcpy(&word, ai_dreg(ai, Vd & 31) + off, 4);
				if (L)
					ai->r[rt] = word;
				else
					memcpy(ai_dreg(ai, Vd & 31) + off, &ai->r[rt], 4);
			}
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	if ((w & 0xFE000000) == 0xEF000000) {
		/* VMOV immediate / VDUP (the A2 forms) */
		uint32_t cmode = (w >> 8) & 0xf;
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		if (cmode >= 0x8 && cmode <= 0xe) {
			uint32_t abc = (((w >> 16) & 0xf) << 4) | (w & 0xf);
			uint32_t bitc = (w >> 5) & 1;
			uint32_t val;
			switch (cmode) {
			case 0x8: val = abc; break;
			case 0x9: val = (abc << 8) | 0xff; break;
			case 0xa: val = (abc << 16) | 0xffff; break;
			case 0xb: val = (abc << 24) | 0xffffff; break;
			case 0xc: val = (abc << 8) | bitc; break;
			case 0xd: val = (abc << 16) | (bitc << 7) | 0x7f; break;
			case 0xe: val = (abc << 24) | (bitc << 15) | 0x7fff;
				  break;
			default: val = abc; break;
			}
			memset(ai_dreg(ai, Vd), 0, 8);
			for (int i = 0; i < 4; i++) {
				ai_dreg(ai, Vd)[i * 4 + 0] = val & 0xff;
				ai_dreg(ai, Vd)[i * 4 + 1] = (val >> 8) & 0xff;
				ai_dreg(ai, Vd)[i * 4 + 2] = (val >> 16) & 0xff;
				ai_dreg(ai, Vd)[i * 4 + 3] = (val >> 24) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		uint32_t rt = rd;
		uint32_t esz = cmode == 0 ? 32 : cmode == 1 ? 16 : 8;
		uint32_t b = (w >> 5) & 1;
		uint32_t dreg = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		memset(ai_dreg(ai, dreg), 0, 16);
		for (int i = 0; i < (int)(16 / (esz / 8)); i++) {
			for (unsigned j = 0; j < esz / 8; j++)
				ai_dreg(ai, dreg)[i * (esz / 8) + j] =
					(ai->r[rt] >> (8 * j)) & 0xff;
		}
		(void)b;
		ai->r[15] = next;
		return;
	}
neon_data:
	/* A32 SIMD: D/N/M extension bits are 22, 7 and 5. */
	{
		unsigned d = rd | ((w >> 18) & 16), n = rn | ((w >> 3) & 16);
		unsigned m = rm | ((w >> 1) & 16), lanes = (w & 64) ? 4 : 2;
		unsigned key = w & 0xffb00f10u, imm = (w >> 16) & 63;
		/* Widen/narrow through a temporary: source and destination may overlap. */
		if ((w & 0xff800fd0) == 0xf3800a10 && !(d & 1) &&
		    (imm == 8 || imm == 16 || imm == 32)) {
			unsigned width = imm / 8;
			uint8_t tmp[16] = {0};
			for (unsigned i = 0; i < 8; i += width)
				memcpy(tmp + 2*i, ai_dreg(ai, m) + i, width);
			memcpy(ai->d + d, tmp, sizeof(tmp));
			ai->r[15] = next;
			return;
		}
		if ((w & 0xffb30fd0) == 0xf3b20200 && !(m & 1) && (rn >> 2) < 3) {
			unsigned width = 1u << (rn >> 2);
			uint8_t tmp[8];
			for (unsigned i = 0; i < 8; i += width)
				memcpy(tmp + i, ai_dreg(ai, m) + 2*i, width);
			memcpy(ai->d + d, tmp, sizeof(tmp));
			ai->r[15] = next;
			return;
		}
		for (unsigned i = 0; i < lanes; ++i) {
			uint32_t a = ai_sget(ai, 2*n+i), b = ai_sget(ai, 2*m+i), v;
			switch (key) {
			case 0xf2000110: v = a & b; break;
			case 0xf2200110: v = a | b; break;
			case 0xf2100110: v = a & ~b; break;
			case 0xf2300110: v = a | ~b; break;
			case 0xf3000110: v = a ^ b; break;
			case 0xf3100110: v = b ^ ((a ^ b) & ai_sget(ai, 2*d+i)); break;
			case 0xf3300110: v = (a & b) | (ai_sget(ai, 2*d+i) & ~b); break;
			case 0xf3b00110: v = (a & ~b) | (ai_sget(ai, 2*d+i) & b); break;
			case 0xf2000300: v = (int32_t)(int8_t)a > (int32_t)(int8_t)b ? ~0u : 0; break;
			case 0xf2100300: v = (int32_t)(int16_t)a > (int32_t)(int16_t)b ? ~0u : 0; break;
			case 0xf2200300: v = (int32_t)a > (int32_t)b ? ~0u : 0; break;
			case 0xf3000300: v = (a & 0xff) > (b & 0xff) ? ~0u : 0; break;
			case 0xf3100300: v = (a & 0xffff) > (b & 0xffff) ? ~0u : 0; break;
			case 0xf3200300: v = a > b ? ~0u : 0; break;
			case 0xf2000310: v = (int32_t)(int8_t)a >= (int32_t)(int8_t)b ? ~0u : 0; break;
			case 0xf2100310: v = (int32_t)(int16_t)a >= (int32_t)(int16_t)b ? ~0u : 0; break;
			case 0xf2200310: v = (int32_t)a >= (int32_t)b ? ~0u : 0; break;
			case 0xf3000310: v = (a & 0xff) >= (b & 0xff) ? ~0u : 0; break;
			case 0xf3100310: v = (a & 0xffff) >= (b & 0xffff) ? ~0u : 0; break;
			case 0xf3200310: v = a >= b ? ~0u : 0; break;
			case 0xf3100810:
				v = ((a ^ b) & 0xffff ? 0 : 0xffffu) |
				    ((a ^ b) >> 16 ? 0 : 0xffff0000u);
				break;
			case 0xf3200810: v = a == b ? ~0u : 0; break;
			case 0xf2200800: v = a + b; break;
			case 0xf3200800: v = a - b; break;
			case 0xf2200910: v = a * b; break;
			case 0xf2200400:
			case 0xf3200400: { /* VSHL: signed shift in low byte of Vn */
				int shift = (int8_t)a;
				if (shift < 0 && key == 0xf2200400)
					v = (int32_t)b >> (shift <= -32 ? 31 : -shift);
				else v = shift <= -32 || shift >= 32 ? 0 :
				    shift < 0 ? b >> -shift : b << shift;
				break;
			}
			default:
				if ((w & 0xffbf0f90) == 0xf3b90380) v = 0u - b;
				else if ((w & 0xffbf0f90) == 0xf3b00580) v = ~b;
				else if ((w & 0xffbf0f90) == 0xf3b90100) v = b ? 0 : ~0u;
				else if ((w & 0xfeb00c90) == 0xf2800810 && !(w & 0x80000)) {
					uint32_t x = ((w >> 17) & 128) | ((rn & 7) << 4) | rm;
					x = (x << ((w & 512) ? 8 : 0)) * 0x10001u;
					if (w & 32) x = ~x;
					v = !(w & 256) ? x : (w & 32) ? ai_sget(ai, 2*d+i) & x : ai_sget(ai, 2*d+i) | x;
				}
				else if ((w & 0xffa00f90) == 0xf2a00510) v = b << (imm - 32);
				else if ((w & 0xffa00f90) == 0xf3a00010) v = imm == 32 ? 0 : b >> (64 - imm);
				else goto other_simd;
			}
			ai_sset(ai, 2*d+i, v);
		}
		ai->r[15] = next;
		return;
	}
other_simd:
	/* VEXT: the concatenation (Vm:Vn) shifted down by imm4 bytes. */
	if ((w & 0xffb00010) == 0xf2b00000) {
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t Vn = ((w >> 3) & 0x10) | ((w >> 16) & 0xf);
		uint32_t Vm = ((w >> 1) & 0x10) | (w & 0xf);
		uint32_t Q = (w >> 6) & 1;
		uint32_t imm = (w >> 8) & 0xf;
		int dlen = Q ? 16 : 8;
		uint8_t tmp[16], tn[16], tm[16];
		uint8_t *dst = ai_dreg(ai, Vd);
		memcpy(tn, ai_dreg(ai, Vn), (size_t)dlen);
		memcpy(tm, ai_dreg(ai, Vm), (size_t)dlen);
		for (int i = 0; i < dlen; i++) {
			uint32_t s = (uint32_t)i + imm;
			tmp[i] = s < (uint32_t)dlen ? tn[s] : tm[s - dlen];
		}
		memcpy(dst, tmp, (size_t)dlen);
		ai->r[15] = next;
		return;
	}
	/* VREV64/32/16: reverse the element order inside each 64-bit
	 * doubleword. bits 11:7 select the direction (64/32/16) and the
	 * element size is bits 19:18 (the .8 forms are what the crypto
	 * paths use). */
	if ((w & 0xffb30010) == 0xf3b00000 &&
	    ((w >> 7) & 0x1f) <= 2) {
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t Vm = ((w >> 1) & 0x10) | (w & 0xf);
		uint32_t Q = (w >> 6) & 1;
		uint32_t op = (w >> 7) & 0x1f;
		uint32_t size = (w >> 18) & 3;
		int dlen = Q ? 16 : 8;
		int grp = op == 0 ? 8 : op == 1 ? 4 : op == 2 ? 2 : 0;
		int esz = 1 << size;
		uint8_t tmp[16];
		if (!grp) {
			ai_undef_op(ai, w);
			return;
		}
		uint8_t *dst = ai_dreg(ai, Vd), *na = ai_dreg(ai, Vm);
		memcpy(tmp, na, (size_t)dlen);
		for (int i = 0; i < dlen; i += grp)
			for (int e = 0; e < grp; e += esz)
				memcpy(dst + i + e,
				       tmp + i + (grp - esz - e), (size_t)esz);
		ai->r[15] = next;
		return;
	}
	/* VSHL (immediate): imm6 (bits 21:16) is the element size plus the
	 * shift; values below 8 select the 64-bit lane with shift = imm6. */
	if ((w & 0xff800f10) == 0xf2800510) {
		uint32_t imm6 = (w >> 16) & 0x3f;
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t Q = (w >> 6) & 1;
		int dlen = Q ? 16 : 8;
		int esz, sh;
		if (w & 0x80) {
			esz = 64;
			sh = (int)imm6;
		} else if (imm6 >= 32) {
			esz = 32;
			sh = (int)imm6 - 32;
		} else if (imm6 >= 16) {
			esz = 16;
			sh = (int)imm6 - 16;
		} else if (imm6 >= 8) {
			esz = 8;
			sh = (int)imm6 - 8;
		} else {
			esz = 64;
			sh = (int)imm6;
		}
		uint8_t *dst = ai_dreg(ai, Vd);
		int eb = esz / 8;
		for (int i = 0; i < dlen; i += eb) {
			uint64_t v = 0;
			for (int j = eb - 1; j >= 0; j--)
				v = (v << 8) | dst[i + j];
			if (esz == 64) {
				v = sh >= 64 ? 0 : v << sh;
			} else {
				uint64_t m = (1ULL << esz) - 1;
				v = (v << sh) & m;
			}
			for (int j = 0; j < eb; j++)
				dst[i + j] = (uint8_t)(v >> (8 * j));
		}
		ai->r[15] = next;
		return;
	}
	/* NEON modified immediate (VMOV/VMVN/VORR/VBIC): bit 24 is the high
	 * immediate bit, bit 5 the complement form, bits 11:8 the cmode
	 * (size and shift). */
	if ((w & 0xfeb80090) == 0xf2800010) {
		uint32_t cmode = (w >> 8) & 0xf;
		uint32_t abc = ((w >> 24) & 1) << 7 |
			       (((w >> 16) & 7) << 4) | (w & 0xf);
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t Q = (w >> 6) & 1;
		uint32_t op = (w >> 5) & 1;
		int dlen = Q ? 16 : 8;
		uint8_t *dst = ai_dreg(ai, Vd);
		uint8_t pat[4];
		int esz;
		if (cmode <= 7 || (cmode >= 12 && cmode <= 13)) {
			uint32_t v;
			switch (cmode) {
			case 0: case 1: v = abc; break;
			case 2: case 3: v = abc << 8; break;
			case 4: case 5: v = abc << 16; break;
			case 6: case 7: v = abc << 24; break;
			case 12: v = 0xffu | (abc << 8); break;
			default: v = 0xffffu | (abc << 16); break; /* 13 */
			}
			pat[0] = v; pat[1] = v >> 8;
			pat[2] = v >> 16; pat[3] = v >> 24;
			esz = 4;
		} else if (cmode <= 11) {
			uint16_t v = cmode <= 9 ? (uint16_t)abc
						: (uint16_t)(abc << 8);
			pat[0] = v; pat[1] = v >> 8;
			esz = 2;
		} else {
			pat[0] = abc;
			esz = 1;
		}
		int orr = cmode & 1; /* odd cmode is the ORR/BIC form */
		for (int off = 0; off < dlen; off++) {
			uint8_t v = pat[off % esz];
			if (op)
				dst[off] = orr ? (dst[off] & ~v) : (uint8_t)~v;
			else
				dst[off] = orr ? (dst[off] | v) : v;
		}
		ai->r[15] = next;
		return;
	}
	/* 3-register NEON data processing */
	if ((w & 0xFE000000) == 0xF2000000 || (w & 0xFE000000) == 0xF3000000) {
		uint32_t a2 = (w >> 19) & 1, b2 = (w >> 21) & 1;
		uint32_t op_hi = (w >> 8) & 0xf;
		uint32_t op_lo = (w >> 4) & 0xf;
		uint32_t Q = (w >> 6) & 1;
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t Vn = ((w >> 3) & 0x10) | ((w >> 16) & 0xf);
		uint32_t Vm = ((w >> 1) & 0x10) | (w & 0xf);
		uint32_t sz = (w >> 20) & 3;
		int dlen = Q ? 16 : 8;
		uint8_t *dst = ai_dreg(ai, Vd), *na = ai_dreg(ai, Vn),
			*nb = ai_dreg(ai, Vm);
		if (a2 == 0 && b2 == 0 && op_hi == 1 && op_lo == 7) { /* VAND */
			for (int i = 0; i < dlen; i++) dst[i] = na[i] & nb[i];
			ai->r[15] = next;
			return;
		}
		if (a2 == 0 && b2 == 0 && op_hi == 1 && op_lo == 5) { /* VEOR */
			for (int i = 0; i < dlen; i++) dst[i] = na[i] ^ nb[i];
			ai->r[15] = next;
			return;
		}
		if (a2 == 0 && b2 == 1 && op_hi == 1 && op_lo == 0xd) { /* VORR */
			for (int i = 0; i < dlen; i++) dst[i] = na[i] | nb[i];
			ai->r[15] = next;
			return;
		}
		if ((w & 0xff000000) == 0xf2000000 && op_hi == 8) { /* VADD */
			int eb = 1 << sz;
			int n = dlen / eb;
			for (int i = 0; i < n; i++) {
				uint64_t av = 0, bv = 0;
				for (int j = eb - 1; j >= 0; j--) {
					av = (av << 8) | na[i * eb + j];
					bv = (bv << 8) | nb[i * eb + j];
				}
				uint64_t m = eb == 8 ? ~0ULL
						     : ((1ULL << (8 * eb)) - 1);
				uint64_t v = (av + bv) & m;
				for (int j = 0; j < eb; j++)
					dst[i * eb + j] = (uint8_t)(v >> (8 * j));
			}
			ai->r[15] = next;
			return;
		}
		if ((w & 0xff000000) == 0xf3000000 && op_hi == 8) { /* VSUB */
			int eb = 1 << sz;
			int n = dlen / eb;
			for (int i = 0; i < n; i++) {
				uint64_t av = 0, bv = 0;
				for (int j = eb - 1; j >= 0; j--) {
					av = (av << 8) | na[i * eb + j];
					bv = (bv << 8) | nb[i * eb + j];
				}
				uint64_t m = eb == 8 ? ~0ULL
						     : ((1ULL << (8 * eb)) - 1);
				uint64_t v = (av - bv) & m;
				for (int j = 0; j < eb; j++)
					dst[i * eb + j] = (uint8_t)(v >> (8 * j));
			}
			ai->r[15] = next;
			return;
		}
		if (a2 == 0 && b2 == 1 && op_hi == 5 && op_lo == 5) { /* VSHL.s32 imm */
			uint32_t imm6 = (w >> 16) & 0x3f;
			if (imm6 < 32) {
				ai_undef_op(ai, w);
				return;
			}
			uint32_t sh = imm6 - 32;
			for (int i = 0; i < dlen; i += 4) {
				uint32_t v;
				memcpy(&v, nb + i, 4);
				v <<= sh;
				memcpy(dst + i, &v, 4);
			}
			ai->r[15] = next;
			return;
		}
		if (a2 == 0 && b2 == 0 && op_lo >= 8) {
			switch (op_lo) {
			case 0x8: /* integer ops by op_hi */
				if (op_hi == 0x0) { /* VHADD */ }
				else if (op_hi == 0x1) { /* VAND: n/a here */ }
				else if (op_hi == 0x2) {
					for (int i = 0; i < dlen; i++)
						dst[i] = na[i] + nb[i];
					break;
				} else if (op_hi == 0x4) {
					for (int i = 0; i < dlen; i++)
						dst[i] = na[i] - nb[i];
					break;
				} else { ai_undef_op(ai, w); return; }
				break;
			case 0x0: /* VAND */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] & nb[i];
				break;
			case 0x1: /* VBIC */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] & ~nb[i];
				break;
			case 0x2: /* VORR */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] | nb[i];
				break;
			case 0x3: /* VORN */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] | ~nb[i];
				break;
			case 0x4: /* VEOR */
				for (int i = 0; i < dlen; i++)
					dst[i] = na[i] ^ nb[i];
				break;
			case 0x6: /* VBSL */
				for (int i = 0; i < dlen; i++)
					dst[i] = (na[i] & nb[i]) |
						 (dst[i] & ~nb[i]);
				break;
			case 0x9: /* VMUL */
				if (sz == 2) {
					uint32_t *A = (uint32_t *)na,
						 *B = (uint32_t *)nb,
						 *D = (uint32_t *)dst;
					for (int i = 0; i < dlen / 4; i++)
						D[i] = A[i] * B[i];
				} else { ai_undef_op(ai, w); return; }
				break;
			default:
				ai_undef_op(ai, w);
				return;
			}
			ai->r[15] = next;
			return;
		}
		if (a2 == 0 && b2 == 0 && op_lo == 0x1 && op_hi == 0x0) {
			/* VHADD */ ai_undef_op(ai, w); return;
		}
		/* VCEQ (register) */
		if (a2 == 0 && b2 == 1 && op_hi == 0x8 && op_lo == 0x0) {
			int esz = sz == 0 ? 1 : sz == 1 ? 2 : 4;
			for (int i = 0; i < dlen / esz; i++) {
				int eq = 1;
				for (int j = 0; j < esz; j++)
					if (na[i * esz + j] != nb[i * esz + j])
						eq = 0;
				for (int j = 0; j < esz; j++)
					dst[i * esz + j] = eq ? 0xff : 0;
			}
			ai->r[15] = next;
			return;
		}
		/* VMOVL (long extend) */
		if (b2 == 1 && op_hi == 0x3) {
			int esz = sz == 0 ? 8 : sz == 1 ? 16 : 32;
			int from = Vm & 0xf;
			uint8_t *src = ai_dreg(ai, from);
			memset(dst, 0, 16);
			for (int i = 0; i < 8; i++) {
				uint32_t v = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					v = (v << 8) |
					    src[i * (esz / 8) + j];
				for (unsigned j = 0; j < esz / 8 && j < 4; j++)
					dst[i * (esz / 8) + j] =
						(v >> (8 * j)) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		/* VMOVN */
		if (a2 == 1 && b2 == 0 && op_hi == 9 && op_lo == 0x8) {
			int esz = sz == 2 ? 16 : sz == 1 ? 8 : 4;
			int from = Vm & 0xf;
			uint8_t *src = ai_dreg(ai, from);
			for (int i = 0; i < 8; i++)
				dst[i] = src[i * (esz / 8)];
			ai->r[15] = next;
			return;
		}
		/* VSHLL (2-reg, long) */
		if (a2 == 1 && b2 == 1 && op_hi == 0x3 && op_lo == 0x0) {
			int esz = sz == 0 ? 8 : sz == 1 ? 16 : 32;
			int from = Vm & 0xf;
			uint8_t *src = ai_dreg(ai, from);
			uint32_t sh = op_lo | ((w >> 5) & 0x30);
			memset(dst, 0, 16);
			for (int i = 0; i < 8; i++) {
				uint32_t v = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					v = (v << 8) |
					    src[i * (esz / 8) + j];
				v <<= sh;
				for (unsigned j = 0; j < esz / 8 && j < 4; j++)
					dst[i * (esz / 8) + j] =
						(v >> (8 * j)) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	/* 2-register media (VSHR/VSHL/VNEG/VMVN) */
	if ((w & 0xFF800000) == 0xF3800000) {
		uint32_t U = (w >> 24) & 1;
		uint32_t op_hi = (w >> 8) & 0xf;
		uint32_t op_lo = (w >> 4) & 0xf;
		uint32_t Vd = ((w >> 18) & 0x10) | ((w >> 12) & 0xf);
		uint32_t Vm = ((w >> 1) & 0x10) | (w & 0xf);
		uint32_t sz = (w >> 18) & 3;
		int dlen = 8;
		uint8_t *dst = ai_dreg(ai, Vd), *na = ai_dreg(ai, Vm);
		if (U == 1 && op_hi == 0x0) { /* VSHR.u */
			int esz = sz == 0 ? 8 : sz == 1 ? 16 : sz == 2 ? 32 : 64;
			int n = dlen * 8 / esz;
			int sh = op_lo | ((w >> 5) & 0x30);
			for (int i = 0; i < n; i++) {
				uint64_t v = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					v = (v << 8) | na[i * (esz / 8) + j];
				uint64_t m = esz == 64 ? ~0ULL
						       : ((1ULL << esz) - 1);
				v &= m;
				uint64_t r2 = sh >= esz ? 0 : v >> sh;
				for (int j = 0; j < esz / 8; j++)
					dst[i * (esz / 8) + j] =
						(r2 >> (8 * j)) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		if (U == 0 && op_hi == 0x4) { /* VSHL (register shift) */
			uint32_t Vn2 = ((w >> 3) & 0x10) | ((w >> 16) & 0xf);
			uint8_t *nb = ai_dreg(ai, Vn2);
			int esz = sz == 0 ? 8 : sz == 1 ? 16 : sz == 2 ? 32 : 64;
			int n = dlen * 8 / esz;
			for (int i = 0; i < n; i++) {
				int64_t sh = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					sh = (sh << 8) | nb[i * (esz / 8) + j];
				uint64_t v = 0;
				for (int j = esz / 8 - 1; j >= 0; j--)
					v = (v << 8) | na[i * (esz / 8) + j];
				uint64_t r2 = sh >= esz ? 0 : v << sh;
				for (int j = 0; j < esz / 8; j++)
					dst[i * (esz / 8) + j] =
						(r2 >> (8 * j)) & 0xff;
			}
			ai->r[15] = next;
			return;
		}
		if (U == 1 && op_hi == 0xB && op_lo == 0xA) { /* VNEG.s32 */
			for (int i = 0; i < dlen / 4; i++) {
				uint32_t *A = (uint32_t *)na,
					 *D = (uint32_t *)dst;
				D[i] = (uint32_t)(-(int32_t)A[i]);
			}
			ai->r[15] = next;
			return;
		}
		if (U == 1 && op_hi == 0xA && op_lo == 0x0) { /* VMVN */
			for (int i = 0; i < dlen; i++)
				dst[i] = ~na[i];
			ai->r[15] = next;
			return;
		}
		ai_undef_op(ai, w);
		return;
	}
	/* SSAT */
	if ((op & 0x3E) == 0x3A && (w & 0x02000000)) {
		uint32_t sat = ((w >> 16) & 0x1f) + 1;
		uint32_t shift_t = (w >> 5) & 3, shift_n = (w >> 7) & 0x1f;
		uint32_t v = ai_shf(ai, ai->r[rm], shift_t, shift_n, &carry);
		int64_t ext = (int64_t)(int32_t)v;
		int64_t lo = -((int64_t)1 << (sat - 1));
		int64_t hi = ((int64_t)1 << (sat - 1)) - 1;
		int32_t res;
		int satd = 0;
		if (ext > hi) { res = (int32_t)hi; satd = 1; }
		else if (ext < lo) { res = (int32_t)lo; satd = 1; }
		else res = (int32_t)ext;
		ai->r[rd] = (uint32_t)res;
		if (satd)
			ai->cpsr |= (1u << 27);
		ai->r[15] = next;
		return;
	}
	ai_undef_op(ai, w);
}

/* The external-call stations: pc in the reserved region dispatches to
 * the registered host handler, returns to lr. */
static void ai_ext_call(arm_interp_t *ai) {
	uint32_t idx = (ai->r[15] - AI_EXT_BASE) >> 2;
	if ((int)idx >= ai->next_ext) {
		fprintf(stderr, "arminterp: bad ext station %#x (pc=%#x)\n",
			ai->r[15], ai->r[14]);
		ai->running = 0;
		return;
	}
	struct ai_ext *e = &ai->ext[idx];
	static int ext_log = -1;
	if (ext_log < 0)
		ext_log = getenv("AI_EXT_LOG") ? 1 : 0;
	if (ext_log)
		fprintf(stderr,
			"ext[%s](%08x, %08x, %08x, %08x) from lr=%#x\n",
			e->name, ai->r[0], ai->r[1], ai->r[2], ai->r[3],
			ai->r[14]);
	uint32_t ret = e->fn(ai, e->ud);
	ai->r[0] = ret;
	/* the lr bit 0 carries the return state (Thumb/ARM) */
	ai->r[15] = ai->r[14];
}

uint32_t arm_interp_arg(arm_interp_t *ai, int n) {
	if (n < 0)
		return 0;
	if (n < 4)
		return ai->r[n];
	uint32_t addr = ai->r[13] + (uint32_t)(n - 4) * 4;
	uint32_t v = 0;
	arm_interp_read(ai, addr, &v, 4);
	return v;
}

uint32_t arm_interp_reg(arm_interp_t *ai, int n) {
	if (n < 0 || n > 15)
		return 0;
	return ai->r[n];
}

void arm_interp_set_ret(arm_interp_t *ai, uint32_t v) {
	ai->r[0] = v;
}

int arm_interp_read(arm_interp_t *ai, uint32_t addr, void *out, size_t len) {
	uint8_t *p = ai_mem(ai, addr, (uint32_t)len);
	if (!p)
		return -1;
	memcpy(out, p, len);
	return 0;
}

int arm_interp_write(arm_interp_t *ai, uint32_t addr, const void *in,
		     size_t len) {
	uint8_t *p = ai_mem(ai, addr, (uint32_t)len);
	if (!p)
		return -1;
	memcpy(p, in, len);
	return 0;
}

int arm_interp_read_str(arm_interp_t *ai, uint32_t addr, char *out,
			int outlen) {
	int n = 0;
	while (n + 1 < outlen) {
		uint8_t c;
		if (arm_interp_read(ai, addr + (uint32_t)n, &c, 1))
			return -1;
		out[n++] = (char)c;
		if (!c)
			return n;
	}
	out[n] = 0;
	return n;
}

uint32_t arm_interp_alloc(arm_interp_t *ai, size_t len) {
	uint32_t p = (ai->heap_top + 15u) & ~15u;
	if (len > AI_HEAP_BASE + AI_HEAP_SIZE - p)
		return 0;
	ai->heap_top = p + (uint32_t)len;
	return p;
}


uint32_t arm_interp_call(arm_interp_t *ai, uint32_t func,
			 const uint32_t *args, int nargs,
			 const uint32_t *stack_args, int nstack) {
	if (func < 0x1000 && getenv("AI_LOWCALL_LOG"))
		fprintf(stderr, "arminterp: low call func=%#x from pc=%#x lr=%#x depth=%d sp=%#x\n",
			func, ai->r[15], ai->r[14], ai->call_depth, ai->r[13]);
	uint32_t sp = ai->call_depth ? ai->r[13] - 0x1000 :
		      AI_STACK_BASE + AI_STACK_SIZE - 0x1000;
	ai->ret_sentinel = 0xdead0000;
	/* AAPCS32: keep SP 8-byte aligned, padding above the arguments. */
	sp = (sp & ~7u) - 4u * (nstack & 1);
	for (int i = nstack - 1; i >= 0; i--) {
		sp -= 4;
		ai_st(ai, sp, stack_args[i]);
	}
	memset(ai->r, 0, sizeof(ai->r));
	for (int i = 0; i < 4 && i < nargs; i++)
		ai->r[i] = args[i];
	ai->r[13] = sp;
	ai->r[14] = ai->ret_sentinel;
	ai->r[15] = func;
	ai->cpsr = 0;
	ai->running = 1;
	g_steps = 0; /* the trace budget is per call */
	g_ring_i = 0;
	memset(g_ring_pc, 0, sizeof(g_ring_pc));
	memset(g_ring_w, 0, sizeof(g_ring_w));
	long steps = 0;
	static uint32_t watch_val;
	static int watch_state = -1;
	if (watch_state < 0) {
		const char *wv = getenv("AI_WATCH_VAL");
		watch_val = wv ? (uint32_t)strtoul(wv, NULL, 0) : 0;
		watch_state = watch_val ? 0 : 1;
	}
	ai->call_depth++;
	while (ai->running) {
		if (ai->r[15] == ai->ret_sentinel)
			break;
		if (ai->r[15] >= AI_EXT_BASE &&
		    ai->r[15] < AI_EXT_BASE + (uint32_t)ai->next_ext * 4u) {
			ai_ext_call(ai);
			continue;
		}
		uint32_t prev_pc = ai->r[15];
		uint32_t prev_w = 0;
		{
			static uint32_t probe_pc;
			static int probe_hits;
			static int probe_init;
			if (!probe_init) {
				probe_init = 1;
				const char *pp = getenv("AI_PROBE_PC");
				probe_pc = pp ? (uint32_t)strtoul(pp, NULL, 0) : 0;
			}
			if (probe_pc && prev_pc == probe_pc && probe_hits < 8) {
				probe_hits++;
				fprintf(stderr,
					"PROBE pc=%08x r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x sp=%08x lr=%08x cpsr=%08x\n",
					prev_pc, ai->r[0], ai->r[1], ai->r[2],
					ai->r[3], ai->r[4], ai->r[5], ai->r[6],
					ai->r[7], ai->r[8], ai->r[9], ai->r[10],
					ai->r[11], ai->r[12], ai->r[13],
					ai->r[14], ai->cpsr);
			}
		}
		{
			static uint32_t dump_pc;
			static int dump_reg = -1;
			static int dump_done;
			static int dump_init;
			static int dump_hit, dump_target = 1;
			if (!dump_init) {
				dump_init = 1;
				const char *dp = getenv("AI_DUMP_PC");
				dump_pc = dp ? (uint32_t)strtoul(dp, NULL, 0) : 0;
				const char *dr = getenv("AI_DUMP_REG");
				dump_reg = dr ? (int)strtol(dr, NULL, 0) : 2;
				const char *dh = getenv("AI_DUMP_HIT");
				if (dh) dump_target = (int)strtol(dh, NULL, 0);
				if (dump_target < 1) dump_target = 1;
			}
			if (dump_pc && !dump_done && prev_pc == dump_pc &&
			    ++dump_hit == dump_target) {
				dump_done = 1;
				unsigned char buf[0x400];
				uint32_t addr = ai->r[dump_reg & 15];
				const char *df = getenv("AI_DUMP_FILE");
				if (df && arm_interp_read(ai, addr, buf, sizeof(buf)) == 0) {
					FILE *f = fopen(df, "wb");
					if (f) {
						fwrite(buf, 1, sizeof(buf), f);
						fclose(f);
					}
				}
				fprintf(stderr, "dump pc=%08x reg%d=%08x -> %s\n",
					prev_pc, dump_reg, addr, df ? df : "-");
			}
		}
		if (!watch_state)
			arm_interp_read(ai, prev_pc & ~1u, &prev_w, 4);
		ai_step(ai);
		if (!watch_state) {
			for (int wr = 0; wr < 4; wr++) {
				if (ai->r[wr] == watch_val) {
					fprintf(stderr,
						"watch: value %#x in r%d after pc=%#x w=%#x\n",
						watch_val, wr, prev_pc, prev_w);
					watch_state = 1;
					break;
				}
			}
		}
		if (++steps > 400000000L) {
			fprintf(stderr, "arminterp: step limit at pc=%#x\n",
				ai->r[15]);
			break;
		}
	}
	ai->call_depth--;
	if (ai->r[15] != ai->ret_sentinel && !ai->running) {
		fprintf(stderr, "arminterp: call %#x stopped at pc=%#x\n", func, ai->r[15]);
		if (getenv("AI_WATCH_RING"))
			ai_ring_dump(ai);
	}
	if (g_trace)
		fprintf(stderr, "call done: pc=%#x steps=%ld r0=%#x\n",
			ai->r[15], steps, ai->r[0]);
	return ai->r[0];
}

uint32_t arm_interp_call_nested(arm_interp_t *ai, uint32_t func,
				const uint32_t *args, int nargs) {
	uint32_t saved_r[16];
	uint64_t saved_d[32];
	memcpy(saved_r, ai->r, sizeof(saved_r));
	memcpy(saved_d, ai->d, sizeof(saved_d));
	uint32_t saved_cpsr = ai->cpsr, saved_fpscr = ai->fpscr;
	uint32_t saved_it_cond = ai->it_cond, saved_it_mask = ai->it_mask;
	uint32_t saved_sentinel = ai->ret_sentinel;
	int saved_running = ai->running;

	uint32_t ret = arm_interp_call(ai, func, args, nargs, NULL, 0);
	int nested_running = ai->running;
	memcpy(ai->r, saved_r, sizeof(saved_r));
	memcpy(ai->d, saved_d, sizeof(saved_d));
	ai->cpsr = saved_cpsr;
	ai->fpscr = saved_fpscr;
	ai->it_cond = saved_it_cond;
	ai->it_mask = saved_it_mask;
	ai->ret_sentinel = saved_sentinel;
	ai->running = saved_running && nested_running;
	return ret;
}

/* ---- ELF parsing helpers (ARM ELF32 little-endian images) ------------- */

static uint32_t rd32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p) {
	return (uint16_t)(p[0] | (p[1] << 8));
}

/* Map one image's PT_LOAD segments into a fresh block; returns the host
 * base or NULL. `plen` receives the page-rounded mapped length. `pad`
 * extra bytes follow the image (the stack window + heap of the bias-0
 * image live there). */
static uint8_t *map_loads(const void *elf, size_t len, uint32_t *plen,
			  size_t pad) {
	const uint8_t *e = elf;
	if (len < 0x40 || e[0] != 0x7f || e[1] != 'E')
		return NULL;
	uint32_t e_phoff = rd32(e + 0x1c);
	uint16_t e_phentsize = rd16(e + 0x2a);
	uint16_t e_phnum = rd16(e + 0x2c);
	uint32_t maxva = 0;
	for (uint16_t i = 0; i < e_phnum; i++) {
		const uint8_t *ph = e + e_phoff + i * e_phentsize;
		uint32_t pmsz = rd32(ph + 20);
		uint32_t pva = rd32(ph + 12);
		if (pva + pmsz > maxva)
			maxva = pva + pmsz;
	}
	uint32_t maplen = (maxva + 0xfff) & ~0xfffu;
	uint8_t *m = calloc(1, (size_t)maplen + pad);
	if (!m)
		return NULL;
	for (uint16_t i = 0; i < e_phnum; i++) {
		const uint8_t *ph = e + e_phoff + i * e_phentsize;
		uint32_t ptype = rd32(ph + 0);
		uint32_t poff = rd32(ph + 4);
		uint32_t pva = rd32(ph + 12);
		uint32_t pfsz = rd32(ph + 16);
		if (ptype != 1)
			continue;
		if (pva + pfsz > maplen)
			continue;
		memcpy(m + pva, e + poff, pfsz);
	}
	*plen = maplen;
	return m;
}

/* The .dynsym/.dynstr FILE offsets of a mapped image (via its section
 * headers; the sections' addr can differ from the offset — bionic's
 * small libs have a .dynamic whose addr runs 0x1000 past the offset);
 * returns 0 when the image has none. */
static int image_symtab(const void *elf, size_t len, uint32_t *symva,
			uint32_t *symn, uint32_t *strva) {
	const uint8_t *e = elf;
	if (len < 0x40)
		return -1;
	uint16_t e_shentsize = rd16(e + 0x2e);
	uint16_t e_shnum = rd16(e + 0x30);
	uint16_t e_shstrndx = rd16(e + 0x32);
	uint32_t e_shoff = rd32(e + 0x20);
	if (!e_shoff || !e_shnum || e_shstrndx >= e_shnum)
		return -1;
	const uint8_t *shstr = e + rd32(e + e_shoff + e_shstrndx * e_shentsize +
				       0x10);
	for (uint16_t i = 0; i < e_shnum; i++) {
		const uint8_t *sh = e + e_shoff + i * e_shentsize;
		uint32_t noff = rd32(sh + 0);
		uint32_t stype = rd32(sh + 4);
		if (stype != 11 /* SHT_DYNSYM */)
			continue;
		*symva = rd32(sh + 0x10); /* sh_offset: the file access */
		*symn = rd32(sh + 0x14) / 16;
		/* the linked string table */
		uint32_t linked = rd32(sh + 0x18);
		if (linked >= e_shnum)
			return -1;
		const uint8_t *ls = e + e_shoff + linked * e_shentsize;
		*strva = rd32(ls + 0x10);
		(void)noff;
		(void)shstr;
		return 0;
	}
	return -1;
}

/* Find a defined symbol by name in a mapped image; returns the biased
 * address or 0. */
static uint32_t image_lookup(arm_interp_t *ai, const void *elf, size_t len,
			     uint32_t bias, const char *name) {
	uint32_t symva, symn, strva;
	if (image_symtab(elf, len, &symva, &symn, &strva))
		return 0;
	for (uint32_t i = 0; i < symn; i++) {
		const uint8_t *sym = (const uint8_t *)elf + symva + i * 16;
		uint32_t nameoff = rd32(sym + 0);
		uint32_t value = rd32(sym + 4);
		uint16_t shndx = rd16(sym + 14);
		if (!shndx || !value)
			continue;
		const char *s = (const char *)elf + strva + nameoff;
		if (strcmp(s, name) == 0)
			return value + bias;
	}
	(void)ai;
	return 0;
}

static uint32_t ext_missing(arm_interp_t *ai, void *ud);

static int ext_find(arm_interp_t *ai, const char *name) {
	for (int i = 0; i < ai->next_ext; i++)
		if (strcmp(ai->ext[i].name, name) == 0)
			return i;
	return -1;
}

static int ext_add(arm_interp_t *ai, const char *name,
		   uint32_t (*fn)(arm_interp_t *, void *), void *ud) {
	if (ai->next_ext >= AI_MAX_EXT)
		return -1;
	struct ai_ext *e = &ai->ext[ai->next_ext];
	snprintf(e->name, sizeof(e->name), "%s", name);
	e->fn = fn;
	e->ud = ud;
	return ai->next_ext++;
}

void arm_interp_set_ext(arm_interp_t *ai, const char *name,
			uint32_t (*fn)(arm_interp_t *, void *), void *ud) {
	if (ext_find(ai, name) < 0)
		ext_add(ai, name, fn, ud);
}

uint32_t arm_interp_ext_station(arm_interp_t *ai, const char *name) {
	int xi = ext_find(ai, name);
	if (xi < 0)
		xi = ext_add(ai, name, ext_missing, strdup(name));
	if (xi < 0)
		return 0;
	return AI_EXT_BASE + (uint32_t)xi * 4;
}

void arm_interp_stop(arm_interp_t *ai) {
	ai->running = 0;
}

uint32_t arm_interp_img_lookup(arm_interp_t *ai, int img, const char *name) {
	if (img < 0 || img >= ai->nimgs)
		return 0;
	return image_lookup(ai, ai->imgs[img].elf, ai->imgs[img].elf_len,
			    ai->imgs[img].bias, name);
}

int arm_interp_last_image(arm_interp_t *ai) {
	return ai && ai->nimgs ? ai->nimgs - 1 : -1;
}

uint32_t arm_interp_lookup(arm_interp_t *ai, const char *name) {
	if (!ai)
		return 0;
	for (int i = 0; i < ai->nimgs; i++) {
		uint32_t v = image_lookup(ai, ai->imgs[i].elf,
					  ai->imgs[i].elf_len,
					  ai->imgs[i].bias, name);
		if (v)
			return v;
	}
	return 0;
}

/* The loud missing station: names the symbol the run demands. A caller that
 * polls a missing routine would otherwise bury the log, so the loudness is
 * bounded and the rest stays visible only through the symbol table. */
static uint32_t ext_missing(arm_interp_t *ai, void *ud) {
	static int logged;
	if (logged < 16)
		fprintf(stderr, "arminterp: MISSING external '%s' called from pc=%#x\n",
			(const char *)ud, ai->r[15]);
	else if (logged == 16)
		fprintf(stderr, "arminterp: further missing external calls suppressed\n");
	logged++;
	return 0;
}

/* Apply the dynamic relocations of a mapped image at `bias`. */
/* the phdr-based vaddr to file-offset conversion (the .dynamic
 * addresses are vaddrs; the file layout can differ from them) */
static uint32_t ai_voff(const void *elf, size_t len, uint32_t va) {
	const uint8_t *e = elf;
	if (len < 0x40)
		return va;
	uint32_t e_phoff = rd32(e + 0x1c);
	uint16_t e_phentsize = rd16(e + 0x2a);
	uint16_t e_phnum = rd16(e + 0x2c);
	for (uint16_t i = 0; i < e_phnum; i++) {
		const uint8_t *ph = e + e_phoff + i * e_phentsize;
		if (rd32(ph) != 1)
			continue;
		uint32_t poff = rd32(ph + 4);
		uint32_t pva = rd32(ph + 12);
		uint32_t pfsz = rd32(ph + 16);
		if (va >= pva && va - pva < pfsz)
			return poff + (va - pva);
	}
	return va;
}

static int apply_relocs(arm_interp_t *ai, const void *elf, size_t len,
			uint32_t bias) {
	const uint8_t *e = elf;
	/* find .dynamic via the section headers, then DT_REL/DT_JMPREL */
	uint16_t e_shentsize = rd16(e + 0x2e);
	uint16_t e_shnum = rd16(e + 0x30);
	uint32_t e_shoff = rd32(e + 0x20);
	if (!e_shoff || !e_shnum)
		return -1;
	for (uint16_t i = 0; i < e_shnum; i++) {
		const uint8_t *sh = e + e_shoff + i * e_shentsize;
		uint32_t stype = rd32(sh + 4);
		if (stype != 6 /* SHT_DYNAMIC */)
			continue;
		uint32_t dynoff = rd32(sh + 0x10); /* sh_offset: the file
						    * access (the addr can
						    * differ!) */
		uint32_t dynsz = rd32(sh + 0x14);
		uint32_t rel = 0, relsz = 0, jmprel = 0, pltrelsz = 0;
		const uint8_t *d = (const uint8_t *)elf + dynoff;
		for (uint32_t j = 0; j + 8 <= dynsz; j += 8) {
			uint32_t tag = rd32(d + j);
			uint32_t val = rd32(d + j + 4);
			if (tag == 17) rel = val;                       /* DT_REL */
			else if (tag == 18) relsz = val;               /* DT_RELSZ */
			else if (tag == 23) jmprel = val;              /* DT_JMPREL */
			else if (tag == 2) pltrelsz = val;             /* DT_PLTRELSZ */
		}
		for (int pass = 0; pass < 2; pass++) {
			uint32_t rva = pass ? jmprel : rel;
			uint32_t rsz = pass ? pltrelsz : relsz;
			uint32_t roff = ai_voff(elf, len, rva);
			for (uint32_t j = 0; j + 8 <= rsz; j += 8) {
				const uint8_t *r = (const uint8_t *)elf +
						   roff + j;
				uint32_t off = rd32(r + 0);
				uint32_t info = rd32(r + 4);
				uint32_t type = info & 0xff;
				uint32_t symi = info >> 8;
				uint8_t *slot = ai_ptr(ai, bias + off, 4);
				if (!slot)
					continue;
				if (type == 23) { /* R_ARM_RELATIVE */
					uint32_t v;
					memcpy(&v, slot, 4);
					v += bias;
					memcpy(slot, &v, 4);
					continue;
				}
				if (type != 2 && type != 21 && type != 22)
					continue; /* R_ARM_ABS32/GLOB_DAT/JUMP_SLOT */
				/* the symbol: a defined entry resolves to its
				 * own image (section symbols carry empty
				 * names — they are local by definition);
				 * an undefined one is searched by name in
				 * the other mapped images, then bridged. */
				uint32_t v = 0;
				char name[256] = {0};
				uint32_t symva, symn, strva;
				int _symrc = image_symtab(elf, len, &symva,
							   &symn, &strva);
				if (getenv("AI_RELOC_DEBUG"))
					fprintf(stderr,
						"  reloc off=%#x type=%u sym=%u "
						"symtab_rc=%d symva=%#x symn=%u "
						"strva=%#x\n",
						off, type, symi, _symrc, symva,
						symn, strva);
				uint32_t sym_type = 0;
				if (!_symrc && symi < symn) {
					const uint8_t *sym =
						(const uint8_t *)elf + symva +
						symi * 16;
					uint32_t value = rd32(sym + 4);
					uint16_t shndx = rd16(sym + 14);
					uint32_t nameoff = rd32(sym + 0);
					sym_type = sym[12] & 0xf; /* st_info: OBJECT=1, FUNC=2 */
					snprintf(name, sizeof(name), "%s",
						 (const char *)elf + strva +
							 nameoff);
					if (shndx != 0 && shndx != 0xfff1)
						v = value + bias;
				}
				if (!v) {
					for (int k = 0; k < ai->nimgs && !v;
					     k++) {
						if (ai->imgs[k].elf == elf)
							continue;
						v = image_lookup(
							ai, ai->imgs[k].elf,
							ai->imgs[k].elf_len,
							ai->imgs[k].bias,
							name);
					}
				}
				if (!v && (sym_type == 1 ||
					   (sym_type == 0 && type == 21))) {
					/* STT_OBJECT, and the NOTYPE symbols
					 * that arrive via GLOB_DAT (bionic's
					 * data imports like __stack_chk_guard
					 * and __sF): these need storage in the
					 * interpreter's own space, not a
					 * function station -- the code reads
					 * the variable's value through the
					 * GOT pointer, so a station address
					 * would fault on first touch. */
					v = arm_interp_alloc(ai, 64);
					memcpy(slot, &v, 4);
					continue;
				}
				if (!v) {
					int xi = ext_find(ai, name);
					if (xi < 0) {
						if (getenv("AI_RELOC_LOG"))
							fprintf(stderr,
								"arminterp: unresolved "
								"'%s' (bias=%#x off=%#x)\n",
								name, bias, off);
						xi = ext_add(ai, name,
							     ext_missing,
							     strdup(name));
					}
					if (xi < 0)
						continue;
					/* A station supplies S, just like a mapped symbol.
					 * ABS32 still requires the in-place addend. */
					v = AI_EXT_BASE + (uint32_t)xi * 4;
				}
				if (type == 22) { /* JUMP_SLOT: replace */
					memcpy(slot, &v, 4);
				} else {
					/* ABS32 / GLOB_DAT: the addend rides
					 * in the slot (REL form) */
					uint32_t a;
					memcpy(&a, slot, 4);
					a += v;
					memcpy(slot, &a, 4);
				}
			}
		}
		return 0;
	}
	return -1;
}

/* Run an image's DT_INIT / DT_INIT_ARRAY (the constructors the real
 * dlopen would run; the flattened dispatch keys are built by them). */
static int run_init(arm_interp_t *ai, const void *elf, size_t len,
		    uint32_t bias) {
	const uint8_t *e = elf;
	uint16_t e_shentsize = rd16(e + 0x2e);
	uint16_t e_shnum = rd16(e + 0x30);
	uint32_t e_shoff = rd32(e + 0x20);
	if (!e_shoff || !e_shnum)
		return -1;
	for (uint16_t i = 0; i < e_shnum; i++) {
		const uint8_t *sh = e + e_shoff + i * e_shentsize;
		if (rd32(sh + 4) != 6) /* SHT_DYNAMIC */
			continue;
		uint32_t dynoff = rd32(sh + 0x10); /* sh_offset */
		uint32_t dynsz = rd32(sh + 0x14);
		const uint8_t *d = (const uint8_t *)elf + dynoff;
		uint32_t init = 0, arr = 0, arrsz = 0;
		for (uint32_t j = 0; j + 8 <= dynsz; j += 8) {
			uint32_t tag = rd32(d + j);
			uint32_t val = rd32(d + j + 4);
			if (tag == 12) init = val;        /* DT_INIT */
			else if (tag == 25) arr = val;    /* DT_INIT_ARRAY */
			else if (tag == 27) arrsz = val;  /* DT_INIT_ARRAYSZ */
		}
		uint32_t args[4] = {0, 0, 0, 0};
		if (getenv("AI_RELOC_DEBUG"))
			fprintf(stderr, "run_init: bias=%#x init=%#x "
				"arr=%#x arrsz=%#x\n", bias, init, arr,
				arrsz);
		if (init)
			arm_interp_call(ai, bias + init, args, 0, NULL, 0);
		if (arr && arrsz) {
			for (uint32_t j = 0; j + 4 <= arrsz; j += 4) {
				uint32_t fn = 0;
				if (arm_interp_read(ai, bias + arr + j, &fn, 4))
					break;
				/* the array entries are R_ARM_RELATIVE-
				 * relocated already (no extra bias); the
				 * Thumb ones (bit 0) run through the
				 * Thumb decoder */
				if (fn) {
					if (getenv("AI_RELOC_DEBUG") && j < 16)
						fprintf(stderr,
							"  ctor[%u] = %#x\n",
							j / 4, fn);
					uint32_t watch_before = 0, watch_b = 0;
					if (getenv("AI_CTOR_WATCH")) {
						arm_interp_read(ai, bias + 0x1bd114,
								&watch_before, 4);
						arm_interp_read(ai, bias + 0x1cafa6,
								&watch_b, 4);
					}
					arm_interp_call(ai, fn, args, 0,
							NULL, 0);
					if (getenv("AI_CTOR_WATCH")) {
						uint32_t after = 0, after_b = 0;
						arm_interp_read(ai, bias + 0x1bd114,
								&after, 4);
						arm_interp_read(ai, bias + 0x1cafa6,
								&after_b, 4);
						fprintf(stderr,
							"ctor[%u] %#x: data[0x1bd114] %#x -> %#x [0x1cafa6] %#x -> %#x (running=%d pc=%#x)\n",
							j / 4, fn, watch_before,
							after, watch_b, after_b,
							ai->running, ai->r[15]);
						if (!ai->running)
							ai_ring_dump(ai);
					}
				}
			}
		}
		return 0;
	}
	return -1;
}

int arm_interp_map_image(arm_interp_t *ai, const void *elf, size_t len,
			 uint32_t bias) {
	if (ai->nimgs >= AI_MAX_IMAGES)
		return -1;
	uint32_t mlen = 0;
	uint8_t *m = map_loads(elf, len, &mlen, 0);
	if (!m)
		return -1;
	ai->imgs[ai->nimgs].base = m;
	ai->imgs[ai->nimgs].bias = bias;
	ai->imgs[ai->nimgs].len = mlen;
	ai->imgs[ai->nimgs].elf = elf;
	ai->imgs[ai->nimgs].elf_len = len;
	ai->nimgs++;
	return 0;
}

/* Apply the relocations and run the constructors of mapped image
 * `img`. Call after the external handlers are registered (the import
 * stations are frozen at relocation time). */
int arm_interp_activate(arm_interp_t *ai, int img) {
	if (img < 0 || img >= ai->nimgs)
		return -1;
	int rc = apply_relocs(ai, ai->imgs[img].elf, ai->imgs[img].elf_len,
			      ai->imgs[img].bias);
	run_init(ai, ai->imgs[img].elf, ai->imgs[img].elf_len,
		 ai->imgs[img].bias);
	return rc;
}

arm_interp_t *arm_interp_create(const void *elf, size_t len) {
	arm_interp_t *ai = calloc(1, sizeof(*ai));
	uint32_t mlen = 0;
	uint8_t *m = map_loads(elf, len, &mlen,
			       (size_t)AI_STACK_SIZE + AI_HEAP_SIZE);
	if (!m) {
		free(ai);
		return NULL;
	}
	/* one block: the bias-0 image, then the stack window, then the
	 * heap arena */
	ai->img_len = mlen;
	ai->imgs[0].base = m;
	{
		const char *b = getenv("AMP_ARM_BASE_COREADI");
		ai->imgs[0].bias = (b && b[0]) ? (uint32_t)strtoul(b, NULL, 0) : 0;
	}
	ai->imgs[0].len = mlen;
	ai->imgs[0].elf = elf;
	ai->imgs[0].elf_len = len;
	ai->nimgs = 1;
	ai->heap_top = AI_HEAP_BASE + 0x1000;
	return ai;
}

void arm_interp_destroy(arm_interp_t *ai) {
	if (ai) {
		for (int i = 0; i < ai->nimgs; i++)
			free(ai->imgs[i].base);
		free(ai);
	}
}
