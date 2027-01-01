/*
 * AArch64 JIT for ewvm.
 *
 * Translates guest AArch64 basic blocks into native host AArch64 machine
 * code and runs them directly on the host CPU.  Guest state lives in
 * ewvm_cpu_t (registers stay in memory so generated code is simple and
 * fallbacks are trivial); host callee-saved registers hold pointers and
 * caches across each block:
 *
 *   x19 = cpu pointer            x23 = vm->ram_base
 *   x20 = guest NZCV [31:28]     x24 = vm->ram_size
 *   x21 = guest pc               x25 = cpu + 0xc000 (excl_valid access)
 *   x22 = vm->ram                x26 = &active guest SP slot
 *   x28 = remaining budget (w28)
 *
 * Every block is a normal AAPCS64 function: entry saves x19-x30, exit
 * syncs pc/pstate back, and returns {reason, remaining budget}.
 * Reasons: 0 = continue at cpu->pc, 1 = interpret one insn at cpu->pc,
 * 2 = budget exhausted.
 */
#if defined(__aarch64__)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <errno.h>
#include "internal.h"

#if defined(__GNUC__) || defined(__clang__)
#define EWVM_JIT_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define EWVM_JIT_UNLIKELY(x) (x)
#endif

#if defined(__APPLE__)
#include <pthread.h>
#include <sys/mman.h>
#else
#include <sys/mman.h>
#endif

#define JIT_MAX_BLOCK_INSNS 96
#define JIT_BUF_WORDS       32768
#define JIT_MAX_LABELS      4096
#define JIT_MAX_FIXUPS      8192
#define JIT_MAX_STUBS       384

#define JIT_SLOTS     262144
#define JIT_SLOT_MASK (JIT_SLOTS - 1)
#define JIT_CODE_BYTES (64 * 1024 * 1024)
/* Start of the code arena is reserved for shared memory helpers emitted
 * once; blocks are allocated after it. */
#define JIT_HELPER_BYTES 4096

/* shared memory helper variants and size slots */
enum { HV_LOAD_L0 = 0, HV_LOAD_L1, HV_STORE_L0, HV_STORE_L1,
       HV_NLOAD, HV_NSTORE, HV_COUNT };
#define HV_SIZES 6 /* 1,2,4,8,16,64 */
static uint64_t g_helper_addr[HV_COUNT][HV_SIZES];
static uint64_t g_emit_entry;

/* host registers */
#define R_CPU     19
#define R_NZCV    20
#define R_PC      21
#define R_RAM     22
#define R_TLB     22 /* x22 aliases R_RAM: MMU blocks hold &cpu->tlb */
#define R_RAMBASE 23
#define R_RAMSIZE 24
#define R_EXCL    25
#define R_SPPTR   26
#define R_BUDGET  28
#define R_SLOTS   27
#define R_MMU     29

/* cpu state offsets */
#define OFF_VM        ((int)offsetof(ewvm_cpu_t, vm))
#define OFF_X(r)      ((int)(offsetof(ewvm_cpu_t, x) + 8 * (r)))
#define OFF_SP0       ((int)offsetof(ewvm_cpu_t, sp_el[0]))
#define OFF_SP1       ((int)offsetof(ewvm_cpu_t, sp_el[1]))
#define OFF_PC        ((int)offsetof(ewvm_cpu_t, pc))
#define OFF_PSTATE    ((int)offsetof(ewvm_cpu_t, pstate))
#define OFF_SCTLR     ((int)offsetof(ewvm_cpu_t, sctlr_el1))
#define OFF_SPSR      ((int)offsetof(ewvm_cpu_t, spsr_el1))
#define OFF_ELR       ((int)offsetof(ewvm_cpu_t, elr_el1))
#define OFF_TPIDR0    ((int)offsetof(ewvm_cpu_t, tpidr_el0))
#define OFF_TPIDR1    ((int)offsetof(ewvm_cpu_t, tpidr_el1))
#define OFF_TPIDRRO   ((int)offsetof(ewvm_cpu_t, tpidrro_el0))
#define OFF_TLB       ((int)offsetof(ewvm_cpu_t, tlb))
#define OFF_TLB_VPAGE ((int)offsetof(ewvm_tlb_entry_t, vpage))
#define OFF_TLB_PERMS ((int)offsetof(ewvm_tlb_entry_t, perms))
#define OFF_TLB_HOST  ((int)offsetof(ewvm_tlb_entry_t, host_page))
#define OFF_V         ((int)offsetof(ewvm_cpu_t, v))
#define OFF_WFI       ((int)offsetof(ewvm_cpu_t, wfi))
#define OFF_EXCL      ((int)offsetof(ewvm_cpu_t, excl_valid))
#define EXCL_HI       ((OFF_EXCL) & ~0xFFF)
#define EXCL_LO       ((OFF_EXCL) & 0xFFF)
#define WFI_LO        ((OFF_WFI) - (EXCL_HI))
_Static_assert((OFF_WFI & ~0xFFF) == EXCL_HI,
        "wfi must be in the same 64K region as excl_valid");
_Static_assert((OFF_V & 15) == 0, "vector state must be 16-byte aligned");
_Static_assert((offsetof(ewvm_vm_t, cpu) & 15) == 0,
        "cpu state must be 16-byte aligned within the VM");
_Static_assert(CPU_TLB_SIZE == 2048, "helper uses 11-bit TLB index");
_Static_assert(sizeof(ewvm_tlb_entry_t) == 32, "helper uses 32-byte TLB stride");
_Static_assert(OFF_TLB_PERMS == 16 && OFF_TLB_HOST == 24,
        "helper assumes perms/host_page pair at offset 16");
#define OFF_VM_RAM    ((int)offsetof(ewvm_vm_t, ram))
#define OFF_VM_RAMSIZE ((int)offsetof(ewvm_vm_t, ram_size))
#define OFF_VM_RAMBASE ((int)offsetof(ewvm_vm_t, ram_base))

/* ---- native encoders ------------------------------------------------- */

static inline uint32_t enc_addsub_imm(int sf, int op, int S, int sh,
		int imm12, int rn, int rd) {
	return (sf ? 0x80000000u : 0) | (op ? 0x40000000u : 0) |
		(S ? 0x20000000u : 0) | 0x11000000u | ((uint32_t)(sh & 1) << 22) |
		((uint32_t)(imm12 & 0xFFF) << 10) |
		((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31);
}
static inline uint32_t enc_addsub_sreg(int sf, int op, int S, int stype,
		int imm6, int rm, int rn, int rd) {
	return (sf ? 0x80000000u : 0) | (op ? 0x40000000u : 0) |
		(S ? 0x20000000u : 0) | 0x0B000000u |
		((uint32_t)(stype & 3) << 22) |
		((uint32_t)(rm & 31) << 16) |
		((uint32_t)(imm6 & 63) << 10) |
		((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31);
}
static inline uint32_t enc_logical_sreg(int sf, int opc, int shift, int N,
		int rm, int imm6, int rn, int rd) {
	return (sf ? 0x80000000u : 0) | ((uint32_t)(opc & 3) << 29) |
		0x0A000000u | ((uint32_t)(shift & 3) << 22) |
		((uint32_t)(N & 1) << 21) | ((uint32_t)(rm & 31) << 16) |
		((uint32_t)(imm6 & 63) << 10) |
		((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31);
}
static inline uint32_t enc_logical_imm(int sf, int opc, uint32_t N,
		uint32_t immr, uint32_t imms, int rn, int rd) {
	return (sf ? 0x80000000u : 0) | ((uint32_t)(opc & 3) << 29) |
		0x12000000u | ((N & 1u) << 22) | ((immr & 63u) << 16) |
		((imms & 63u) << 10) | ((uint32_t)(rn & 31) << 5) |
		(uint32_t)(rd & 31);
}
static inline uint32_t enc_bitfield(int sf, int opc, int N, unsigned immr,
		unsigned imms, int rn, int rd) {
	return (sf ? 0x80000000u : 0) | ((uint32_t)(opc & 3) << 29) |
		0x13000000u | ((uint32_t)(N & 1) << 22) |
		((immr & 63u) << 16) | ((imms & 63u) << 10) |
		((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31);
}
static inline uint32_t enc_movwide(int sf, int opc, int hw, int imm16,
		int rd) {
	return (sf ? 0x80000000u : 0) | ((uint32_t)(opc & 3) << 29) |
		0x12800000u | ((uint32_t)(hw & 3) << 21) |
		((uint32_t)(imm16 & 0xFFFF) << 5) | (uint32_t)(rd & 31);
}
static inline uint32_t enc_ldst_uoff(int size, int opc, unsigned imm12,
		int rn, int rt) {
	return ((uint32_t)(size & 3) << 30) | 0x39000000u |
		((uint32_t)(opc & 3) << 22) | ((imm12 & 0xFFFu) << 10) |
		((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31);
}
static inline uint32_t enc_ldst_reg(int size, int opc, int rm, int option,
		int S, int rn, int rt) {
	/* register offset: [rm, option, shift] */
	return ((uint32_t)(size & 3) << 30) | 0x38200800u |
		((uint32_t)(opc & 3) << 22) | ((uint32_t)(rm & 31) << 16) |
		((uint32_t)(option & 7) << 13) | ((uint32_t)(S & 1) << 12) |
		((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31);
}
static inline uint32_t enc_pair(int opc, int mode, int L, int imm7,
		int rt2, int rn, int rt) {
	return ((uint32_t)(opc & 3) << 30) | 0x28000000u |
		((uint32_t)(mode & 3) << 23) | ((uint32_t)(L & 1) << 22) |
		((uint32_t)(imm7 & 0x7F) << 15) | ((uint32_t)(rt2 & 31) << 10) |
		((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31);
}

/* Condition codes (same numbers as host B.cond). */
enum { C_EQ = 0, C_NE = 1, C_CS = 2, C_CC = 3, C_MI = 4, C_PL = 5,
	C_VS = 6, C_VC = 7, C_HI = 8, C_LS = 9, C_GE = 10, C_LT = 11,
	C_GT = 12, C_LE = 13 };
#define C_LO C_CC

/* ---- emitter --------------------------------------------------------- */

enum { FK_B26 = 0, FK_B19 = 1, FK_TB14 = 2 };

typedef struct {
	uint32_t pos;
	int lbl;
	int kind;
} jit_fix_t;

typedef struct {
	int word;
	int kind;
	int aux;
	int add_idx;
	int lbl;
} jit_stub_fix_t;

enum { ST_BR_CONST = 0, ST_BR_REG = 1, ST_INTERP = 2, ST_BUDGET = 3,
	ST_EXIT = 4 };

typedef struct {
	uint64_t target;
	int kind;
	int executed;
	int lbl;
} jit_stub_t;

typedef struct {
	uint32_t* buf;
	int n;
	int cap;
	int oom;
	int lbl_pos[JIT_MAX_LABELS];
	int nlbl;
	jit_fix_t fix[JIT_MAX_FIXUPS];
	int nfix;
} em_t;

static em_t* g_em;
/* Compile-time specialization state: baked into each block's prologue and
 * memory fast paths.  SCTLR changes invalidate all blocks, and the EL /
 * SPSel mode is part of the block cache key (ctx low bits). */
static int g_comp_mmu;
static int g_comp_el1;
static int g_comp_sp_off;

static void em_init(em_t* em, uint32_t* buf, int cap) {
	/* Only initialize the used lengths: em_lbl/em_fix write each entry
	 * before use, and zeroing the whole ~150 KiB struct on every compile
	 * attempt is far too expensive (unsupported instructions retry often). */
	em->buf = buf;
	em->n = 0;
	em->cap = cap;
	em->oom = 0;
	em->nlbl = 0;
	em->nfix = 0;
}

static void em_put(em_t* em, uint32_t w) {
	if(em->n >= em->cap) {
		em->oom = 1;
		return;
	}
	em->buf[em->n++] = w;
}

static int em_lbl(em_t* em) {
	if(em->nlbl >= JIT_MAX_LABELS) {
		em->oom = 1;
		return 0;
	}
	em->lbl_pos[em->nlbl] = -1;
	return em->nlbl++;
}

static void em_bind(em_t* em, int lbl) {
	if(lbl >= 0 && lbl < em->nlbl)
		em->lbl_pos[lbl] = em->n;
}

static void em_fix(em_t* em, int word, int lbl, int kind) {
	if(em->nfix >= JIT_MAX_FIXUPS) {
		em->oom = 1;
		return;
	}
	em->fix[em->nfix].pos = (uint32_t)word;
	em->fix[em->nfix].lbl = lbl;
	em->fix[em->nfix].kind = kind;
	em->nfix++;
}

static void em_resolve(em_t* em) {
	for(int i = 0; i < em->nfix; i++) {
		jit_fix_t* f = &em->fix[i];
		int tgt = em->lbl_pos[f->lbl];
		if(tgt < 0) {
			em->oom = 1;
			continue;
		}
		int delta = tgt - (int)f->pos;
		uint32_t* w = &em->buf[f->pos];
		if(f->kind == FK_B26)
			*w = (*w & ~0x03FFFFFFu) |
				((uint32_t)delta & 0x03FFFFFFu);
		else if(f->kind == FK_B19)
			*w = (*w & ~(0x7FFFFu << 5)) |
				(((uint32_t)delta & 0x7FFFFu) << 5);
		else
			*w = (*w & ~(0x3FFFu << 5)) |
				(((uint32_t)delta & 0x3FFFu) << 5);
	}
}

/* fixed / simple instruction emitters */
static void o_addi(em_t* em, int rd, int rn, unsigned imm) {
	em_put(em, enc_addsub_imm(1, 0, 0, 0, imm, rn, rd));
}
static void o_subi(em_t* em, int rd, int rn, unsigned imm) {
	em_put(em, enc_addsub_imm(1, 1, 0, 0, imm, rn, rd));
}
static void o_addsh(em_t* em, int rd, int rn, unsigned imm, int sh) {
	em_put(em, enc_addsub_imm(1, 0, 0, sh, imm, rn, rd));
}
static void o_addreg(em_t* em, int rd, int rn, int rm) {
	em_put(em, enc_addsub_sreg(1, 0, 0, 0, 0, rm, rn, rd));
}
static void o_subreg(em_t* em, int rd, int rn, int rm) {
	em_put(em, enc_addsub_sreg(1, 1, 0, 0, 0, rm, rn, rd));
}
static void o_cmpreg(em_t* em, int rn, int rm, int sf) {
	em_put(em, enc_addsub_sreg(sf, 1, 1, 0, 0, rm, rn, 31));
}
static void o_tstreg(em_t* em, int rn, int rm, int sf) {
	em_put(em, enc_logical_sreg(sf, 3, 0, 0, rm, 0, rn, 31));
}
static void o_mov(em_t* em, int rd, int rm) {
	em_put(em, enc_logical_sreg(1, 1, 0, 0, rm, 0, 31, rd));
}
static void o_movz(em_t* em, int rd, int imm16, int hw) {
	em_put(em, enc_movwide(1, 2, hw, imm16, rd));
}
static void o_movk(em_t* em, int rd, int imm16, int hw) {
	em_put(em, enc_movwide(1, 3, hw, imm16, rd));
}
static void o_mov_imm(em_t* em, int rd, uint64_t v) {
	int first = 1;
	for(int hw = 0; hw < 4; hw++) {
		uint16_t part = (uint16_t)(v >> (16 * hw));
		if(part != 0 || (hw == 0 && first)) {
			if(first) {
				o_movz(em, rd, part, hw);
				first = 0;
			} else
				o_movk(em, rd, part, hw);
		}
	}
	if(first)
		o_movz(em, rd, 0, 0);
}
/* Direct call to a C helper that is reachable from anywhere (no +/-128MB
 * range limit, unlike a plain BL from the JIT arena). */
static void emit_call_abs(em_t* em, uint64_t fn) {
	o_mov_imm(em, 16, fn);
	em_put(em, 0xD63F0000u | ((uint32_t)16 << 5)); /* blr x16 */
}
static void o_lsl_imm(em_t* em, int rd, int rn, int sh) {
	if(sh == 0) {
		o_mov(em, rd, rn);
		return;
	}
	em_put(em, enc_bitfield(1, 2, 1, (unsigned)(64 - sh),
			(unsigned)(63 - sh), rn, rd));
}
static void o_lsr_imm(em_t* em, int rd, int rn, int sh) {
	if(sh == 0) {
		o_mov(em, rd, rn);
		return;
	}
	em_put(em, enc_bitfield(1, 2, 1, (unsigned)sh, 63, rn, rd));
}
static void o_asr_imm(em_t* em, int rd, int rn, int sh) {
	em_put(em, enc_bitfield(1, 0, 1, (unsigned)sh, 63, rn, rd));
}
static void o_sxtw(em_t* em, int rd, int rn) {
	em_put(em, enc_bitfield(1, 0, 1, 0, 31, rn, rd));
}
static void o_uxtw(em_t* em, int rd, int rn) {
	em_put(em, enc_logical_sreg(0, 1, 0, 0, rn, 0, 31, rd));
}
static void o_orrreg(em_t* em, int rd, int rn, int rm) {
	em_put(em, enc_logical_sreg(1, 1, 0, 0, rm, 0, rn, rd));
}
static void o_eorreg(em_t* em, int rd, int rn, int rm) {
	em_put(em, enc_logical_sreg(1, 2, 0, 0, rm, 0, rn, rd));
}

/* Logical immediate encoder (brute force over element sizes/rotations). */
static int jit_enc_bitmask(uint64_t val, int sf, uint32_t* N, uint32_t* immr,
		uint32_t* imms) {
	int regsize = sf ? 64 : 32;
	uint64_t full = sf ? ~0ULL : 0xFFFFFFFFULL;
	val &= full;
	for(int esize = 2; esize <= regsize; esize <<= 1) {
		uint64_t emask = (esize == 64) ? ~0ULL : ((1ULL << esize) - 1);
		uint64_t elem = val & emask;
		if(elem == 0)
			continue;
		uint64_t rep = 0;
		for(int pos = 0; pos < regsize; pos += esize)
			rep |= elem << pos;
		if((rep & full) != val)
			continue;
		int ones = __builtin_popcountll(elem);
		if(ones >= esize)
			ones = esize;
		uint64_t base = (ones >= 64) ? ~0ULL : ((1ULL << ones) - 1);
		int found = -1;
		for(int R = 0; R < esize; R++) {
			uint64_t w;
			if(esize == 64)
				w = (R == 0) ? base :
					((base >> R) | (base << (64 - R)));
			else {
				w = ((base >> R) |
					(base << (esize - R))) & emask;
				if(R == 0)
					w = base;
			}
			if(w == elem) {
				found = R;
				break;
			}
		}
		if(found < 0)
			continue;
		if(esize == 64) {
			*N = 1;
			*imms = (uint32_t)((ones - 1) & 0x3F);
		} else {
			int len = 0;
			while((1 << len) < esize)
				len++;
			uint32_t high = (~((1u << (len + 1)) - 1u)) & 0x3Fu;
			*N = 0;
			*imms = high | (uint32_t)((ones - 1) & 0x1F);
			*imms &= 0x3Fu;
		}
		*immr = (uint32_t)found;
		return 0;
	}
	return -1;
}

/* Encodings of fixed masks (and repeated guest masks) are cached: the
 * bitmask search loop below is otherwise one of the hottest parts of
 * translation because every memory access emits AND/TST immediates. */
typedef struct {
	uint64_t key;
	uint8_t valid;
	uint32_t N, immr, imms;
} logimm_cache_t;
static logimm_cache_t g_logimm_cache[32];

#if defined(__GNUC__) || defined(__clang__)
#define EWVM_JIT_ALWAYS_INLINE __attribute__((always_inline))
#else
#define EWVM_JIT_ALWAYS_INLINE
#endif
/* Common masks are encoded with compile-time constants so inlined call
 * sites fold to a single instruction word; the cache covers the rest. */
static inline EWVM_JIT_ALWAYS_INLINE void o_logimm(em_t* em, int sf, int opc,
		int rd, int rn, uint64_t val) {
	uint32_t N = 0, immr = 0, imms = 0;
	int known = 1;
	if(sf) {
		if(val == 0xFFF) { N = 1; imms = 11; }
		else if(val == 0x7FF) { N = 1; imms = 10; }
		else if(val == 0x3FFFF) { N = 1; imms = 17; }
		else if(val == ~63ULL) { N = 1; immr = 58; imms = 57; }
		else known = 0;
	} else {
		switch(val) {
		case 0x20: immr = 27; break;
		case 0x10: immr = 28; break;
		case 0x80: immr = 25; break;
		case 0x40: immr = 26; break;
		case 0x0FFFFFFF: imms = 27; break;
		case 0xF0000000: immr = 4; imms = 3; break;
		case 0x3C0: immr = 26; imms = 3; break;
		case 1: break;
		default: known = 0; break;
		}
	}
	if(!known) {
		uint64_t key = (val << 1) | (uint64_t)(sf & 1);
		logimm_cache_t* c =
			&g_logimm_cache[(key ^ (key >> 5)) & 31];
		if(c->valid && c->key == key) {
			N = c->N;
			immr = c->immr;
			imms = c->imms;
		} else {
			if(jit_enc_bitmask(val, sf, &N, &immr, &imms) != 0) {
				em->oom = 1;
				return;
			}
			c->key = key;
			c->N = N;
			c->immr = immr;
			c->imms = imms;
			c->valid = 1;
		}
	}
	em_put(em, enc_logical_imm(sf, opc, N, immr, imms, rn, rd));
}
static void o_andi(em_t* em, int rd, int rn, uint64_t val, int sf) {
	o_logimm(em, sf, 0, rd, rn, val);
}
static void o_tsti(em_t* em, int rn, uint64_t val, int sf) {
	o_logimm(em, sf, 3, 31, rn, val);
}
static void o_ldr_x(em_t* em, int rt, int rn, int off) {
	if(off & 7) {
		em->oom = 1;
		return;
	}
	if((unsigned)(off >> 3) > 0xFFFu) {
		em->oom = 1;
		return;
	}
	em_put(em, enc_ldst_uoff(3, 1, (unsigned)(off >> 3), rn, rt));
}
static void o_str_x(em_t* em, int rt, int rn, int off) {
	if(off & 7) {
		em->oom = 1;
		return;
	}
	if((unsigned)(off >> 3) > 0xFFFu) {
		em->oom = 1;
		return;
	}
	em_put(em, enc_ldst_uoff(3, 0, (unsigned)(off >> 3), rn, rt));
}
static void o_ldr_w(em_t* em, int rt, int rn, int off) {
	if(off & 3) {
		em->oom = 1;
		return;
	}
	if((unsigned)(off >> 2) > 0xFFFu) {
		em->oom = 1;
		return;
	}
	em_put(em, enc_ldst_uoff(2, 1, (unsigned)(off >> 2), rn, rt));
}
static void o_str_w(em_t* em, int rt, int rn, int off) {
	if(off & 3) {
		em->oom = 1;
		return;
	}
	if((unsigned)(off >> 2) > 0xFFFu) {
		em->oom = 1;
		return;
	}
	em_put(em, enc_ldst_uoff(2, 0, (unsigned)(off >> 2), rn, rt));
}
static void o_ldr_q(em_t* em, int vt, int rn, int off) {
	if((off & 15) || (unsigned)(off >> 4) > 0xFFFu) {
		em->oom = 1;
		return;
	}
	em_put(em, enc_ldst_uoff(0, 3, (unsigned)(off >> 4), rn, vt) |
		(1u << 26));
}
static void o_str_q(em_t* em, int vt, int rn, int off) {
	if((off & 15) || (unsigned)(off >> 4) > 0xFFFu) {
		em->oom = 1;
		return;
	}
	em_put(em, enc_ldst_uoff(0, 2, (unsigned)(off >> 4), rn, vt) |
		(1u << 26));
}
/* SIMD&FP load/store (1/2/4/8/16 bytes); scalar forms zero the rest of
 * the register. */
static void o_ldr_vec(em_t* em, int vt, int rn, int off, unsigned bytes) {
	if(bytes == 16u) {
		if((off & 15) || (unsigned)(off >> 4) > 0xFFFu) {
			em->oom = 1;
			return;
		}
		em_put(em, enc_ldst_uoff(0, 3, (unsigned)(off >> 4), rn,
			vt) | (1u << 26));
		return;
	}
	int sz;
	if(bytes == 8u)
		sz = 3;
	else if(bytes == 4u)
		sz = 2;
	else if(bytes == 2u)
		sz = 1;
	else if(bytes == 1u)
		sz = 0;
	else {
		em->oom = 1;
		return;
	}
	if((off & (int)(bytes - 1u)) ||
			(unsigned)((unsigned)off / bytes) > 0xFFFu) {
		em->oom = 1;
		return;
	}
	em_put(em, enc_ldst_uoff(sz, 1, (unsigned)off / bytes, rn, vt) |
		(1u << 26));
}
static void o_str_vec(em_t* em, int vt, int rn, int off, unsigned bytes) {
	if(bytes == 16u) {
		if((off & 15) || (unsigned)(off >> 4) > 0xFFFu) {
			em->oom = 1;
			return;
		}
		em_put(em, enc_ldst_uoff(0, 2, (unsigned)(off >> 4), rn,
			vt) | (1u << 26));
		return;
	}
	int sz;
	if(bytes == 8u)
		sz = 3;
	else if(bytes == 4u)
		sz = 2;
	else if(bytes == 2u)
		sz = 1;
	else if(bytes == 1u)
		sz = 0;
	else {
		em->oom = 1;
		return;
	}
	if((off & (int)(bytes - 1u)) ||
			(unsigned)((unsigned)off / bytes) > 0xFFFu) {
		em->oom = 1;
		return;
	}
	em_put(em, enc_ldst_uoff(sz, 0, (unsigned)off / bytes, rn, vt) |
		(1u << 26));
}
static void o_ldp_x(em_t* em, int rt, int rt2, int rn, int off) {
	if((off & 7) || off < -512 || off > 504) {
		em->oom = 1;
		return;
	}
	em_put(em, enc_pair(2, 2, 1, (off >> 3) & 0x7F, rt2, rn, rt));
}
static void o_ldrb_w(em_t* em, int rt, int rn, int off) {
	em_put(em, enc_ldst_uoff(0, 1, (unsigned)off, rn, rt));
}
static void o_ldst_ptr(em_t* em, int size, int opc, int rn, int rt) {
	em_put(em, enc_ldst_uoff(size, opc, 0, rn, rt));
}

/* label branches */
static void e_b(em_t* em, int lbl) {
	int w = em->n;
	em_put(em, 0x14000000u);
	em_fix(em, w, lbl, FK_B26);
}
static void e_bl(em_t* em, int lbl) {
	int w = em->n;
	em_put(em, 0x94000000u);
	em_fix(em, w, lbl, FK_B26);
}
static void e_bcond(em_t* em, int cond, int lbl) {
	int w = em->n;
	em_put(em, 0x54000000u | (uint32_t)(cond & 0xF));
	em_fix(em, w, lbl, FK_B19);
}
static void e_cbz(em_t* em, int rt, int sf, int nz, int lbl) {
	int w = em->n;
	uint32_t base = (sf ? 0x80000000u : 0) |
		(nz ? 0x35000000u : 0x34000000u) | (uint32_t)(rt & 31);
	em_put(em, base);
	em_fix(em, w, lbl, FK_B19);
}
static void e_tbz(em_t* em, int rt, int bit, int nz, int lbl) {
	int w = em->n;
	uint32_t base = 0x36000000u | ((uint32_t)((bit >> 5) & 1) << 31) |
		(nz ? (1u << 24) : 0) |
		((uint32_t)(bit & 31) << 19) | (uint32_t)(rt & 31);
	em_put(em, base);
	em_fix(em, w, lbl, FK_TB14);
}

/* guest register / SP access */
static void g_load_x(em_t* em, int hr, int gr) {
	if(gr == 31)
		em_put(em, enc_logical_sreg(1, 1, 0, 0, 31, 0, 31, hr));
	else
		o_ldr_x(em, hr, R_CPU, OFF_X(gr));
}
static void g_store_x(em_t* em, int hr, int gr) {
	if(gr != 31)
		o_str_x(em, hr, R_CPU, OFF_X(gr));
}
static void g_load_sp(em_t* em, int hr) {
	o_ldr_x(em, hr, R_SPPTR, 0);
}
static void g_store_sp(em_t* em, int hr) {
	o_str_x(em, hr, R_SPPTR, 0);
}
static void g_load_rsp(em_t* em, int hr, int gr) {
	if(gr == 31)
		g_load_sp(em, hr);
	else
		o_ldr_x(em, hr, R_CPU, OFF_X(gr));
}
static void g_store_rsp(em_t* em, int hr, int gr) {
	if(gr == 31)
		g_store_sp(em, hr);
	else
		o_str_x(em, hr, R_CPU, OFF_X(gr));
}
static void g_load_vm(em_t* em, int hr, int off) {
	o_ldr_x(em, 0, R_CPU, OFF_VM);
	o_ldr_x(em, hr, 0, off);
}

/* ---- memory fast path ------------------------------------------------ */

static void o_addreg_sh(em_t* em, int rd, int rn, int rm, int stype,
		int imm6) {
	em_put(em, enc_addsub_sreg(1, 0, 0, stype, imm6, rm, rn, rd));
}

static int host_load_opc(int size, int guest_opc) {
	if(guest_opc == 1)
		return 1;
	if(guest_opc == 2)
		return (size == 2) ? 2 : 3;
	if(guest_opc == 3)
		return 2;
	return -1;
}

/*
 * Shared memory helper calls.  The helper performs the page-crossing check,
 * TLB lookup, permission check, exclusive-monitor check (stores) and TLB
 * refill; it returns the host pointer for the guest VA in x7 (0 = fall
 * back to the interpreter).  It preserves x0, x10-x13 and x30, and may
 * clobber x1-x7 and x16.  Shared helpers keep generated blocks tiny.
 */
static int helper_variant(int store) {
	if(!g_comp_mmu)
		return store ? HV_NSTORE : HV_NLOAD;
	if(store)
		return g_comp_el1 ? HV_STORE_L1 : HV_STORE_L0;
	return g_comp_el1 ? HV_LOAD_L1 : HV_LOAD_L0;
}

static void emit_helper_call(em_t* em, int variant, int sc) {
	uint64_t target = g_helper_addr[variant][sc];
	uint64_t site = g_emit_entry + (uint64_t)em->n * 4;
	int64_t delta = (int64_t)target - (int64_t)site;
	if(delta >= -(1LL << 27) && delta < (1LL << 27)) {
		em_put(em, 0x94000000u |
			((uint32_t)((delta >> 2) & 0x03FFFFFFu)));
	} else {
		o_mov_imm(em, 16, target);
		em_put(em, 0xD63F0000u | ((uint32_t)16 << 5));
	}
}

/* Emit an inline load of `size` bytes (1/2/4/8) at guest VA in x0.
 * `host_opc` is the host LDR opc field (1 zero-extend, 2/3 signed).
 * Result goes to `out`.  Faults/MMIO/page-crossing go to `slow_lbl`
 * (interpret one instruction). */
static void emit_mem_load(em_t* em, int size, int host_opc, int out,
		int slow_lbl) {
	emit_helper_call(em, helper_variant(0), size);
	e_cbz(em, 7, 1, 0, slow_lbl);
	em_put(em, enc_ldst_uoff(size, host_opc, 0, 7, out));
}

static void emit_mem_store(em_t* em, int size, int valreg, int slow_lbl) {
	emit_helper_call(em, helper_variant(1), size);
	e_cbz(em, 7, 1, 0, slow_lbl);
	em_put(em, enc_ldst_uoff(size, 0, 0, 7, valreg));
}

/* ---- vector load/store ----------------------------------------------- */

static int vec_size_slot(unsigned bytes) {
	switch(bytes) {
	case 1: return 0;
	case 2: return 1;
	case 4: return 2;
	case 8: return 3;
	case 16: return 4;
	default: return 0;
	}
}

static void emit_vec_ld(em_t* em, unsigned bytes, int rt, int slow_lbl) {
	int sc = vec_size_slot(bytes);
	emit_helper_call(em, helper_variant(0), sc);
	e_cbz(em, 7, 1, 0, slow_lbl);
	o_ldr_vec(em, 0, 7, 0, bytes);
	o_str_q(em, 0, R_CPU, OFF_V + rt * 16);
}

static void emit_vec_st(em_t* em, unsigned bytes, int rt, int slow_lbl) {
	int sc = vec_size_slot(bytes);
	emit_helper_call(em, helper_variant(1), sc);
	e_cbz(em, 7, 1, 0, slow_lbl);
	o_ldr_q(em, 0, R_CPU, OFF_V + rt * 16);
	o_str_vec(em, 0, 7, 0, bytes);
}

/* ---- block stub management ------------------------------------------- */

static void emit_flags_sync(em_t* em) {
	/* pstate[31:28] = x20[31:28] (x20 holds guest NZCV) */
	o_ldr_w(em, 3, R_CPU, OFF_PSTATE);
	o_andi(em, 3, 3, 0x0FFFFFFF, 0);
	em_put(em, enc_logical_sreg(0, 1, 0, 0, R_NZCV, 0, 3, 3));
	o_str_w(em, 3, R_CPU, OFF_PSTATE);
}

static void emit_epilogue(em_t* em, int epi_lbl) {
	em_bind(em, epi_lbl);
        o_str_x(em, R_PC, R_CPU, OFF_PC);
	emit_flags_sync(em);
	/* x0 = ((uint64_t)w28 << 32) | reason(w2) */
	em_put(em, enc_bitfield(1, 2, 1, 32, 31, R_BUDGET, 0));
	o_orrreg(em, 0, 0, 2);
	em_put(em, enc_pair(2, 2, 1, 2, 22, 31, 21));  /* ldp x21,x22,[sp,#16] */
	em_put(em, enc_pair(2, 2, 1, 4, 24, 31, 23));  /* ldp x23,x24,[sp,#32] */
	em_put(em, enc_pair(2, 2, 1, 6, 26, 31, 25));  /* ldp x25,x26,[sp,#48] */
	em_put(em, enc_pair(2, 2, 1, 8, 28, 31, 27));  /* ldp x27,x28,[sp,#64] */
	em_put(em, enc_pair(2, 2, 1, 10, 30, 31, 29)); /* ldp x29,x30,[sp,#80] */
	em_put(em, enc_pair(2, 1, 1, 12, 20, 31, 19)); /* ldp x19,x20,[sp],#96 */
	em_put(em, 0xD65F03C0u); /* ret */
}

/* ---- instruction translation ----------------------------------------- */

typedef struct {
	em_t* em;
	jit_stub_t* st;
	int* nst;
	int epi;
	int insn_idx;
} tr_ctx_t;

static int64_t jit_sext(uint64_t v, int bits) {
	uint64_t sign = 1ULL << (bits - 1);
	uint64_t m = (bits >= 64) ? ~0ULL : ((1ULL << bits) - 1);
	v &= m;
	if(v & sign)
		v |= ~m;
	return (int64_t)v;
}

static int mk_stub(tr_ctx_t* t, int kind, uint64_t target, int executed) {
	if(*t->nst >= JIT_MAX_STUBS) {
		t->em->oom = 1;
		return 0;
	}
	jit_stub_t* s = &t->st[(*t->nst)++];
	s->kind = kind;
	s->target = target;
	s->executed = executed;
	s->lbl = em_lbl(t->em);
	return s->lbl;
}

static void em_msr_nzcv(em_t* em) {
	em_put(em, 0xD51B4214u); /* msr nzcv, x20 */
}
static void em_mrs_nzcv(em_t* em) {
	em_put(em, 0xD53B4214u); /* mrs x20, nzcv */
}
static void emit_guest_wb(em_t* em, int rn, int64_t off) {
	g_load_rsp(em, 1, rn);
	if(off > 0)
		o_addi(em, 1, 1, (unsigned)off);
	else if(off < 0)
		o_subi(em, 1, 1, (unsigned)(-off));
	g_store_rsp(em, 1, rn);
}

static int tr_dp_imm(tr_ctx_t* t, uint32_t insn, uint64_t pc) {
	em_t* em = t->em;
	int sf = (int)((insn >> 31) & 1u);
	uint32_t b = (insn >> 24) & 0x1Fu;
	int rd = (int)(insn & 31u);
	int rn = (int)((insn >> 5) & 31u);
	if(b == 0x10u) { /* ADR / ADRP */
		int op = (int)((insn >> 31) & 1u);
		uint64_t immlo = (insn >> 29) & 3u;
		uint64_t immhi = (insn >> 5) & 0x7FFFFu;
		int64_t imm = jit_sext((immhi << 2) | immlo, 21);
		uint64_t base = op ? (pc & ~0xFFFULL) : pc;
		uint64_t val = op ? (base + ((uint64_t)imm << 12)) :
			(base + (uint64_t)imm);
		o_mov_imm(em, 10, val);
		g_store_x(em, 10, rd);
		return 0;
	}
	if(b == 0x11u) { /* add/sub immediate */
		int S = (int)((insn >> 29) & 1u);
		if(((insn >> 22) & 3u) > 1u)
			return -1;
		g_load_rsp(em, 0, rn);
		em_put(em, (insn & ~0x3FFu) | 2u);
		if(S)
			em_mrs_nzcv(em);
		if(rd == 31) {
			if(!S)
				g_store_sp(em, 2);
		} else
			g_store_x(em, 2, rd);
		return 0;
	}
	if(b == 0x12u && ((insn >> 23) & 1u) == 0) { /* logical immediate */
		int opc = (int)((insn >> 29) & 3u);
		uint32_t N = (insn >> 22) & 1u;
		uint32_t imms = (insn >> 10) & 0x3Fu;
		uint32_t x = (N << 6) | (~imms & 0x3Fu);
		int len = 0;
		for(int i = 6; i >= 0; i--) {
			if((x >> i) & 1u) {
				len = i;
				break;
			}
		}
		if(len < 1 || (1u << len) > (unsigned)(sf ? 64 : 32))
			return -1;
		g_load_x(em, 0, rn);
		em_put(em, (insn & ~0x3FFu) | 2u);
		if(opc == 3)
			em_mrs_nzcv(em);
		g_store_x(em, 2, rd);
		return 0;
	}
	if(b == 0x12u && ((insn >> 23) & 1u) != 0) { /* MOVN/MOVZ/MOVK */
		int opc = (int)((insn >> 29) & 3u);
		unsigned shift = (unsigned)((insn >> 21) & 3u) * 16u;
		if(shift >= (unsigned)(sf ? 64 : 32) || opc == 1)
			return -1;
		if(opc == 3)
			g_load_x(em, 2, rd);
		em_put(em, (insn & ~0x1Fu) | 2u);
		g_store_x(em, 2, rd);
		return 0;
	}
	if(b == 0x13u && ((insn >> 23) & 1u) == 0) { /* bitfield */
		int opc = (int)((insn >> 29) & 3u);
		uint32_t N = (insn >> 22) & 1u;
		if((int)N != sf || opc == 3)
			return -1;
		if(opc == 1)
			g_load_x(em, 2, rd);
		g_load_x(em, 0, rn);
		em_put(em, (insn & ~0x3FFu) | 2u);
		g_store_x(em, 2, rd);
		return 0;
	}
	if(b == 0x13u && ((insn >> 23) & 1u) != 0) { /* extract */
		uint32_t N = (insn >> 22) & 1u;
		unsigned lsb = (insn >> 10) & 0x3Fu;
		if((int)N != sf || ((insn >> 21) & 1u) != 0 ||
				((insn >> 29) & 3u) != 0u ||
				(!sf && lsb >= 32u))
			return -1;
		int rm = (int)((insn >> 16) & 31u);
		g_load_x(em, 0, rn);
		g_load_x(em, 1, rm);
		em_put(em, (insn & ~0x001F03FFu) | (1u << 16) | 2u);
		g_store_x(em, 2, rd);
		return 0;
	}
	return -1;
}

static int tr_dp_reg(tr_ctx_t* t, uint32_t insn, uint64_t pc) {
	em_t* em = t->em;
	int sf = (int)((insn >> 31) & 1u);
	uint32_t b = (insn >> 24) & 0x1Fu;
	int rd = (int)(insn & 31u);
	(void)pc;
	if(b == 0x0Au) { /* logical shifted register */
		int opc = (int)((insn >> 29) & 3u);
		int rm = (int)((insn >> 16) & 31u);
		unsigned imm6 = (insn >> 10) & 0x3Fu;
		int rn = (int)((insn >> 5) & 31u);
		if(!sf && (imm6 & 32u))
			return -1;
		g_load_x(em, 0, rn);
		g_load_x(em, 1, rm);
		em_put(em, (insn & ~0x001F03FFu) | (1u << 16) | 2u);
		if(opc == 3)
			em_mrs_nzcv(em);
		g_store_x(em, 2, rd);
		return 0;
	}
	if(b == 0x0Bu) { /* add/sub shifted or extended register */
		int S = (int)((insn >> 29) & 1u);
		int bit21 = (int)((insn >> 21) & 1u);
		int rm = (int)((insn >> 16) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		if(bit21 == 0) {
			unsigned imm6 = (insn >> 10) & 0x3Fu;
			if(!sf && (imm6 & 32u))
				return -1;
			g_load_x(em, 0, rn);
			g_load_x(em, 1, rm);
		} else {
			unsigned imm3 = (insn >> 10) & 7u;
			if(imm3 > 4u)
				return -1;
			g_load_rsp(em, 0, rn);
			g_load_x(em, 1, rm);
		}
		em_put(em, (insn & ~0x001F03FFu) | (1u << 16) | 2u);
		if(S)
			em_mrs_nzcv(em);
		if(bit21 && rd == 31) {
			if(!S)
				g_store_sp(em, 2);
		} else
			g_store_x(em, 2, rd);
		return 0;
	}
	if(b == 0x1Au) {
		if((insn & 0x1FE0FC00u) == 0x1A000000u) { /* adc/sbc */
			int S = (int)((insn >> 29) & 1u);
			int rm = (int)((insn >> 16) & 31u);
			int rn = (int)((insn >> 5) & 31u);
			g_load_x(em, 0, rn);
			g_load_x(em, 1, rm);
			em_msr_nzcv(em);
			em_put(em, (insn & ~0x001F03FFu) | (1u << 16) | 2u);
			if(S)
				em_mrs_nzcv(em);
			g_store_x(em, 2, rd);
			return 0;
		}
		if((insn & 0x1FE00000u) == 0x1A800000u) { /* csel family */
			int S = (int)((insn >> 29) & 1u);
			int rm = (int)((insn >> 16) & 31u);
			int rn = (int)((insn >> 5) & 31u);
			int o2 = (int)((insn >> 10) & 3u);
			if(S != 0 || (o2 & 2) != 0)
				return -1;
			g_load_x(em, 0, rn);
			g_load_x(em, 1, rm);
			em_msr_nzcv(em);
			em_put(em, (insn & ~0x001F03FFu) | (1u << 16) | 2u);
			g_store_x(em, 2, rd);
			return 0;
		}
		if((insn & 0x1FE00400u) == 0x1A400000u) { /* ccmp/ccmn */
			int S = (int)((insn >> 29) & 1u);
			int is_imm = (int)((insn >> 11) & 1u);
			int rn = (int)((insn >> 5) & 31u);
			if(S != 1 || ((insn >> 4) & 1u) != 0)
				return -1;
			em_msr_nzcv(em);
			if(is_imm) {
				g_load_x(em, 0, rn);
				em_put(em, insn & ~(0x1Fu << 5));
			} else {
				int rm = (int)((insn >> 16) & 31u);
				g_load_x(em, 0, rn);
				g_load_x(em, 1, rm);
				em_put(em, (insn &
					~((0x1Fu << 5) | (0x1Fu << 16))) |
					(1u << 16));
			}
			em_mrs_nzcv(em);
			return 0;
		}
		if((insn & 0x5FE00000u) == 0x1AC00000u) { /* dp2 */
			int rm = (int)((insn >> 16) & 31u);
			int opcode = (int)((insn >> 10) & 0x3Fu);
			int rn = (int)((insn >> 5) & 31u);
			if(opcode != 2 && opcode != 3 && opcode != 8 &&
					opcode != 9 && opcode != 10 &&
					opcode != 11)
				return -1;
			g_load_x(em, 0, rn);
			g_load_x(em, 1, rm);
			em_put(em, (insn & ~0x001F03FFu) |
				(1u << 16) | 2u);
			g_store_x(em, 2, rd);
			return 0;
		}
		if((insn & 0x5FE00000u) == 0x5AC00000u) { /* dp1 */
			int opcode = (int)((insn >> 10) & 0x3Fu);
			int rn = (int)((insn >> 5) & 31u);
			if(opcode > 5)
				return -1;
			g_load_x(em, 0, rn);
			em_put(em, (insn & ~0x3FFu) | 2u);
			g_store_x(em, 2, rd);
			return 0;
		}
		return -1;
	}
	if(b == 0x1Bu) {
		if((insn & 0x1F000000u) != 0x1B000000u)
			return -1;
		int op31 = (int)((insn >> 21) & 7u);
		int rm = (int)((insn >> 16) & 31u);
		int o0 = (int)((insn >> 15) & 1u);
		int ra = (int)((insn >> 10) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		int highmul = 0;
		if(op31 != 0) {
			if(!sf)
				return -1;
			if(op31 == 1 || op31 == 5) {
				/* smaddl/umaddl */
			} else if(op31 == 2 || op31 == 6) {
				if(o0 != 0 || ra != 31)
					return -1;
				highmul = 1;
			} else
				return -1;
		}
		g_load_x(em, 0, rn);
		g_load_x(em, 1, rm);
		if(highmul) {
			/* keep Ra field (must be 31) as encoded */
			em_put(em, (insn & ~0x001F03FFu) | (1u << 16) | 2u);
		} else {
			g_load_x(em, 3, ra);
			em_put(em, (insn & ~0x001F7FFFu) | (1u << 16) |
				(3u << 10) | 2u);
		}
		g_store_x(em, 2, rd);
		return 0;
	}
	return -1;
}

static int tr_branch(tr_ctx_t* t, uint32_t insn, uint64_t pc) {
	em_t* em = t->em;
	if((insn & 0x7C000000u) == 0x14000000u) { /* B / BL */
		int link = (int)((insn >> 31) & 1u);
		int64_t imm = jit_sext(insn & 0x3FFFFFFu, 26) << 2;
		uint64_t target = pc + (uint64_t)imm;
		if(link) {
			o_mov_imm(em, 10, pc + 4);
			g_store_x(em, 10, 30);
		}
		int lbl = mk_stub(t, ST_BR_CONST, target,
			t->insn_idx + 1);
		e_b(em, lbl);
		return 1;
	}
	if(((insn >> 24) & 0xFFu) == 0x54u) { /* B.cond */
		if(((insn >> 4) & 1u) != 0)
			return -1;
		int cond = (int)(insn & 0xFu);
		int64_t imm = jit_sext((insn >> 5) & 0x7FFFFu, 19) << 2;
		uint64_t target = pc + (uint64_t)imm;
		em_msr_nzcv(em);
		if(cond <= 13) {
			int lbl = mk_stub(t, ST_BR_CONST, target,
				t->insn_idx + 1);
			e_bcond(em, cond, lbl);
		} else if(cond == 14) {
			int lbl = mk_stub(t, ST_BR_CONST, target,
				t->insn_idx + 1);
			e_b(em, lbl);
		}
		return 0;
	}
	if((insn & 0x7E000000u) == 0x34000000u) { /* CBZ/CBNZ */
		int op = (int)((insn >> 24) & 1u);
		int cb_sf = (int)((insn >> 31) & 1u);
		uint64_t imm = (uint64_t)jit_sext((insn >> 5) & 0x7FFFFu, 19)
			<< 2;
		int rt = (int)(insn & 31u);
		int lbl = mk_stub(t, ST_BR_CONST, pc + imm, t->insn_idx + 1);
		g_load_x(em, 10, rt);
		e_cbz(em, 10, cb_sf, op, lbl);
		return 0;
	}
	if((insn & 0x7E000000u) == 0x36000000u) { /* TBZ/TBNZ */
		int op = (int)((insn >> 24) & 1u);
		int bitpos = (int)((((insn >> 31) & 1u) << 5) |
			((insn >> 19) & 0x1Fu));
		uint64_t imm = (uint64_t)jit_sext((insn >> 5) & 0x3FFFu, 14)
			<< 2;
		int rt = (int)(insn & 31u);
		int lbl = mk_stub(t, ST_BR_CONST, pc + imm, t->insn_idx + 1);
		g_load_x(em, 10, rt);
		e_tbz(em, 10, bitpos, op, lbl);
		return 0;
	}
	if(insn == 0xD69F03E0u) { /* ERET */
		int lbl = mk_stub(t, ST_EXIT, 0, t->insn_idx + 1);
		o_ldr_x(em, 10, R_CPU, OFF_ELR);
		o_ldr_w(em, 11, R_CPU, OFF_SPSR);
		o_mov(em, R_PC, 10);
		em_put(em, enc_ldst_uoff(2, 0,
			(unsigned)(EXCL_LO >> 2), R_EXCL, 31));
		o_andi(em, R_NZCV, 11, 0xF0000000u, 0);
		o_str_w(em, 11, R_CPU, OFF_PSTATE);
		e_b(em, lbl);
		return 1;
	}
	if((insn & 0xFE000000u) == 0xD6000000u) { /* BR/BLR/RET */
		uint32_t opc = (insn >> 21) & 7u;
		if(((insn >> 16) & 0x1Fu) != 0x1Fu ||
				((insn >> 10) & 0x3Fu) != 0 ||
				(insn & 0x1Fu) != 0)
			return -1;
		int rn = (int)((insn >> 5) & 31u);
		if(opc == 0) { /* BR */
			g_load_x(em, R_PC, rn);
			int lbl = mk_stub(t, ST_BR_REG, 0,
				t->insn_idx + 1);
			e_b(em, lbl);
			return 1;
		}
		if(opc == 1) { /* BLR */
			g_load_x(em, R_PC, rn);
			o_mov_imm(em, 10, pc + 4);
			g_store_x(em, 10, 30);
			int lbl = mk_stub(t, ST_BR_REG, 0,
				t->insn_idx + 1);
			e_b(em, lbl);
			return 1;
		}
		if(opc == 2) { /* RET */
			g_load_x(em, R_PC, rn);
			int lbl = mk_stub(t, ST_BR_REG, 0,
				t->insn_idx + 1);
			e_b(em, lbl);
			return 1;
		}
		return -1;
	}
	if((insn & 0xFFC00000u) == 0xD5000000u) {
		int L = (int)((insn >> 21) & 1u);
		uint32_t sop0 = (insn >> 19) & 3u;
		uint32_t op1 = (insn >> 16) & 7u;
		uint32_t crn = (insn >> 12) & 0xFu;
		uint32_t crm = (insn >> 8) & 0xFu;
		uint32_t op2 = (insn >> 5) & 7u;
		int rt = (int)(insn & 31u);
		if(sop0 == 0 && op1 == 3 && crn == 2) { /* hints */
			if(op2 == 3) { /* WFI: flag wait and exit block */
				int lbl = mk_stub(t, ST_EXIT, 0,
					t->insn_idx + 1);
				o_movz(em, 10, 1, 0);
				o_str_w(em, 10, R_EXCL, WFI_LO);
				o_mov_imm(em, R_PC, pc + 4);
				e_b(em, lbl);
				return 1;
			}
			return 0;
		}
		if(sop0 == 0 && op1 == 3 && crn == 3) { /* barriers/CLREX */
			if(crm == 2 && op2 == 7) {
				o_mov(em, 10, 31);
				em_put(em, enc_ldst_uoff(2, 0,
					(unsigned)(EXCL_LO >> 2), R_EXCL, 10));
			}
			return 0;
		}
		if(sop0 == 0 && op1 == 3 && crn == 4 && L == 0 && rt == 31 &&
				(op2 == 6 || op2 == 7)) {
			uint32_t bits = crm << 6;
			o_ldr_w(em, 10, R_CPU, OFF_PSTATE);
			if(bits != 0) {
				o_mov_imm(em, 11, bits);
				if(op2 == 6) {
					em_put(em, enc_logical_sreg(0, 1, 0,
						0, 11, 0, 10, 10));
				} else {
					/* mvn w11,w11 : orn w11,wzr,w11 */
					em_put(em, enc_logical_sreg(0, 1, 0,
						1, 11, 0, 31, 11));
					em_put(em, enc_logical_sreg(0, 0, 0,
						0, 11, 0, 10, 10));
				}
			}
			o_str_w(em, 10, R_CPU, OFF_PSTATE);
			return 0;
		}
		if(sop0 == 1) { /* SYS: cache/TLB maintenance */
			if((insn & 0xFFFFFFE0u) == 0xD50B7420u) {
				/* DC ZVA: zero the 64-byte block containing VA.
				 * Aligned VA never crosses a page; faults / MMIO /
				 * active exclusive monitor use the interpreter. */
				int slow = mk_stub(t, ST_INTERP, 0,
					t->insn_idx);
				g_load_x(em, 0, rt);
				o_andi(em, 0, 0, ~63ULL, 1);
				emit_helper_call(em, helper_variant(1), 5);
				e_cbz(em, 7, 1, 0, slow);
				for(int i = 0; i < 4; i++)
					em_put(em, enc_pair(2, 2, 0, i * 2,
						31, 7, 31));
				return 0;
			}
			if(crn == 8) { /* TLBI */
				o_mov(em, 0, R_CPU);
				emit_call_abs(em, (uint64_t)(uintptr_t)
					cpu_flush_tlb);
				return 0;
			}
			if(crn == 7 && crm == 5) { /* IC IVAU / IALLU */
				if(op2 == 1) {
					int lbl = mk_stub(t, ST_EXIT, 0,
						t->insn_idx + 1);
					g_load_x(em, 1, rt);
					o_mov(em, 0, R_CPU);
					emit_call_abs(em, (uint64_t)
						(uintptr_t)jit_invalidate_page);
					o_mov_imm(em, R_PC, pc + 4);
					e_b(em, lbl);
					return 1;
				}
				return 0;
			}
			return 0;
		}
		/* MRS/MSR of scalar system registers that do not affect
		 * translation, exception state or the active SP slot can be
		 * handled inline; everything else stays with the
		 * interpreter. */
		if(sop0 == 2 || sop0 == 3) {
			int doff = -1;
			int mode = 0; /* 1 = DAIF bits, 2 = NZCV, 3 = SPSel */
			if(op1 == 0 && crn == 4 && crm == 0 && op2 == 0)
				doff = OFF_SPSR;
			else if(op1 == 0 && crn == 4 && crm == 0 && op2 == 1)
				doff = OFF_ELR;
			else if(op1 == 0 && crn == 4 && crm == 1 && op2 == 0)
				doff = OFF_SP0;
			else if(op1 == 0 && crn == 4 && crm == 1 && op2 == 1)
				doff = OFF_SP1;
			else if(op1 == 0 && crn == 13 && crm == 0 && op2 == 4)
				doff = OFF_TPIDR1;
			else if(op1 == 3 && crn == 13 && crm == 0 && op2 == 2)
				doff = OFF_TPIDR0;
			else if(op1 == 3 && crn == 13 && crm == 0 && op2 == 3)
				doff = OFF_TPIDRRO;
			else if(op1 == 0 && crn == 4 && crm == 2 && op2 == 0)
				mode = 3;
			else if(op1 == 3 && crn == 4 && crm == 2 && op2 == 0)
				mode = 2;
			else if(op1 == 3 && crn == 4 && crm == 2 && op2 == 1)
				mode = 1;
			if(L) {
				if(doff < 0 && mode == 0) {
					/* Other scalar system register:
					 * call helper (pure read). */
					o_mov(em, 0, R_CPU);
					o_mov_imm(em, 1, insn);
					emit_call_abs(em,
						(uint64_t)(uintptr_t)
						cpu_jit_mrs);
					if(rt != 31)
						g_store_x(em, 0, rt);
					return 0;
				}
				if(mode == 0) {
					o_ldr_x(em, 10, R_CPU, doff);
				} else if(mode == 1) {
					o_ldr_w(em, 10, R_CPU, OFF_PSTATE);
					o_andi(em, 10, 10, 0x3C0, 0);
				} else if(mode == 2) {
					o_mov(em, 10, R_NZCV);
				} else {
					o_ldr_w(em, 10, R_CPU, OFF_PSTATE);
					o_andi(em, 10, 10, 1, 0);
				}
				if(rt != 31)
					g_store_x(em, 10, rt);
				return 0;
			}
			/* MSR register form.  Writing SPSel is left to
			 * the interpreter. */
			if(mode == 3)
				return -1;
			if(doff < 0 && mode == 0)
				return -1;
			g_load_x(em, 11, rt);
			if(mode == 0) {
				o_str_x(em, 11, R_CPU, doff);
			} else if(mode == 2) {
				o_andi(em, 11, 11, 0xF0000000u, 0);
				o_mov(em, R_NZCV, 11);
			} else {
				o_ldr_w(em, 10, R_CPU, OFF_PSTATE);
				o_andi(em, 11, 11, 0x3C0, 0);
				o_mov_imm(em, 12, 0x3C0);
				em_put(em, enc_logical_sreg(0, 0, 0, 1, 12,
					0, 10, 10)); /* bic w10,w10,w12 */
				em_put(em, enc_logical_sreg(0, 1, 0, 0, 11,
					0, 10, 10)); /* orr w10,w10,w11 */
				o_str_w(em, 10, R_CPU, OFF_PSTATE);
			}
			return 0;
		}
		return -1;
	}
	return -1;
}

/* SIMD&FP load/store single structure: mirrors exec_vec_ldst_single. */
static int tr_ldst_vec_single(tr_ctx_t* t, uint32_t insn) {
	em_t* em = t->em;
	int size = (int)((insn >> 30) & 3u);
	int opc = (int)((insn >> 22) & 3u);
	int rt = (int)(insn & 31u);
	int rn = (int)((insn >> 5) & 31u);
	unsigned bytes;
	if(opc == 2 || opc == 3) {
		if(size != 0)
			return -1;
		bytes = 16u;
	} else {
		bytes = 1u << (unsigned)size;
	}
	int load = (opc == 1 || opc == 3);
	uint32_t b25_24 = (insn >> 24) & 3u;
	int reg_off = 0;
	int rm = 0, option = 0, S = 0;
	if(b25_24 == 0u && ((insn >> 21) & 1u) != 0) {
		if(((insn >> 10) & 3u) != 2u)
			return -1;
		rm = (int)((insn >> 16) & 31u);
		option = (int)((insn >> 13) & 7u);
		S = (int)((insn >> 12) & 1u);
		if(option != 2 && option != 3 && option != 6 && option != 7)
			return -1;
		reg_off = 1;
	} else if(b25_24 != 1u && b25_24 != 0u) {
		return -1;
	}
	int slow = mk_stub(t, ST_INTERP, 0, t->insn_idx);
	int wb = 0;
	int64_t wb_off = 0;
	if(b25_24 == 1u) {
		unsigned imm12 = (insn >> 10) & 0xFFFu;
		unsigned off = imm12 * bytes;
		g_load_rsp(em, 0, rn);
		if(off != 0) {
			o_mov_imm(em, 1, off);
			o_addreg(em, 0, 0, 1);
		}
	} else if(reg_off) {
		unsigned scale = (bytes == 16u) ? 4u : (unsigned)size;
		g_load_rsp(em, 0, rn);
		g_load_x(em, 1, rm);
		if(option == 2)
			o_uxtw(em, 1, 1);
		else if(option == 6)
			o_sxtw(em, 1, 1);
		if(S)
			o_lsl_imm(em, 1, 1, (int)scale);
		o_addreg(em, 0, 0, 1);
	} else {
		int mode = (int)((insn >> 10) & 3u);
		int64_t imm9 = jit_sext((insn >> 12) & 0x1FFu, 9);
		g_load_rsp(em, 0, rn);
		if(mode != 1 && imm9 != 0) {
			if(imm9 > 0)
				o_addi(em, 0, 0, (unsigned)imm9);
			else
				o_subi(em, 0, 0, (unsigned)(-imm9));
		}
		if(mode == 1 || mode == 3) {
			wb = 1;
			wb_off = imm9;
		}
	}
	if(load)
		emit_vec_ld(em, bytes, rt, slow);
	else
		emit_vec_st(em, bytes, rt, slow);
	if(wb)
		emit_guest_wb(em, rn, wb_off);
	return 0;
}

static int tr_ldst(tr_ctx_t* t, uint32_t insn, uint64_t pc) {
	em_t* em = t->em;
	uint32_t bits29_27 = (insn >> 27) & 7u;
	if(((insn >> 24) & 0x3Fu) == 0x08u) {
		int o2 = (int)((insn >> 23) & 1u);
		int L = (int)((insn >> 22) & 1u);
		int o1 = (int)((insn >> 21) & 1u);
		int size = (int)((insn >> 30) & 3u);
		int rn = (int)((insn >> 5) & 31u);
		int rt = (int)(insn & 31u);
		if(o2 == 1 && o1 == 0) { /* LDAR/STLR: ordered access */
			int slow = mk_stub(t, ST_INTERP, 0, t->insn_idx);
			g_load_x(em, 0, rn);
			if(L) {
				emit_mem_load(em, size, 1, 10, slow);
				g_store_x(em, 10, rt);
			} else {
				g_load_x(em, 10, rt);
				emit_mem_store(em, size, 10, slow);
			}
			return 0;
		}
		if(o2 == 0 && o1 == 0) { /* LDXR/STXR family */
			int slow = mk_stub(t, ST_INTERP, 0, t->insn_idx);
			o_mov(em, 0, R_CPU);
			o_mov_imm(em, 1, insn);
			emit_call_abs(em, (uint64_t)(uintptr_t)cpu_jit_excl);
			e_cbz(em, 0, 0, 1, slow); /* fallback -> interp */
			return 0;
		}
		return -1; /* pair exclusive */
	}
	if(bits29_27 == 3u) { /* load literal */
		if(((insn >> 24) & 3u) != 0)
			return -1;
		int opc = (int)((insn >> 30) & 3u);
		int rt = (int)(insn & 31u);
		if(((insn >> 26) & 1u) != 0) { /* SIMD&FP literal */
			unsigned bytes;
			if(opc == 0)
				bytes = 4u;
			else if(opc == 1)
				bytes = 8u;
			else if(opc == 2)
				bytes = 16u;
			else
				return -1;
			int64_t imm = jit_sext((insn >> 5) & 0x7FFFFu, 19)
				<< 2;
			int slow = mk_stub(t, ST_INTERP, 0, t->insn_idx);
			o_mov_imm(em, 0, pc + (uint64_t)imm);
			emit_vec_ld(em, bytes, rt, slow);
			return 0;
		}
		if(opc == 3)
			return 0; /* PRFM */
		int64_t imm = jit_sext((insn >> 5) & 0x7FFFFu, 19) << 2;
		uint64_t addr = pc + (uint64_t)imm;
		int slow = mk_stub(t, ST_INTERP, 0, t->insn_idx);
		o_mov_imm(em, 0, addr);
		int ld_size = (opc == 1) ? 3 : 2;
		int ld_opc = (opc == 2) ? 2 : 1;
		emit_mem_load(em, ld_size, ld_opc, 10, slow);
		g_store_x(em, 10, rt);
		return 0;
	}
	if(bits29_27 == 5u) { /* pair */
		int opc = (int)((insn >> 30) & 3u);
		if(opc == 3 || ((insn >> 25) & 1u) != 0)
			return -1;
		int V = (int)((insn >> 26) & 1u);
		int mode = (int)((insn >> 23) & 3u);
		int L = (int)((insn >> 22) & 1u);
		if(!V && !L && opc == 1)
			return -1;
		int64_t imm7 = jit_sext((insn >> 15) & 0x7Fu, 7);
		int rt2 = (int)((insn >> 10) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		int rt = (int)(insn & 31u);
		unsigned esize;
		if(V)
			esize = (opc == 0) ? 4u : (opc == 1) ? 8u : 16u;
		else
			esize = (opc == 2) ? 8u : 4u;
		int64_t off = imm7 * (int64_t)esize;
		g_load_rsp(em, 0, rn);
		if(mode != 1 && off != 0) {
			if(off > 0)
				o_addi(em, 0, 0, (unsigned)off);
			else
				o_subi(em, 0, 0, (unsigned)(-off));
		}
		int slow = mk_stub(t, ST_INTERP, 0, t->insn_idx);
		if(V) {
			if(L) {
				emit_vec_ld(em, esize, rt, slow);
				o_addi(em, 0, 0, esize);
				emit_vec_ld(em, esize, rt2, slow);
			} else {
				emit_vec_st(em, esize, rt, slow);
				o_addi(em, 0, 0, esize);
				emit_vec_st(em, esize, rt2, slow);
			}
		} else if(L) {
			int ld_size = (opc == 2) ? 3 : 2;
			int ld_opc = (opc == 1) ? 2 : 1;
			emit_mem_load(em, ld_size, ld_opc, 10, slow);
			o_addi(em, 0, 0, esize);
			emit_mem_load(em, ld_size, ld_opc, 11, slow);
			g_store_x(em, 10, rt);
			g_store_x(em, 11, rt2);
		} else {
			int st_size = (opc == 2) ? 3 : 2;
			g_load_x(em, 10, rt);
			g_load_x(em, 11, rt2);
			emit_mem_store(em, st_size, 10, slow);
			o_addi(em, 0, 0, esize);
			emit_mem_store(em, st_size, 11, slow);
		}
		if(mode == 1 || mode == 3)
			emit_guest_wb(em, rn, off);
		return 0;
	}
	if(bits29_27 == 7u) {
		int size = (int)((insn >> 30) & 3u);
		int V = (int)((insn >> 26) & 1u);
		if(V)
			return tr_ldst_vec_single(t, insn);
		int opc = (int)((insn >> 22) & 3u);
		int rt = (int)(insn & 31u);
		int rn = (int)((insn >> 5) & 31u);
		unsigned bytes = 1u << size;
		if(size == 3 && opc == 2)
			return 0; /* PRFM */
		if((size == 3 && opc == 3) || (size == 2 && opc == 3))
			return -1;
		int is_store = (opc == 0);
		int ld_opc = 0;
		if(!is_store) {
			ld_opc = host_load_opc(size, opc);
			if(ld_opc < 0)
				return -1;
		}
		uint32_t b25_24 = (insn >> 24) & 3u;
		int slow = mk_stub(t, ST_INTERP, 0, t->insn_idx);
		int wb = 0;
		int64_t wb_off = 0;
		if(b25_24 == 1u) { /* unsigned immediate offset */
			unsigned imm12 = (insn >> 10) & 0xFFFu;
			unsigned off = imm12 * bytes;
			g_load_rsp(em, 0, rn);
			if(off != 0) {
				o_movz(em, 1, (int)(off & 0xFFFF), 0);
				o_addreg(em, 0, 0, 1);
			}
		} else if(b25_24 == 0u) {
			if(((insn >> 21) & 1u) != 0) { /* register offset */
				if(((insn >> 10) & 3u) != 2u)
					return -1;
				int rm = (int)((insn >> 16) & 31u);
				int option = (int)((insn >> 13) & 7u);
				int S = (int)((insn >> 12) & 1u);
				if(option != 2 && option != 3 &&
						option != 6 && option != 7)
					return -1;
				g_load_rsp(em, 0, rn);
				g_load_x(em, 1, rm);
				if(option == 2)
					o_uxtw(em, 1, 1);
				else if(option == 6)
					o_sxtw(em, 1, 1);
				if(S)
					o_lsl_imm(em, 1, 1, size);
				o_addreg(em, 0, 0, 1);
			} else {
				int mode = (int)((insn >> 10) & 3u);
				int64_t imm9 = jit_sext((insn >> 12) & 0x1FFu, 9);
				g_load_rsp(em, 0, rn);
				if(mode != 1 && imm9 != 0) {
					if(imm9 > 0)
						o_addi(em, 0, 0,
							(unsigned)imm9);
					else
						o_subi(em, 0, 0,
							(unsigned)(-imm9));
				}
				if(mode == 1 || mode == 3) {
					wb = 1;
					wb_off = imm9;
				}
			}
		} else
			return -1;
		if(is_store) {
			g_load_x(em, 10, rt);
			emit_mem_store(em, size, 10, slow);
		} else {
			emit_mem_load(em, size, ld_opc, 10, slow);
			g_store_x(em, 10, rt);
		}
		if(wb)
			emit_guest_wb(em, rn, wb_off);
		return 0;
	}
	return -1;
}

/* ---- SIMD / FP translation ------------------------------------------- */

static unsigned jit_v_esize_log2(uint32_t imm5) {
	if(imm5 == 0)
		return 0xffu;
	unsigned l = 0;
	while((imm5 & (1u << l)) == 0)
		l++;
	if(l > 3u)
		return 0xffu;
	return l;
}

static uint32_t simd_r2(uint32_t insn, int vd, int vn) {
	return (insn & ~(0x1Fu | (0x1Fu << 5))) |
		((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31);
}

static uint32_t simd_r3(uint32_t insn, int vd, int vn, int vm) {
	return (insn & ~(0x1Fu | (0x1Fu << 5) | (0x1Fu << 16))) |
		((uint32_t)(vm & 31) << 16) |
		((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31);
}

static void v_ld(em_t* em, int hv, int gv) {
	o_ldr_q(em, hv, R_CPU, OFF_V + gv * 16);
}

static void v_st(em_t* em, int hv, int gv) {
	o_str_q(em, hv, R_CPU, OFF_V + gv * 16);
}

/*
 * Native translation of guest AArch64 SIMD vector instructions (both host
 * and guest are AArch64, so valid encodings execute directly on the host
 * with register operands remapped).  Only encodings whose host semantics
 * are exactly the interpreter's are translated; everything else returns -1
 * so the interpreter runs the instruction.  All validation is done before
 * any code is emitted (a -1 return must leave the emitter untouched).
 */
static int tr_fp_simd(tr_ctx_t* t, uint32_t insn, uint64_t pc) {
	em_t* em = t->em;
	int rd = (int)(insn & 31u);
	int rn = (int)((insn >> 5) & 31u);
	(void)pc;

	/* scalar FP <-> general register moves (used as bit moves) */
	switch(insn & 0xFFFFFC00u) {
	case 0x1E260000u: /* FMOV Wd, Sn */
		o_ldr_w(em, 10, R_CPU, OFF_V + rn * 16);
		g_store_x(em, 10, rd);
		return 0;
	case 0x9E660000u: /* FMOV Xd, Dn */
		o_ldr_x(em, 10, R_CPU, OFF_V + rn * 16);
		g_store_x(em, 10, rd);
		return 0;
	case 0x9EAF0000u: /* FMOV Vd.D[1], Xn */
		g_load_x(em, 10, rn);
		o_str_x(em, 10, R_CPU, OFF_V + rd * 16 + 8);
		return 0;
	case 0x9EAE0000u: /* FMOV Xd, Vn.D[1] */
		o_ldr_x(em, 10, R_CPU, OFF_V + rn * 16 + 8);
		g_store_x(em, 10, rd);
		return 0;
	case 0x1E270000u: /* FMOV Sd, Wn */
		g_load_x(em, 10, rn);
		o_uxtw(em, 10, 10);
		o_str_x(em, 10, R_CPU, OFF_V + rd * 16);
		o_str_x(em, 31, R_CPU, OFF_V + rd * 16 + 8);
		return 0;
	case 0x9E670000u: /* FMOV Dd, Xn */
		g_load_x(em, 10, rn);
		o_str_x(em, 10, R_CPU, OFF_V + rd * 16);
		o_str_x(em, 31, R_CPU, OFF_V + rd * 16 + 8);
		return 0;
	case 0x1E204000u: /* FMOV Sd, Sn */
		o_ldr_w(em, 10, R_CPU, OFF_V + rn * 16);
		o_str_x(em, 10, R_CPU, OFF_V + rd * 16);
		o_str_x(em, 31, R_CPU, OFF_V + rd * 16 + 8);
		return 0;
	case 0x1E604000u: /* FMOV Dd, Dn */
		o_ldr_x(em, 10, R_CPU, OFF_V + rn * 16);
		o_str_x(em, 10, R_CPU, OFF_V + rd * 16);
		o_str_x(em, 31, R_CPU, OFF_V + rd * 16 + 8);
		return 0;
	default:
		break;
	}

	/* scalar FP arithmetic/conversion: interpreter handles with its exact
	 * rounding; all such encodings have bit 28 set. */
	if(insn & 0x10000000u)
		return -1;
	int Q = (int)((insn >> 30) & 1u);

	/* modified immediate: MOVI/MVNI */
	if((insn & 0x9FF80C00u) == 0x0F000400u) {
		int cmode = (int)((insn >> 12) & 0xFu);
		switch(cmode) {
		case 0: case 2: case 4: case 6:
		case 8: case 10: case 14:
			break;
		default:
			return -1;
		}
		em_put(em, insn & ~0x1Fu); /* host writes v0 */
		v_st(em, 0, rd);
		return 0;
	}

	/* DUP (general) */
	if((insn & 0xBFE0FC00u) == 0x0E000C00u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = jit_v_esize_log2(imm5);
		if(esz == 0xffu || (esz == 3u && !Q))
			return -1;
		g_load_x(em, 10, rn);
		em_put(em, simd_r2(insn, 0, 10)); /* host v0 <- x10 */
		v_st(em, 0, rd);
		return 0;
	}

	/* DUP (element) */
	if((insn & 0xBFE0FC00u) == 0x0E000400u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = jit_v_esize_log2(imm5);
		if(esz == 0xffu || (esz == 3u && !Q))
			return -1;
		v_ld(em, 0, rn);
		em_put(em, simd_r2(insn, 1, 0)); /* host v1 <- v0 */
		v_st(em, 1, rd);
		return 0;
	}

	/* UMOV */
	if((insn & 0xBFE0FC00u) == 0x0E003C00u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = jit_v_esize_log2(imm5);
		if(esz == 0xffu)
			return -1;
		if(!((Q && esz == 3) || (!Q && esz <= 2)))
			return -1;
		v_ld(em, 0, rn);
		em_put(em, simd_r2(insn, 10, 0)); /* host x10 <- v0 */
		g_store_x(em, 10, rd);
		return 0;
	}

	/* SMOV */
	if((insn & 0xBFE0FC00u) == 0x0E002C00u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = jit_v_esize_log2(imm5);
		if(esz == 0xffu || esz > (unsigned)(Q ? 2 : 1))
			return -1;
		v_ld(em, 0, rn);
		em_put(em, simd_r2(insn, 10, 0)); /* host x10 <- v0 */
		g_store_x(em, 10, rd);
		return 0;
	}

	/* INS (general) */
	if((insn & 0xBFE0FC00u) == 0x0E001C00u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = jit_v_esize_log2(imm5);
		if(esz == 0xffu || !Q)
			return -1;
		g_load_x(em, 10, rn);
		v_ld(em, 2, rd);
		em_put(em, simd_r2(insn, 2, 10)); /* host v2 <- x10 */
		v_st(em, 2, rd);
		return 0;
	}

	/* INS (element) */
	if((insn & 0x9FE0FC00u) == 0x0E001400u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = jit_v_esize_log2(imm5);
		if(esz == 0xffu)
			return -1;
		if((insn & 0x60000000u) != 0x60000000u || esz > 1u)
			return -1;
		v_ld(em, 0, rn);
		v_ld(em, 2, rd);
		em_put(em, simd_r2(insn, 2, 0)); /* host v2 <- v0 */
		v_st(em, 2, rd);
		return 0;
	}

	/* TBL / TBX (Q=1 only: Q=0 table geometry differs on host) */
	if((insn & 0xBFE08C00u) == 0x0E000000u) {
		if(!Q)
			return -1;
		int rm = (int)((insn >> 16) & 31u);
		int len = (int)((insn >> 13) & 3u) + 1;
		int tbx = (int)((insn >> 12) & 1u);
		for(int k = 0; k < len; k++)
			v_ld(em, k, (rn + k) & 31);
		v_ld(em, 4, rm);
		if(tbx)
			v_ld(em, 5, rd);
		em_put(em, simd_r3(insn, 5, 0, 4));
		v_st(em, 5, rd);
		return 0;
	}

	/* CNT */
	if((insn & 0xBF3FFC00u) == 0x0E205800u) {
		if(((insn >> 22) & 3u) != 0)
			return -1;
		v_ld(em, 0, rn);
		em_put(em, simd_r2(insn, 1, 0));
		v_st(em, 1, rd);
		return 0;
	}

	/* ADDV */
	if((insn & 0xBF3FFC00u) == 0x0E31B800u) {
		int size = (int)((insn >> 22) & 3u);
		if(size > 2 || (size == 2 && !Q))
			return -1;
		v_ld(em, 0, rn);
		em_put(em, simd_r2(insn, 1, 0));
		v_st(em, 1, rd);
		return 0;
	}

	/* SSHLL/USHLL/SXTL/UXTL */
	if((insn & 0x9F80FC00u) == 0x0F00A400u) {
		unsigned immh = (insn >> 19) & 0xFu;
		unsigned immb = (insn >> 16) & 7u;
		if(immh == 0)
			return -1;
		unsigned esize;
		if(immh & 8u)
			esize = 64;
		else if(immh & 4u)
			esize = 32;
		else if(immh & 2u)
			esize = 16;
		else
			esize = 8;
		if(esize > 32)
			return -1;
		unsigned shift = ((immh << 3) | immb) - esize;
		if(shift >= esize)
			return -1;
		v_ld(em, 0, rn);
		em_put(em, simd_r2(insn, 1, 0));
		v_st(em, 1, rd);
		return 0;
	}

	/* permute: ZIP/UZP/TRN */
	if((insn & 0xBF208C00u) == 0x0E000800u) {
		int size = (int)((insn >> 22) & 3u);
		int opc = (int)((insn >> 12) & 7u);
		int rm = (int)((insn >> 16) & 31u);
		if(opc != 1 && opc != 2 && opc != 3 && opc != 5 &&
				opc != 6 && opc != 7)
			return -1;
		if(size == 3 && !Q)
			return -1;
		v_ld(em, 0, rn);
		v_ld(em, 1, rm);
		em_put(em, simd_r3(insn, 2, 0, 1));
		v_st(em, 2, rd);
		return 0;
	}

	/* EXT */
	if((insn & 0xBFE08400u) == 0x2E000000u) {
		int rm = (int)((insn >> 16) & 31u);
		unsigned imm4 = (unsigned)((insn >> 11) & 0xFu);
		unsigned bytes = Q ? 16u : 8u;
		if(imm4 >= bytes)
			return -1;
		v_ld(em, 0, rn);
		v_ld(em, 1, rm);
		em_put(em, simd_r3(insn, 2, 0, 1));
		v_st(em, 2, rd);
		return 0;
	}

	/* shift by immediate (vector; scalar forms have bit 28 set) */
	if((insn & 0x9F800400u) == 0x0F000400u ||
			(insn & 0x9F800400u) == 0x1F000400u) {
		int scalar = (int)((insn >> 28) & 1u);
		int U = (int)((insn >> 29) & 1u);
		unsigned immh = (insn >> 19) & 0xFu;
		unsigned immb = (insn >> 16) & 7u;
		int opc = (int)((insn >> 11) & 0x1Fu);
		if(immh == 0)
			return -1;
		unsigned esize;
		if(immh & 8u)
			esize = 64;
		else if(immh & 4u)
			esize = 32;
		else if(immh & 2u)
			esize = 16;
		else
			esize = 8;
		if(scalar && (esize != 64 || !Q))
			return -1;
		unsigned val = (immh << 3) | immb;
		int left = (opc == 0x0a || opc == 0x0c || opc == 0x0e);
		unsigned shift;
		if(left) {
			if(val < esize)
				return -1;
			shift = val - esize;
			if(shift >= esize)
				return -1;
		} else {
			if(val > 2u * esize)
				return -1;
			shift = 2u * esize - val;
			if(shift == 0 || shift > esize)
				return -1;
		}
		int need_rd;
		switch(opc) {
		case 0x00: case 0x0e:
			need_rd = 0;
			break;
		case 0x0a:
			need_rd = U;
			break;
		case 0x08:
			if(!U)
				return -1;
			need_rd = 1;
			break;
		default:
			/* 0x02/0x04: interpreter implements a different
			 * rounding/accumulate mapping than the hardware
			 * encoding; leave them to the interpreter. */
			return -1;
		}
		if(esize == 64 && !Q)
			return -1;
		v_ld(em, 0, rn);
		if(need_rd)
			v_ld(em, 2, rd);
		em_put(em, simd_r2(insn, 2, 0));
		v_st(em, 2, rd);
		return 0;
	}

	/* two-register miscellaneous */
	if((insn & 0x9F3E0C00u) == 0x0E200800u) {
		int U = (int)((insn >> 29) & 1u);
		int size = (int)((insn >> 22) & 3u);
		int opc = (int)((insn >> 12) & 0x1Fu);
		int need_rd = 0;
		switch(opc) {
		case 0x0: /* REV64 / REV32 */
			if(U ? size > 1 : size > 2)
				return -1;
			break;
		case 0x1: /* REV16 */
			if(U || size != 0)
				return -1;
			break;
		case 0x4: /* CLS / CLZ */
			if(size > 2)
				return -1;
			break;
		case 0x5: /* MVN */
			if(!U || size != 0)
				return -1;
			break;
		case 0x9: /* CMEQ #0 */
			if(U || (size == 3 && !Q))
				return -1;
			break;
		case 0xb: /* ABS / NEG */
			if(size == 3 && !Q)
				return -1;
			break;
		case 0xf: /* FABS / FNEG */
			if(!(size == 2 || (size == 3 && Q)))
				return -1;
			break;
		case 0x12: /* XTN / XTN2 */
			if(U || size > 2)
				return -1;
			need_rd = Q;
			break;
		default:
			return -1;
		}
		v_ld(em, 0, rn);
		if(need_rd)
			v_ld(em, 2, rd);
		em_put(em, simd_r2(insn, 2, 0));
		v_st(em, 2, rd);
		return 0;
	}

	/* three same */
	if((insn & 0x9F200400u) == 0x0E200400u) {
		int U = (int)((insn >> 29) & 1u);
		int size = (int)((insn >> 22) & 3u);
		int rm = (int)((insn >> 16) & 31u);
		int opcode = (int)((insn >> 11) & 0x1Fu);
		int need_rd = 0;
		if(opcode == 3) { /* logical / bitwise select */
			int ormode = (int)((insn >> 23) & 1u);
			int inv = (int)((insn >> 22) & 1u);
			need_rd = U && (ormode || inv);
		} else if(opcode == 16) { /* ADD / SUB */
			if(size == 3 && !Q)
				return -1;
		} else if(opcode == 17) { /* CMEQ (register) */
			if(!U || (size == 3 && !Q))
				return -1;
		} else if(opcode == 12 || opcode == 13) { /* MAX / MIN */
			if(size > 2)
				return -1;
		} else if(opcode == 20 || opcode == 21 || opcode == 23) {
			/* pairwise MAXP/MINP/ADDP */
			int is_add = (opcode == 23);
			if(!is_add && size > 2)
				return -1;
			if(is_add && U)
				return -1;
			int n = Q ? (16 >> size) : (8 >> size);
			if(n < 2 || (n & 1))
				return -1;
		} else {
			return -1;
		}
		v_ld(em, 0, rn);
		v_ld(em, 1, rm);
		if(need_rd)
			v_ld(em, 2, rd);
		em_put(em, simd_r3(insn, 2, 0, 1));
		v_st(em, 2, rd);
		return 0;
	}

	return -1;
}

static int tr_insn(tr_ctx_t* t, uint32_t insn, uint64_t pc) {
	uint32_t op0 = (insn >> 25) & 0xFu;
	int r;
	if((op0 & 0xEu) == 0x8u)
		r = tr_dp_imm(t, insn, pc);
	else if((op0 & 0xEu) == 0xAu)
		r = tr_branch(t, insn, pc);
	else if((op0 & 0x5u) == 0x4u)
		r = tr_ldst(t, insn, pc);
	else if((op0 & 0x7u) == 0x5u)
		r = tr_dp_reg(t, insn, pc);
	else if((op0 & 0x7u) == 0x7u)
		r = tr_fp_simd(t, insn, pc);
	else
		r = -1;
	return r;
}

/* ---- JIT code cache + compiler --------------------------------------- */

typedef struct {
	uint64_t pc;      /* 0 */
	uint64_t ctx;     /* 8 */
	uint8_t* code;    /* 16: function entry (C dispatcher) */
	uint8_t* body;    /* 24: body entry (chained direct jump) */
	uint32_t gen;     /* 32 */
	uint32_t count;   /* 36 */
	uint64_t p0;      /* 40: first guest physical page covered by block */
	uint64_t p1;      /* 48: last guest physical page covered by block */
	uint32_t pad[2];  /* 56..63: keep 64-byte stride */
} jit_slot_t;
#define OFF_SLOT_PC    0
#define OFF_SLOT_CTX   8
#define OFF_SLOT_CODE  16
#define OFF_SLOT_BODY  24
#define OFF_SLOT_GEN   32
#define OFF_SLOT_COUNT 36

typedef struct {
	uint32_t reason;
	uint32_t rem;
} jit_ret_t;

typedef jit_ret_t (*jit_block_fn)(ewvm_cpu_t*, uint64_t);

static struct {
	uint8_t* code;
	size_t code_used;
	jit_slot_t* slots;
	uint64_t mask;
	uint32_t gen;
	int ready;
	int failed;
	/* notdirty code-page tracking: bit set => physical page has live
	 * translations, so guest stores to it must invalidate them. */
	uint64_t* code_pages;
	uint64_t ram_base_page;
	uint64_t ram_pages;
} g_jit;

static uint32_t g_buf[JIT_BUF_WORDS];
static jit_stub_t g_stubs[JIT_MAX_STUBS];

/* Emit the shared memory helpers once at the start of the code arena.
 * Each (variant, size) entry sets x2 = size and x3 = write flag then
 * branches to a per-variant body:
 *   in:  x0 = guest VA
 *   out: x7 = host pointer (0 => fall back to the interpreter)
 * Clobbers x1-x7, x16 (x0 and x10-x13 are preserved across refills). */
static int jit_emit_helpers(void) {
	static const int hvsizes[HV_SIZES] = { 1, 2, 4, 8, 16, 64 };
	em_t em_local;
	em_t* em = &em_local;
	em_init(em, g_buf, JIT_BUF_WORDS);
	for(int v = 0; v < HV_COUNT; v++) {
		int is_store = (v == HV_STORE_L0 || v == HV_STORE_L1 ||
				v == HV_NSTORE);
		int is_mmu = (v <= HV_STORE_L1);
		uint64_t fastbit = 0;
		if(v == HV_LOAD_L0)
			fastbit = 0x10;
		else if(v == HV_LOAD_L1)
			fastbit = 0x20;
		else if(v == HV_STORE_L0)
			fastbit = 0x40;
		else if(v == HV_STORE_L1)
			fastbit = 0x80;
		int l_common = em_lbl(em);
		for(int sc = 0; sc < HV_SIZES; sc++) {
			g_helper_addr[v][sc] = (uint64_t)(uintptr_t)
				(g_jit.code + (size_t)em->n * 4);
			o_movz(em, 2, hvsizes[sc], 0);
			o_movz(em, 3, is_store ? 1 : 0, 0);
			e_b(em, l_common);
		}
		em_bind(em, l_common);
		int l_fail = em_lbl(em);
		if(!is_mmu) {
			o_subreg(em, 5, 0, R_RAMBASE);
			o_cmpreg(em, 5, R_RAMSIZE, 1);
			e_bcond(em, C_HI, l_fail);
			o_addreg(em, 6, 5, 2);
			o_cmpreg(em, 6, R_RAMSIZE, 1);
			e_bcond(em, C_HI, l_fail);
			if(is_store) {
				o_ldr_w(em, 16, R_EXCL, EXCL_LO);
				e_cbz(em, 16, 0, 1, l_fail);
			}
			o_addreg(em, 7, R_RAM, 5);
			em_put(em, 0xD65F03C0u);
		} else {
			int l_refill = em_lbl(em);
			/* page-crossing check: (va & 0xfff) + size <= 0x1000 */
			o_andi(em, 4, 0, 0xFFF, 1);
			o_addreg(em, 5, 4, 2);
			o_subi(em, 5, 5, 1);
			o_lsr_imm(em, 5, 5, 12);
			e_cbz(em, 5, 1, 1, l_fail);
			if(is_store) {
				o_ldr_w(em, 16, R_EXCL, EXCL_LO);
				e_cbz(em, 16, 0, 1, l_fail);
			}
			o_lsr_imm(em, 5, 0, 12);
			o_andi(em, 6, 5, CPU_TLB_SIZE - 1, 1);
			o_addreg_sh(em, 6, R_TLB, 6, 0, 5);
			o_ldr_x(em, 7, 6, OFF_TLB_VPAGE);
			o_cmpreg(em, 7, 5, 1);
			e_bcond(em, C_NE, l_refill);
			o_ldp_x(em, 7, 16, 6, OFF_TLB_PERMS);
			o_tsti(em, 7, fastbit, 0);
			e_bcond(em, C_EQ, l_refill);
			o_addreg(em, 7, 16, 4);
			em_put(em, 0xD65F03C0u);
			em_bind(em, l_refill);
			em_put(em, enc_pair(2, 3, 0, -6, 11, 31, 10));
			em_put(em, enc_pair(2, 2, 0, 2, 30, 31, 0));
			em_put(em, enc_pair(2, 2, 0, 4, 13, 31, 12));
			o_mov(em, 1, 0);
			o_mov(em, 0, R_CPU);
			o_mov_imm(em, 16,
				(uint64_t)(uintptr_t)cpu_tlb_refill);
			em_put(em, 0xD63F0000u | ((uint32_t)16 << 5));
			o_mov(em, 7, 0);
			em_put(em, enc_pair(2, 2, 1, 2, 30, 31, 0));
			em_put(em, enc_pair(2, 2, 1, 4, 13, 31, 12));
			em_put(em, enc_pair(2, 1, 1, 6, 11, 31, 10));
			em_put(em, 0xD65F03C0u);
		}
		em_bind(em, l_fail);
		o_mov(em, 7, 31);
		em_put(em, 0xD65F03C0u);
	}
	em_resolve(em);
	if(em->oom || em->n <= 0 ||
			(size_t)em->n * 4 > (size_t)JIT_HELPER_BYTES)
		return 0;
	size_t sz = (size_t)em->n * 4;
#if defined(__APPLE__)
	pthread_jit_write_protect_np(0);
#endif
	memcpy(g_jit.code, g_buf, sz);
#if defined(__APPLE__)
	pthread_jit_write_protect_np(1);
#endif
	__builtin___clear_cache((char*)g_jit.code, (char*)g_jit.code + sz);
	return 1;
}

static int jit_ensure(ewvm_cpu_t* cpu) {
	if(g_jit.ready)
		return 1;
	if(g_jit.failed)
		return 0;
	if((((uintptr_t)(const void*)&cpu->v) & 15u) != 0) {
		g_jit.failed = 1;
		return 0;
	}
	size_t sz = JIT_CODE_BYTES;
#if defined(__APPLE__)
	void* p = mmap(NULL, sz, PROT_READ | PROT_WRITE | PROT_EXEC,
			MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
#else
	void* p = mmap(NULL, sz, PROT_READ | PROT_WRITE | PROT_EXEC,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
	if(p == MAP_FAILED) {
		g_jit.failed = 1;
		return 0;
	}
	g_jit.slots = (jit_slot_t*)calloc(JIT_SLOTS, sizeof(jit_slot_t));
	if(g_jit.slots == NULL) {
		munmap(p, sz);
		g_jit.failed = 1;
		return 0;
	}
	g_jit.ram_base_page = cpu->vm->ram_base >> 12;
	g_jit.ram_pages = cpu->vm->ram_size >> 12;
	size_t bm = (size_t)((g_jit.ram_pages + 63) / 64) * 8;
	g_jit.code_pages = (uint64_t*)calloc(1, bm ? bm : 8);
	if(g_jit.code_pages == NULL) {
		free(g_jit.slots);
		munmap(p, sz);
		g_jit.failed = 1;
		return 0;
	}
	g_jit.code = (uint8_t*)p;
	g_jit.code_used = 0;
	g_jit.mask = JIT_SLOT_MASK;
	g_jit.gen = 1;
	if(!jit_emit_helpers()) {
		free(g_jit.code_pages);
		g_jit.code_pages = NULL;
		free(g_jit.slots);
		g_jit.slots = NULL;
		munmap(p, sz);
		g_jit.code = NULL;
		g_jit.failed = 1;
		return 0;
	}
	g_jit.code_used = JIT_HELPER_BYTES;
	g_jit.ready = 1;
	return 1;
}

static void jit_clear_code_pages(void) {
	if(g_jit.code_pages != NULL && g_jit.ram_pages != 0)
		memset(g_jit.code_pages, 0,
			(size_t)((g_jit.ram_pages + 63) / 64) * 8);
}

static void jit_flush_all(void) {
	if(!g_jit.ready)
		return;
	g_jit.gen++;
	if(g_jit.gen == 0)
		g_jit.gen = 1;
	g_jit.code_used = JIT_HELPER_BYTES;
	jit_clear_code_pages();
}

void jit_flush(void) {
        jit_flush_all();
}

static int jit_va_is_upper(const ewvm_cpu_t* cpu, uint64_t va);
static uint32_t jit_hash(uint64_t pc, uint64_t ctx);

/* Invalidate only translated blocks overlapping a guest code page.
 * Slots are direct-mapped by jit_hash(pc, ctx), so probe the slot for each
 * possible block start inside the page (plus the tail of the previous page,
 * since a block is at most JIT_MAX_BLOCK_INSNS instructions long) instead
 * of scanning the whole slot table: Linux issues IC IVAU for every cache
 * line while patching kernel text at boot, so a full scan per instruction
 * would make boot orders of magnitude slower. */
void jit_invalidate_page(ewvm_cpu_t* cpu, uint64_t va) {
        if(!g_jit.ready || cpu == NULL)
                return;
        uint64_t pg = va >> 12;
        uint64_t page_start = pg << 12;
        uint64_t start = page_start - (uint64_t)JIT_MAX_BLOCK_INSNS * 4;
        if(page_start < (uint64_t)JIT_MAX_BLOCK_INSNS * 4)
                start = 0;
        for(uint64_t pc = start; pc < page_start + 4096; pc += 4) {
                uint64_t base = jit_va_is_upper(cpu, pc) ? 0 :
                        (cpu->ttbr0_el1 & 0x0000FFFFFFFFF000ULL);
                for(uint64_t mode = 0; mode < 3; mode++) {
                        uint64_t ctx = base | mode;
                        jit_slot_t* s = &g_jit.slots[jit_hash(pc, ctx)];
                        if(s->count == 0 || s->gen != g_jit.gen ||
                                        s->pc != pc || s->ctx != ctx)
                                continue;
                        uint64_t p0 = s->pc >> 12;
                        uint64_t p1 = (s->pc + 4ULL * s->count - 1) >> 12;
                        if(p0 == pg || p1 == pg)
                                s->count = 0;
                }
        }
}

/* Drop all block translations but keep code arena contents. */
void jit_invalidate_all(void) {
        if(!g_jit.ready)
                return;
        g_jit.gen++;
        if(g_jit.gen == 0)
                g_jit.gen = 1;
        jit_clear_code_pages();
}

/* Is this guest physical address on a page that currently has live JIT
 * translations?  Used by the TLB fill to mark code pages store-slow. */
int jit_is_code_page(ewvm_cpu_t* cpu, uint64_t pa) {
	(void)cpu;
	if(!g_jit.ready || g_jit.code_pages == NULL)
		return 0;
	if(pa < (g_jit.ram_base_page << 12))
		return 0;
	uint64_t rel = (pa >> 12) - g_jit.ram_base_page;
	if(rel >= g_jit.ram_pages)
		return 0;
	return (int)((g_jit.code_pages[rel >> 6] >> (rel & 63)) & 1);
}

/* Drop translations covering a guest physical page (self-modifying code). */
static void jit_invalidate_phys_page(uint64_t abs_pg) {
	if(!g_jit.ready)
		return;
	for(uint32_t i = 0; i < JIT_SLOTS; i++) {
		jit_slot_t* s = &g_jit.slots[i];
		if(s->count == 0 || s->gen != g_jit.gen)
			continue;
		if(s->p0 == abs_pg || s->p1 == abs_pg)
			s->count = 0;
	}
}

/* Called from the interpreter store slow path: if a guest store lands on a
 * page with live translations, invalidate them (notdirty).  After this the
 * page bit is cleared and the TLB flushed so stores run fast again until the
 * page is re-translated. */
void jit_note_write(ewvm_cpu_t* cpu, uint64_t pa, unsigned size) {
	if(!g_jit.ready || g_jit.code_pages == NULL || size == 0)
		return;
	uint64_t rb = g_jit.ram_base_page << 12;
	if(pa < rb || pa + size - 1 < rb)
		return;
	uint64_t p0 = (pa - rb) >> 12;
	uint64_t p1 = (pa + size - 1 - rb) >> 12;
	int hit = 0;
	for(uint64_t pp = p0; pp <= p1 && pp < g_jit.ram_pages; pp++) {
		if((g_jit.code_pages[pp >> 6] >> (pp & 63)) & 1) {
			hit = 1;
			break;
		}
	}
	if(!hit)
		return;
	for(uint64_t pp = p0; pp <= p1 && pp < g_jit.ram_pages; pp++) {
		if((g_jit.code_pages[pp >> 6] >> (pp & 63)) & 1) {
			g_jit.code_pages[pp >> 6] &= ~(1ULL << (pp & 63));
			jit_invalidate_phys_page(pp + g_jit.ram_base_page);
		}
	}
	cpu_flush_tlb(cpu);
}

static int jit_va_is_upper(const ewvm_cpu_t* cpu, uint64_t va) {
	uint64_t tcr = cpu->tcr_el1;
	uint32_t t0sz = (uint32_t)(tcr & 0x3Fu);
	uint32_t t1sz = (uint32_t)((tcr >> 16) & 0x3Fu);
	if(t1sz != 0 && t0sz != 0)
		return (va >> (64 - t1sz)) != 0;
	if(t1sz != 0 && t0sz == 0)
		return 1;
	return 0;
}

static uint64_t jit_ctx_for(ewvm_cpu_t* cpu, uint64_t va) {
	/* Low bits 0..1 encode the baked execution mode:
	 * 0 = EL0, 1 = EL1t (SPSel 0), 2 = EL1h (SPSel 1). */
	uint64_t mode = (PSTATE_EL(cpu->pstate) == 0) ? 0 :
		(1u | (uint64_t)(cpu->pstate & 1u));
	if(jit_va_is_upper(cpu, va))
		return mode;
	return (cpu->ttbr0_el1 & 0x0000FFFFFFFFF000ULL) | mode;
}

static uint32_t jit_hash(uint64_t pc, uint64_t ctx) {
	uint64_t h = (pc >> 2) ^ (pc >> 13) ^ (ctx >> 12) ^ (ctx >> 21) ^
		((ctx & 3ULL) << 8);
	return (uint32_t)(h & g_jit.mask);
}

static jit_slot_t* jit_find(uint64_t pc, uint64_t ctx) {
	jit_slot_t* s = &g_jit.slots[jit_hash(pc, ctx)];
	if(s->gen == g_jit.gen && s->pc == pc && s->ctx == ctx &&
			s->count != 0 && s->code != NULL)
		return s;
	return NULL;
}

/* Negative cache: remember a pc whose first instruction cannot be JITed so
 * repeated execution does not retry compilation every time. */
static int jit_pc_rejected(uint64_t pc, uint64_t ctx) {
	jit_slot_t* s = &g_jit.slots[jit_hash(pc, ctx)];
	return s->gen == g_jit.gen && s->pc == pc && s->ctx == ctx &&
		s->count == 0 && s->code == NULL;
}

static void jit_reject(uint64_t pc, uint64_t ctx) {
	jit_slot_t* s = &g_jit.slots[jit_hash(pc, ctx)];
	s->pc = pc;
	s->ctx = ctx;
	s->code = NULL;
	s->body = NULL;
	s->gen = g_jit.gen;
	s->count = 0;
}

static void jit_emit_prologue(em_t* em, int* cmp_idx, int* lbl_budget) {
	em_put(em, enc_pair(2, 3, 0, -12, 20, 31, 19)); /* stp x19,x20,[sp,#-96]! */
	em_put(em, enc_pair(2, 2, 0, 2, 22, 31, 21));
	em_put(em, enc_pair(2, 2, 0, 4, 24, 31, 23));
	em_put(em, enc_pair(2, 2, 0, 6, 26, 31, 25));
	em_put(em, enc_pair(2, 2, 0, 8, 28, 31, 27));
	em_put(em, enc_pair(2, 2, 0, 10, 30, 31, 29));
	o_mov(em, R_CPU, 0);
	/* w28 = w1 (budget) */
	em_put(em, enc_logical_sreg(0, 1, 0, 0, 1, 0, 31, R_BUDGET));
	o_ldr_x(em, R_PC, R_CPU, OFF_PC);
	o_ldr_w(em, R_NZCV, R_CPU, OFF_PSTATE);
	o_andi(em, R_NZCV, R_NZCV, 0xF0000000, 0);
	if(!g_comp_mmu) {
		o_ldr_x(em, 0, R_CPU, OFF_VM);
		o_ldr_x(em, R_RAM, 0, OFF_VM_RAM);
		o_ldr_x(em, R_RAMBASE, 0, OFF_VM_RAMBASE);
		o_ldr_x(em, R_RAMSIZE, 0, OFF_VM_RAMSIZE);
	} else {
		/* x22 = &cpu->tlb (64 KiB array; index*32 added inline) */
		o_addi(em, R_TLB, R_CPU, (unsigned)OFF_TLB);
	}
	/* x25 = cpu + EXCL_HI */
	o_addsh(em, R_EXCL, R_CPU, (unsigned)(EXCL_HI >> 12), 1);
	/* active guest SP slot pointer -> x26 (baked EL/SPSel mode) */
	o_addi(em, R_SPPTR, R_CPU, (unsigned)g_comp_sp_off);
	/* x27 = JIT slot table base (for inline chaining) */
	o_mov_imm(em, R_SLOTS, (uint64_t)(uintptr_t)g_jit.slots);
	/* budget check: cmp w28, #L (patched by compiler) */
	*cmp_idx = em->n;
	em_put(em, enc_addsub_imm(0, 1, 1, 0, 0, R_BUDGET, R_BUDGET));
	*lbl_budget = em_lbl(em);
	e_bcond(em, C_CC, *lbl_budget);
}

static void emit_chain_exit(em_t* em, int epi, uint64_t ctx, int reason) {
	int l_fail = em_lbl(em);
	o_lsr_imm(em, 3, R_PC, 2);
	o_lsr_imm(em, 4, R_PC, 13);
	o_eorreg(em, 3, 3, 4);
	o_mov_imm(em, 4, (ctx >> 12) ^ (ctx >> 21) ^ ((ctx & 3ULL) << 8));
	o_eorreg(em, 3, 3, 4);
	o_andi(em, 3, 3, JIT_SLOT_MASK, 1);
	o_addreg_sh(em, 4, R_SLOTS, 3, 0, 6);
	/* slot pc + ctx live in adjacent words */
	em_put(em, enc_pair(2, 2, 1, 0, 6, 4, 5)); /* ldp x5,x6,[x4] */
	o_cmpreg(em, 5, R_PC, 1);
	e_bcond(em, C_NE, l_fail);
	o_mov_imm(em, 7, ctx);
	o_cmpreg(em, 6, 7, 1);
	e_bcond(em, C_NE, l_fail);
	o_ldr_w(em, 5, 4, OFF_SLOT_GEN);
	o_mov_imm(em, 6, (uint64_t)g_jit.gen);
	o_cmpreg(em, 5, 6, 1);
	e_bcond(em, C_NE, l_fail);
	o_ldr_w(em, 5, 4, OFF_SLOT_COUNT);
	e_cbz(em, 5, 0, 0, l_fail);
	o_ldr_x(em, 5, 4, OFF_SLOT_BODY);
	/* count != 0 implies body != NULL for live slots */
	em_put(em, 0xD61F0000u | ((uint32_t)5 << 5)); /* br x5 */
	em_bind(em, l_fail);
	em_put(em, enc_movwide(0, 2, 0, reason, 2));
	e_b(em, epi);
}

static jit_slot_t* jit_compile(ewvm_cpu_t* cpu, uint64_t pc,
		uint64_t ctx) {
	if(!jit_ensure(cpu))
		return NULL;
	if(g_jit.code_used + (size_t)JIT_BUF_WORDS * 4 + 16 > JIT_CODE_BYTES)
		jit_flush_all();
	em_t em_local;
	em_t* em = &em_local;
	em_init(em, g_buf, JIT_BUF_WORDS);
	g_emit_entry = (uint64_t)(uintptr_t)(g_jit.code + g_jit.code_used);
	int epi = em_lbl(em);
	jit_stub_t* st = g_stubs;
	int nst = 0;
	int cmp_idx = 0, lbl_budget = 0;
	g_comp_mmu = (cpu->sctlr_el1 & 1u) != 0;
	g_comp_el1 = PSTATE_EL(cpu->pstate) != 0;
	g_comp_sp_off = (g_comp_el1 && (cpu->pstate & 1u)) ? OFF_SP1 : OFF_SP0;
	jit_emit_prologue(em, &cmp_idx, &lbl_budget);
	/* Chained jumps enter at the per-block budget check (not after it) so
	 * every block still decrements w28 and can return to the dispatcher. */
	int body_word = cmp_idx;
	st[nst].kind = ST_BUDGET;
	st[nst].target = 0;
	st[nst].executed = 0;
	st[nst].lbl = lbl_budget;
	nst++;
	tr_ctx_t t;
	t.em = em;
	t.st = st;
	t.nst = &nst;
	t.epi = epi;
	t.insn_idx = 0;
	int idx = 0;
	int stop = 0;
	int first_unsup = 0;
	while(idx < JIT_MAX_BLOCK_INSNS) {
		uint64_t ipc = pc + (uint64_t)idx * 4;
		uint32_t insn = 0;
		if(cpu_va_fetch(cpu, ipc, &insn) != 0) {
			stop = 2;
			break;
		}
		t.insn_idx = idx;
		int r = tr_insn(&t, insn, ipc);
		if(r < 0) {
			if(idx == 0)
				first_unsup = 1;
			stop = 2;
			break;
		}
		idx++;
		if(r == 1) {
			stop = 1;
			break;
		}
		if(em->n > JIT_BUF_WORDS - 2048) {
			stop = 0;
			break;
		}
		if(em->oom)
			return NULL;
	}
	int L = idx;
	if(L == 0) {
		if(first_unsup)
			jit_reject(pc, ctx);
		return NULL;
	}
	if(stop != 1) {
		/* fallthrough exit: reason 0 (max len) or reason 1 (unsupported) */
		int reason = (stop == 2) ? 1 : 0;
		o_mov_imm(em, R_PC, pc + (uint64_t)L * 4);
		em_put(em, enc_movwide(0, 2, 0, reason, 2));
		e_b(em, epi);
	}
	for(int i = 0; i < nst; i++) {
		em_bind(em, st[i].lbl);
		if(st[i].kind == ST_BUDGET) {
			/* undo SUBS w28,#L so rem is the full remaining budget */
			em_put(em, enc_addsub_imm(0, 0, 0, 0, (unsigned)L,
				R_BUDGET, R_BUDGET));
			em_put(em, enc_movwide(0, 2, 0, 2, 2));
			e_b(em, epi);
			continue;
		}
		if(st[i].kind == ST_BR_CONST)
			o_mov_imm(em, R_PC, st[i].target);
		int rem = L - st[i].executed;
		if(rem > 0)
			em_put(em, enc_addsub_imm(0, 0, 0, 0, (unsigned)rem,
				R_BUDGET, R_BUDGET));
		if(st[i].kind == ST_INTERP) {
			o_mov_imm(em, R_PC,
				pc + (uint64_t)st[i].executed * 4);
			em_put(em, enc_movwide(0, 2, 0, 1, 2));
			e_b(em, epi);
			continue;
		}
		if(st[i].kind == ST_EXIT) {
			em_put(em, enc_movwide(0, 2, 0, 0, 2));
			e_b(em, epi);
			continue;
		}
		uint64_t tctx = ctx;
		if(st[i].kind == ST_BR_CONST) {
			uint64_t base = jit_va_is_upper(cpu, st[i].target) ?
				0 : (cpu->ttbr0_el1 & 0x0000FFFFFFFFF000ULL);
			tctx = base | (ctx & 3ULL);
		}
		emit_chain_exit(em, epi, tctx, 0);
	}
	emit_epilogue(em, epi);
	g_buf[cmp_idx] = enc_addsub_imm(0, 1, 1, 0, (unsigned)L, R_BUDGET,
                R_BUDGET);
	em_resolve(em);
	if(em->oom || em->n <= 0)
		return NULL;
	size_t sz = (size_t)em->n * 4;
	if(g_jit.code_used + sz + 16 > JIT_CODE_BYTES) {
		jit_flush_all();
		return NULL;
	}
	uint8_t* entry = g_jit.code + g_jit.code_used;
#if defined(__APPLE__)
	pthread_jit_write_protect_np(0);
#endif
	memcpy(entry, g_buf, sz);
#if defined(__APPLE__)
	pthread_jit_write_protect_np(1);
#endif
	__builtin___clear_cache((char*)entry, (char*)entry + sz);
	g_jit.code_used += (sz + 15) & ~(size_t)15;
	jit_slot_t* s = &g_jit.slots[jit_hash(pc, ctx)];
	s->pc = pc;
	s->ctx = ctx;
	s->code = entry;
	s->body = entry + (size_t)body_word * 4;
	s->gen = g_jit.gen;
	s->count = (uint32_t)L;
	/* Record the physical pages this block covers and mark them as code so
	 * future guest stores invalidate the translation (notdirty). */
	s->p0 = 0;
	s->p1 = 0;
	{
		uint64_t pa0 = 0, pa1 = 0;
		if(cpu_va_to_pa(cpu, pc, &pa0) == 0 &&
				cpu_va_to_pa(cpu, pc + (uint64_t)(L - 1) * 4,
					&pa1) == 0) {
			s->p0 = pa0 >> 12;
			s->p1 = pa1 >> 12;
			uint64_t pages[2] = { s->p0, s->p1 };
			int newmark = 0;
			for(int k = 0; k < 2; k++) {
				uint64_t ap = pages[k];
				if(ap < g_jit.ram_base_page)
					continue;
				uint64_t rel = ap - g_jit.ram_base_page;
				if(rel >= g_jit.ram_pages)
					continue;
				if(!((g_jit.code_pages[rel >> 6] >> (rel & 63)) & 1)) {
					g_jit.code_pages[rel >> 6] |= 1ULL << (rel & 63);
					newmark = 1;
				}
			}
			if(newmark)
				cpu_flush_tlb(cpu);
		}
	}
	return s;
}

int jit_run(ewvm_cpu_t* cpu, uint32_t max_insns) {
	ewvm_vm_t* vm = cpu->vm;
	if(!jit_ensure(cpu))
		return -2;
	uint32_t n = 0;
	uint64_t icount = cpu->icount;
	while(n < max_insns) {
		if(EWVM_JIT_UNLIKELY(cpu->wfi)) {
			cpu_timer_poll(cpu);
			if(vm->gic != NULL && gic_pending(vm->gic)) {
				cpu->wfi = 0;
				if((cpu->pstate & PSTATE_I) == 0)
					cpu_take_irq(cpu);
			} else {
				cpu->icount = icount;
				return 0;
			}
		}
		if((n & 8191u) == 0) {
			if(cpu->halted || cpu->poweroff || cpu->fault ||
					cpu->reset || vm->stop_requested) {
				cpu->icount = icount;
				return 1;
			}
			cpu_timer_poll(cpu);
			if((cpu->pstate & PSTATE_I) == 0) {
				if(cpu_take_irq(cpu)) {
					icount++;
					n++;
					continue;
				}
			}
		}
		uint64_t pc = cpu->pc;
		uint64_t ctx = jit_ctx_for(cpu, pc);
		jit_slot_t* s = jit_find(pc, ctx);
		if(s == NULL && !jit_pc_rejected(pc, ctx))
			s = jit_compile(cpu, pc, ctx);
		if(s == NULL) {
			cpu->icount = icount;
			cpu_interp_one(cpu);
			icount = cpu->icount;
			n++;
			if(cpu->halted || cpu->poweroff ||
					cpu->fault || cpu->reset ||
					vm->stop_requested) {
				cpu->icount = icount;
				return 1;
			}
			continue;
		}
		uint64_t budget = max_insns - n;
		if(budget > 65536)
			budget = 65536;
		if(budget < (uint64_t)s->count) {
			/* Too little budget left for this block: interpret
			 * one insn so the caller still makes progress. */
			cpu->icount = icount;
			cpu_interp_one(cpu);
			icount = cpu->icount;
			n++;
			if(cpu->halted || cpu->poweroff || cpu->fault ||
					cpu->reset || vm->stop_requested) {
				cpu->icount = icount;
				return 1;
			}
			continue;
		}
		jit_ret_t r = ((jit_block_fn)s->code)(cpu, budget);
		uint32_t used = (uint32_t)(budget - r.rem);
		if(used > (uint32_t)budget)
			used = (uint32_t)budget;
		n += used;
		icount += used;
		if(r.reason == 1) {
			/* Unsupported insn / ST_INTERP fallback.  Do not step
			 * past the caller's budget: if it is already spent,
			 * pc was synced to the unsupported insn and the next
			 * jit_run call will interpret it. */
			if(n >= max_insns)
				break;
			cpu->icount = icount;
			cpu_interp_one(cpu);
			icount = cpu->icount;
			n++;
			if(cpu->halted || cpu->poweroff || cpu->fault ||
					cpu->reset || vm->stop_requested) {
				cpu->icount = icount;
				return 1;
			}
		} else if(r.reason == 2) {
			/* budget exhausted inside a chained block; pc/flags
			 * are already synced, simply continue dispatching */
		} else if(r.reason != 0) {
			if(n >= max_insns)
				break;
			/* unexpected: interpret one */
			cpu->icount = icount;
			cpu_interp_one(cpu);
			icount = cpu->icount;
			n++;
		}
		if(used == 0 && r.reason == 0 && n < max_insns) {
			/* safety: avoid spinning on a zero-length block */
			cpu->icount = icount;
			cpu_interp_one(cpu);
			icount = cpu->icount;
			n++;
		}
	}
	cpu->icount = icount;
	return 0;
}

#else /* !__aarch64__ */

#include <ewvm/cpu.h>

int jit_run(ewvm_cpu_t* cpu, uint32_t max_insns) {
	(void)cpu;
	(void)max_insns;
	return -2;
}
void jit_flush(void) { }

#endif
