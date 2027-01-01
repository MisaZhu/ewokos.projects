/*
 * AArch64 vCPU interpreter.
 *
 * Covers the base integer ISA, EL0/EL1 exception model, stage-1 MMU
 * (4 KiB granule), generic timer and PSCI passthrough.  A subset of NEON
 * (vector loads/stores, logic, add/sub, moves, dup/ins/umov) is implemented.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"
#include <ewvm/machine.h>

#if defined(__GNUC__) || defined(__clang__)
#define EWVM_INLINE static inline __attribute__((always_inline))
#define EWVM_LIKELY(x)   __builtin_expect(!!(x), 1)
#define EWVM_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define EWVM_INLINE static inline
#define EWVM_LIKELY(x)   (x)
#define EWVM_UNLIKELY(x) (x)
#endif

#define TIMER_FREQ 1000000ULL          /* 1 MHz: count = ns / 1000 */
#define OA_MASK    0x0000FFFFFFFFF000ULL
#define PAGE_MASK  0x0000000000000fffULL

/* ---- small helpers ------------------------------------------------- */

static inline uint64_t get_x(const ewvm_cpu_t* cpu, int r) {
	return r == 31 ? 0 : cpu->x[r];
}
static inline void set_x(ewvm_cpu_t* cpu, int r, uint64_t v) {
	if(r != 31)
		cpu->x[r] = v;
}
static inline uint64_t get_sp(const ewvm_cpu_t* cpu) {
	if(PSTATE_EL(cpu->pstate) == 0 || (cpu->pstate & 1u) == 0)
		return cpu->sp_el[0];
	return cpu->sp_el[1];
}
static inline void set_sp(ewvm_cpu_t* cpu, uint64_t v) {
	if(PSTATE_EL(cpu->pstate) == 0 || (cpu->pstate & 1u) == 0)
		cpu->sp_el[0] = v;
	else
		cpu->sp_el[1] = v;
}
static inline void set_rsp(ewvm_cpu_t* cpu, int r, uint64_t v) {
	if(r == 31)
		set_sp(cpu, v);
	else
		cpu->x[r] = v;
}
static inline int is64(uint32_t instr) {
	return (int)((instr >> 31) & 1u);
}
static inline uint64_t dmask(int sf) {
	return sf ? ~0ULL : 0xffffffffULL;
}
static inline int64_t sext(uint64_t v, int bits) {
	uint64_t sign = 1ULL << (bits - 1);
	uint64_t m = (bits >= 64) ? ~0ULL : ((1ULL << bits) - 1);
	v &= m;
	if(v & sign)
		v |= ~m;
	return (int64_t)v;
}
EWVM_INLINE uint64_t ror_bits(uint64_t v, unsigned n, int bits) {
	uint64_t m = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1);
	n &= (unsigned)(bits - 1);
	if(n == 0)
		return v & m;
	v &= m;
	return ((v >> n) | (v << (bits - n))) & m;
}
EWVM_INLINE uint64_t shift_val(uint64_t v, int type, unsigned amount, int sf) {
	int bits = sf ? 64 : 32;
	uint64_t m = dmask(sf);
	v &= m;
	amount &= (unsigned)(bits - 1);
	switch(type) {
		case 0: return (v << amount) & m;
		case 1: return amount ? (v >> amount) : v;
		case 2: {
			if(sf)
				return (uint64_t)((int64_t)v >> amount);
			return (uint64_t)(uint32_t)((int32_t)(uint32_t)v >> amount);
		}
		case 3: return ror_bits(v, amount, bits);
	}
	return v;
}
EWVM_INLINE uint64_t extend_val(uint64_t v, int option, unsigned shift, int sf) {
	uint64_t r;
	switch(option & 7) {
		case 0: r = (uint8_t)v; break;
		case 1: r = (uint16_t)v; break;
		case 2: r = (uint32_t)v; break;
		case 3: r = v; break;
		case 4: r = (uint64_t)(int64_t)(int8_t)v; break;
		case 5: r = (uint64_t)(int64_t)(int16_t)v; break;
		case 6: r = (uint64_t)(int64_t)(int32_t)v; break;
		default: r = v; break;
	}
	r <<= shift;
	return sf ? r : (r & 0xffffffffULL);
}

/* Decodes a logical-immediate bitmask (A64 DecodeBitMasks, immediate=TRUE). */
EWVM_INLINE int decode_bitmask(uint32_t N, uint32_t imms, uint32_t immr, int sf,
		uint64_t* out) {
	uint32_t x = (N << 6) | (~imms & 0x3f);
	int len = 0;
	for(int i = 6; i >= 0; i--)
		if((x >> i) & 1u) {
			len = i;
			break;
		}
	if(len < 1)
		return -1;
	unsigned esize = 1u << len;
	if(esize > (unsigned)(sf ? 64 : 32))
		return -1;
	uint32_t levels = esize - 1;
	uint32_t S = imms & levels;
	uint32_t R = immr & levels;
	uint64_t welem;
	if(S + 1 >= 64)
		welem = ~0ULL;
	else
		welem = (1ULL << (S + 1)) - 1;
	welem = ror_bits(welem, R, (int)esize);
	uint64_t mask = 0;
	for(unsigned pos = 0; pos < 64; pos += esize)
		mask |= welem << pos;
	if(!sf)
		mask &= 0xffffffffULL;
	*out = mask;
	return 0;
}

EWVM_INLINE uint64_t bitfield_move(int opc, uint64_t dst, uint64_t src,
		uint32_t immr, uint32_t imms, int sf) {
	int bits = sf ? 64 : 32;
	uint64_t m = dmask(sf);
	uint64_t R = immr & (uint32_t)(bits - 1);
	uint64_t S = imms & (uint32_t)(bits - 1);
	src &= m;
	if(S >= R) {
		uint32_t width = (uint32_t)(S - R + 1);
		uint64_t fmask = (width >= 64) ? ~0ULL :
			((1ULL << width) - 1);
		uint64_t field = (src >> R) & fmask;
		if(opc == 0) /* SBFM */
			return (uint64_t)sext(field, (int)width) & m;
		if(opc == 1) { /* BFM (BFXIL) */
			uint64_t mask = (fmask << R) & m;
			return ((dst & ~mask) |
				(((src & fmask) << R) & m)) & m;
		}
		return field & m; /* UBFM */
	}
	uint32_t lsb = (uint32_t)(bits - R);
	uint32_t width = (uint32_t)(S + 1);
	uint64_t fmask = (width >= 64) ? ~0ULL : ((1ULL << width) - 1);
	uint64_t field = src & fmask;
	uint64_t placed = (field << lsb) & m;
	if(opc == 0) { /* SBFM */
		int64_t sv = sext(field, (int)width);
		return ((uint64_t)sv << lsb) & m;
	}
	if(opc == 1) { /* BFM */
		uint64_t mask = (fmask << lsb) & m;
		return (dst & ~mask) | placed;
	}
	return placed; /* UBFM */
}

static inline uint64_t add_with_carry(uint64_t a, uint64_t b, int sf,
		uint32_t carry_in, int sub, uint32_t* nzcv) {
	uint64_t m = dmask(sf);
	a &= m;
	b &= m;
	uint64_t rhs = sub ? ((~b) & m) : b;
	__uint128_t sum = (__uint128_t)a + (__uint128_t)rhs + (carry_in ? 1 : 0);
	uint64_t res = (uint64_t)sum & m;
	int bits = sf ? 64 : 32;
	uint32_t c = (uint32_t)((sum >> bits) & 1);
	uint64_t smask = 1ULL << (bits - 1);
	uint32_t n = (res & smask) != 0;
	uint32_t z = res == 0;
	uint32_t v = ((((a ^ res) & (rhs ^ res)) & smask) != 0);
	*nzcv = (n << 3) | (z << 2) | (c << 1) | v;
	return res;
}
static inline void set_nzcv(ewvm_cpu_t* cpu, uint32_t nzcv) {
	cpu->pstate = (cpu->pstate & ~0xF0000000u) |
		(((nzcv >> 3) & 1u) << 31) | (((nzcv >> 2) & 1u) << 30) |
		(((nzcv >> 1) & 1u) << 29) | ((nzcv & 1u) << 28);
}
static inline uint32_t get_nzcv(const ewvm_cpu_t* cpu) {
	uint32_t p = cpu->pstate;
	return (((p >> 31) & 1u) << 3) | (((p >> 30) & 1u) << 2) |
		(((p >> 29) & 1u) << 1) | ((p >> 28) & 1u);
}
EWVM_INLINE int cond_holds(const ewvm_cpu_t* cpu, int cond) {
	uint32_t f = get_nzcv(cpu);
	int n = (f >> 3) & 1, z = (f >> 2) & 1;
	int c = (f >> 1) & 1, v = f & 1;
	int res;
	switch(cond >> 1) {
		case 0: res = z; break;
		case 1: res = c; break;
		case 2: res = n; break;
		case 3: res = v; break;
		case 4: res = c && !z; break;
		case 5: res = (n == v); break;
		case 6: res = (n == v) && !z; break;
		default: res = 1; break;
	}
	return (cond & 1) ? !res : res;
}

/* ---- timer --------------------------------------------------------- */

static uint64_t host_mono(ewvm_vm_t* vm) {
	if(vm->host.mono_ns != NULL)
		return vm->host.mono_ns(vm->host.priv);
	return 0;
}

static uint64_t cntpct_now(const ewvm_cpu_t* cpu) {
	uint64_t ns = host_mono(cpu->vm);
	return ns / (1000000000ULL / TIMER_FREQ);
}

uint64_t cpu_cntvct(const ewvm_cpu_t* cpu) {
	return cntpct_now(cpu) - cpu->cntvoff;
}

void cpu_timer_poll(ewvm_cpu_t* cpu) {
	uint64_t pc = cntpct_now(cpu);
	uint64_t vc = pc - cpu->cntvoff;
	int vst = (cpu->cntv_ctl & 1) && ((int64_t)(vc - cpu->cntv_cval) >= 0);
	int pst = (cpu->cntp_ctl & 1) && ((int64_t)(pc - cpu->cntp_cval) >= 0);
	cpu->cntv_ctl = (cpu->cntv_ctl & ~4u) | (vst ? 4u : 0u);
	cpu->cntp_ctl = (cpu->cntp_ctl & ~4u) | (pst ? 4u : 0u);
	if(vst && (cpu->cntv_ctl & 2) == 0) {
		vm_raise_irq(cpu->vm, EWVM_TIMER_VIRQ);
	} else
		vm_lower_irq(cpu->vm, EWVM_TIMER_VIRQ);
	if(pst && (cpu->cntp_ctl & 2) == 0)
		vm_raise_irq(cpu->vm, EWVM_TIMER_PHYS_IRQ);
	else
		vm_lower_irq(cpu->vm, EWVM_TIMER_PHYS_IRQ);
}

/* ---- system registers ---------------------------------------------- */

static uint64_t sysreg_read(ewvm_cpu_t* cpu, uint32_t op0, uint32_t op1,
		uint32_t crn, uint32_t crm, uint32_t op2) {
	(void)op0;
	if(op1 == 3 && crn == 14) {
		switch((crm << 3) | op2) {
			case (0 << 3) | 0: return cpu->cntfrq_el0;
			case (0 << 3) | 1: return cntpct_now(cpu);
			case (0 << 3) | 2: return cpu_cntvct(cpu);
			case (0 << 3) | 3: return cpu->cntvoff;
			case (2 << 3) | 0: {
				int64_t d = (int64_t)(cpu->cntp_cval -
						cntpct_now(cpu));
				return (uint64_t)(int64_t)(int32_t)d &
					0xffffffffULL;
			}
			case (2 << 3) | 1: return cpu->cntp_ctl;
			case (2 << 3) | 2: return cpu->cntp_cval;
			case (3 << 3) | 0: {
				int64_t d = (int64_t)(cpu->cntv_cval -
						cpu_cntvct(cpu));
				return (uint64_t)(int64_t)(int32_t)d &
					0xffffffffULL;
			}
			case (3 << 3) | 1: return cpu->cntv_ctl;
			case (3 << 3) | 2: return cpu->cntv_cval;
		}
	}
	if(op1 == 3 && crn == 0) {
		if(crm == 0 && op2 == 1) return cpu->ctr_el0;
		if(crm == 0 && op2 == 7) return 4; /* DCZID: 64-byte ZVA */
	}
	if(op1 == 3 && crn == 4) {
		if(crm == 2 && op2 == 0) return cpu->pstate & 0xF0000000u;
		if(crm == 2 && op2 == 1) return cpu->pstate & 0x3C0u;
	}
	if(op1 == 3 && crn == 13) {
		if(crm == 0 && op2 == 2) return cpu->tpidr_el0;
		if(crm == 0 && op2 == 3) return cpu->tpidrro_el0;
	}
	if(op1 == 1 && crn == 0) {
		if(crm == 0 && op2 == 0) return 0; /* CCSIDR */
		if(crm == 0 && op2 == 1) return 0; /* CLIDR */
	}
	if(op1 == 0) {
		switch(crn) {
			case 0:
				if(crm == 0) {
					switch(op2) {
						case 0: return cpu->midr_el1;
						case 5: return cpu->mpidr_el1;
						case 6: return cpu->revidr_el1;
						case 7: return 0x410fd034u; /* A53 */
					}
				}
				if(crm == 1) return 0; /* PFR/ISR etc */
				if(crm == 3) return 0;
				if(crm == 4) {
					switch(op2) {
						case 0: return cpu->id_aa64pfr0_el1;
						case 1: return 0;
						case 4: return 0; /* ZFR0 */
					}
				}
				if(crm == 5) return 0; /* DFR0/1 */
				if(crm == 6) return 0; /* ISAR0/1 */
				if(crm == 7) {
					if(op2 == 0) return 0x22ULL |
						(1ULL << 20) | (1ULL << 24) |
						(1ULL << 36) | (1ULL << 40);
					return 0; /* MMFR1/2 */
				}
				return 0;
			case 1:
				if(crm == 0 && op2 == 0) return cpu->sctlr_el1;
				if(crm == 0 && op2 == 1) return cpu->actlr_el1;
				if(crm == 0 && op2 == 2) return cpu->cpacr_el1;
				return 0;
			case 2:
				if(crm == 0 && op2 == 0) return cpu->ttbr0_el1;
				if(crm == 0 && op2 == 1) return cpu->ttbr1_el1;
				if(crm == 0 && op2 == 2) return cpu->tcr_el1;
				return 0;
			case 4:
				if(crm == 0 && op2 == 0) return cpu->spsr_el1;
				if(crm == 0 && op2 == 1) return cpu->elr_el1;
				if(crm == 1 && op2 == 0) return cpu->sp_el[0];
				if(crm == 1 && op2 == 1) return cpu->sp_el[1];
				if(crm == 2 && op2 == 0) return cpu->pstate & 1u;
				if(crm == 2 && op2 == 2)
					return ((cpu->pstate >> 2) & 3u) << 2;
				return 0;
			case 5:
				if(crm == 2 && op2 == 0) return cpu->esr_el1;
				return 0;
			case 6:
				if(crm == 0 && op2 == 0) return cpu->far_el1;
				return 0;
			case 7:
				return 0; /* cache maintenance regs, DCZID */
			case 10:
				if(crm == 2 && op2 == 0) return cpu->mair_el1;
				return 0;
			case 12:
				if(crm == 0 && op2 == 0) return cpu->vbar_el1;
				return 0;
			case 13:
				if(crm == 0 && op2 == 1) return cpu->contextidr_el1;
				if(crm == 0 && op2 == 4) return cpu->tpidr_el1;
				return 0;
			case 14:
				if(crm == 1 && op2 == 0) return cpu->cntkctl_el1;
				return 0;
		}
	}
	return 0;
}

static void sysreg_write(ewvm_cpu_t* cpu, uint32_t op0, uint32_t op1,
		uint32_t crn, uint32_t crm, uint32_t op2, uint64_t val) {
	(void)op0;
	if(op1 == 3 && crn == 14) {
		switch((crm << 3) | op2) {
			case (2 << 3) | 0: { /* CNTP_TVAL */
				int32_t tv = (int32_t)(uint32_t)val;
				cpu->cntp_cval = cntpct_now(cpu) + (int64_t)tv;
				return;
			}
			case (2 << 3) | 1: cpu->cntp_ctl = val & 7u; return;
			case (2 << 3) | 2: cpu->cntp_cval = val; return;
			case (3 << 3) | 0: {
				int32_t tv = (int32_t)(uint32_t)val;
				cpu->cntv_cval = cpu_cntvct(cpu) + (int64_t)tv;
				return;
			}
			case (3 << 3) | 1: cpu->cntv_ctl = val & 7u; return;
			case (3 << 3) | 2: cpu->cntv_cval = val; return;
			case (0 << 3) | 3: cpu->cntvoff = val; return;
			case (0 << 3) | 0: /* CNTFRQ read-only */
			default: return;
		}
	}
	if(op1 == 3 && crn == 4) {
		if(crm == 2 && op2 == 0) {
			cpu->pstate = (cpu->pstate & ~0xF0000000u) |
				((uint32_t)val & 0xF0000000u);
			return;
		}
		if(crm == 2 && op2 == 1) {
			cpu->pstate = (cpu->pstate & ~0x3C0u) |
				((uint32_t)val & 0x3C0u);
			return;
		}
	}
	if(op1 == 3 && crn == 13) {
		if(crm == 0 && op2 == 2) { cpu->tpidr_el0 = val; return; }
		if(crm == 0 && op2 == 3) { cpu->tpidrro_el0 = val; return; }
	}
	if(op1 == 0) {
		switch(crn) {
			case 1:
				if(crm == 0 && op2 == 0) {
					if(val != cpu->sctlr_el1) {
						cpu->sctlr_el1 = val;
						cpu_flush_tlb(cpu);
						jit_invalidate_all();
					}
				} else if(crm == 0 && op2 == 1) {
					cpu->actlr_el1 = val;
				} else if(crm == 0 && op2 == 2) {
					cpu->cpacr_el1 = val;
				}
				return;
			case 2:
				if(crm == 0 && op2 == 0) {
					cpu->ttbr0_el1 = val;
					cpu_flush_tlb(cpu);
				} else if(crm == 0 && op2 == 1) {
					/* KPTI flips TTBR1 between the trampoline and
					 * kernel pgd on every exception return; both map
					 * the entry text identically, so cached blocks
					 * stay valid.  Only the TLB needs flushing --
					 * invalidating the whole JIT cache here would
					 * force a full recompile ~100x/s. */
					cpu->ttbr1_el1 = val;
					cpu_flush_tlb(cpu);
				} else if(crm == 0 && op2 == 2) {
					if(val != cpu->tcr_el1) {
						cpu->tcr_el1 = val;
						cpu_flush_tlb(cpu);
						jit_invalidate_all();
					}
				}
				return;
			case 4:
				if(crm == 0 && op2 == 0) { cpu->spsr_el1 = val; return; }
				if(crm == 0 && op2 == 1) { cpu->elr_el1 = val; return; }
				if(crm == 1 && op2 == 0) { cpu->sp_el[0] = val; return; }
				if(crm == 1 && op2 == 1) { cpu->sp_el[1] = val; return; }
				return;
			case 5:
				if(crm == 2 && op2 == 0) { cpu->esr_el1 = val; return; }
				return;
			case 6:
				if(crm == 0 && op2 == 0) { cpu->far_el1 = val; return; }
				return;
			case 10:
				if(crm == 2 && op2 == 0) {
					/* MAIR only changes memory attributes, not
					 * translations or code semantics. */
					cpu->mair_el1 = val;
					cpu_flush_tlb(cpu);
				}
				return;
			case 12:
				if(crm == 0 && op2 == 0) { cpu->vbar_el1 = val; return; }
				return;
			case 13:
				if(crm == 0 && op2 == 1) {
					cpu->contextidr_el1 = (uint32_t)val;
					return;
				}
				if(crm == 0 && op2 == 4) { cpu->tpidr_el1 = val; return; }
				return;
			case 14:
				if(crm == 1 && op2 == 0) { cpu->cntkctl_el1 = val; return; }
				return;
			default:
				return;
		}
	}
}

/* ---- MMU / memory translation -------------------------------------- */

/* Precompute the JIT fast-path flags in the high nibble of tlb[].perms
 * (the low nibble keeps the architectural perms):
 *   0x10 fast load at EL0       0x20 fast load at EL1
 *   0x40 fast store at EL0      0x80 fast store at EL1
 * "fast" needs a RAM-backed page (jit_fast bit0); stores also need a
 * writable page that is not a live code page (jit_fast bit1, notdirty). */
static inline uint8_t tlb_perms_byte(uint8_t perms, uint8_t jf) {
	uint8_t p = perms;
	if(jf & 1u) {
		p |= 0x20u;
		if(perms & 2u)
			p |= 0x10u;
		if(!(jf & 2u) && !(perms & 1u)) {
			p |= 0x80u;
			if(perms & 2u)
				p |= 0x40u;
		}
	}
	return p;
}

void cpu_flush_tlb(ewvm_cpu_t* cpu) {
	if(cpu == NULL)
		return;
	for(int i = 0; i < CPU_TLB_SIZE; i++) {
		cpu->tlb[i].valid = 0;
		cpu->tlb[i].jit_fast = 0;
		cpu->tlb[i].perms = 0;
	}
	cpu->tlb_gen++;
}

static inline int mmu_on(const ewvm_cpu_t* cpu) {
	return (cpu->sctlr_el1 & 1u) != 0;
}

EWVM_INLINE int perm_ok(const ewvm_cpu_t* cpu, uint8_t perms, int write,
		int exec) {
	int el = (int)PSTATE_EL(cpu->pstate);
	if(el == 0) {
		if((perms & 2u) == 0)
			return 0;
		if(write && (perms & 1u))
			return 0;
		if(exec && (perms & 4u))
			return 0;
	} else {
		if(write && (perms & 1u))
			return 0;
		if(exec && (perms & 8u))
			return 0;
	}
	return 1;
}

static int mmu_walk(ewvm_cpu_t* cpu, uint64_t va, uint64_t* pa,
		uint8_t* perms_out) {
	uint64_t tcr = cpu->tcr_el1;
	uint32_t t0sz = (uint32_t)(tcr & 0x3f);
	uint32_t t1sz = (uint32_t)((tcr >> 16) & 0x3f);
	uint64_t ttbr;
	uint32_t tsz;
	int upper = 0;
	if(t1sz != 0 && t0sz != 0) {
		upper = (va >> (64 - t1sz)) != 0;
	} else if(t1sz != 0 && t0sz == 0) {
		upper = 1;
	}
	if(upper) {
		tsz = t1sz;
		ttbr = cpu->ttbr1_el1;
		if(((tcr >> 30) & 3u) != 2u) { /* TG1: 2 = 4KB */
			cpu->abort_dfsr = 0x04;
			return -1;
		}
	} else {
		tsz = t0sz;
		ttbr = cpu->ttbr0_el1;
		if(((tcr >> 14) & 3u) != 0) {
			cpu->abort_dfsr = 0x04;
			return -1;
		}
	}
	if(tsz < 16 || tsz > 48) {
		cpu->abort_dfsr = 0x04;
		return -1;
	}
	uint32_t va_bits = 64 - tsz;
	int start_level = 4 - (int)((va_bits - 12 + 8) / 9);
	if(start_level < 0)
		start_level = 0;
	if(start_level > 3)
		start_level = 3;
	uint64_t table = ttbr & OA_MASK;
	if(table == 0) {
		cpu->abort_dfsr = 0x04;
		return -1;
	}
	for(int level = start_level; level < 4; level++) {
		unsigned shift = 12 + 9 * (3 - level);
		uint64_t idx = (va >> shift) & 0x1ff;
		uint64_t desc = mem_read(cpu->vm, table + idx * 8, 8);
		if((desc & 1u) == 0) {
			cpu->abort_dfsr = 0x04 + (uint32_t)level;
			return -1;
		}
		uint32_t dtype = (uint32_t)(desc & 3u);
		if(dtype == 1u) { /* block */
			if(level == 3) {
				cpu->abort_dfsr = 0x04 + (uint32_t)level;
				return -1;
			}
			unsigned bshift = 12 + 9 * (3 - level);
			uint64_t block_size = 1ULL << bshift;
			uint64_t oa = (desc & OA_MASK) & ~(block_size - 1);
			*pa = oa | (va & (block_size - 1));
			uint8_t perms = 0;
			if(desc & (1ULL << 7)) perms |= 1;  /* AP[2] RO */
			if(desc & (1ULL << 6)) perms |= 2;  /* AP[1] EL0 */
			if(desc & (1ULL << 54)) perms |= 4; /* UXN */
			if(desc & (1ULL << 53)) perms |= 8; /* PXN */
			*perms_out = perms;
			return 0;
		}
		if(dtype == 3u) {
			if(level == 3) { /* page */
				*pa = (desc & OA_MASK) | (va & 0xfffu);
				uint8_t perms = 0;
				if(desc & (1ULL << 7)) perms |= 1;
				if(desc & (1ULL << 6)) perms |= 2;
				if(desc & (1ULL << 54)) perms |= 4;
				if(desc & (1ULL << 53)) perms |= 8;
				*perms_out = perms;
				return 0;
			}
			table = desc & OA_MASK;
			continue;
		}
		cpu->abort_dfsr = 0x04 + (uint32_t)level;
		return -1;
	}
	cpu->abort_dfsr = 0x04;
	return -1;
}

static int cpu_translate(ewvm_cpu_t* cpu, uint64_t va, int write, int exec,
		uint64_t* pa_out) {
	if(!mmu_on(cpu)) {
		*pa_out = va;
		return 0;
	}
	uint64_t vpage = va >> 12;
	uint32_t idx = (uint32_t)(vpage & (CPU_TLB_SIZE - 1));
	ewvm_tlb_entry_t* e = &cpu->tlb[idx];
	if(e->valid && e->vpage == vpage) {
		if(!perm_ok(cpu, e->perms, write, exec)) {
			cpu->abort_dfsr = 0x0f;
			return -1;
		}
		*pa_out = (e->ppage << 12) | (va & PAGE_MASK);
		return 0;
	}
	uint64_t pa = 0;
	uint8_t perms = 0;
	if(mmu_walk(cpu, va, &pa, &perms) != 0)
		return -1;
	e->vpage = vpage;
	e->ppage = pa >> 12;
	e->asid = 0;
	e->valid = 1;
	e->jit_fast = 0;
	e->host_page = 0;
	if(cpu->vm != NULL && cpu->vm->ram != NULL) {
		uint64_t pp = (pa >> 12) << 12;
		uint64_t rb = cpu->vm->ram_base;
		uint64_t rs = cpu->vm->ram_size;
		if(pp >= rb && pp - rb <= rs && rs - (pp - rb) >= 4096) {
			e->host_page = (uint64_t)(uintptr_t)(cpu->vm->ram +
					(pp - rb));
			e->jit_fast = 1;
			/* notdirty: a page with live JIT translations keeps loads
			 * fast but forces stores through the slow path so code
			 * writes invalidate the translation (jit_fast bit1). */
			if(jit_is_code_page(cpu, pp))
				e->jit_fast |= 2;
		}
	}
	e->perms = tlb_perms_byte(perms, e->jit_fast);
	if(!perm_ok(cpu, perms, write, exec)) {
		cpu->abort_dfsr = 0x0f;
		return -1;
	}
	*pa_out = pa;
	return 0;
}

static inline int ram_fast_read(ewvm_cpu_t* cpu, uint64_t pa, unsigned size,
		uint64_t* out) {
	ewvm_vm_t* vm = cpu->vm;
	uint8_t* ram = vm->ram;
	if(ram == NULL || pa < vm->ram_base)
		return 0;
	uint64_t off = pa - vm->ram_base;
	if(off > vm->ram_size || vm->ram_size - off < (uint64_t)size)
		return 0;
	const uint8_t* p = ram + off;
	switch(size) {
		case 1: *out = p[0]; return 1;
		case 2: *out = (uint64_t)p[0] | ((uint64_t)p[1] << 8); return 1;
		case 4: {
			uint32_t v;
			memcpy(&v, p, 4);
			*out = v;
			return 1;
		}
		case 8: {
			uint64_t v;
			memcpy(&v, p, 8);
			*out = v;
			return 1;
		}
	}
	return 0;
}

static inline int ram_fast_write(ewvm_cpu_t* cpu, uint64_t pa, unsigned size,
		uint64_t val) {
	ewvm_vm_t* vm = cpu->vm;
	uint8_t* ram = vm->ram;
	if(ram == NULL || pa < vm->ram_base)
		return 0;
	uint64_t off = pa - vm->ram_base;
	if(off > vm->ram_size || vm->ram_size - off < (uint64_t)size)
		return 0;
	uint8_t* p = ram + off;
	switch(size) {
		case 1: p[0] = (uint8_t)val; return 1;
		case 2:
			p[0] = (uint8_t)val;
			p[1] = (uint8_t)(val >> 8);
			return 1;
		case 4: {
			uint32_t v = (uint32_t)val;
			memcpy(p, &v, 4);
			return 1;
		}
		case 8:
			memcpy(p, &val, 8);
			return 1;
	}
	return 0;
}

/* TLB fast path shared by instruction fetch and data accesses; falls back
 * to the full page-table walk (cpu_translate) on a miss. */
static inline int tlb_fast_translate(ewvm_cpu_t* cpu, uint64_t va,
		int write, int exec, uint64_t* pa) {
	if(!mmu_on(cpu)) {
		*pa = va;
		return 0;
	}
	uint64_t vpage = va >> 12;
	uint32_t idx = (uint32_t)(vpage & (CPU_TLB_SIZE - 1));
	ewvm_tlb_entry_t* e = &cpu->tlb[idx];
	if(e->valid && e->vpage == vpage) {
		if(!perm_ok(cpu, e->perms, write, exec)) {
			cpu->abort_dfsr = 0x0f;
			return -1;
		}
		*pa = (e->ppage << 12) | (va & PAGE_MASK);
		return 0;
	}
	return cpu_translate(cpu, va, write, exec, pa);
}

static int va_read(ewvm_cpu_t* cpu, uint64_t va, unsigned size,
		uint64_t* out) {
	uint64_t pa;
	if(tlb_fast_translate(cpu, va, 0, 0, &pa) != 0)
		return -1;
	if(ram_fast_read(cpu, pa, size, out))
		return 0;
	*out = mem_read(cpu->vm, pa, size);
	return 0;
}
static int va_write(ewvm_cpu_t* cpu, uint64_t va, unsigned size,
		uint64_t val) {
	uint64_t pa;
	if(tlb_fast_translate(cpu, va, 1, 0, &pa) != 0)
		return -1;
	/* notdirty: invalidate JIT translations if this store hits code. */
	jit_note_write(cpu, pa, size);
	/* A plain store anywhere in the exclusive reservation granule clears
	 * the local monitor. Hardware tracks a cache-line-sized range, not
	 * just the exact reserved bytes: a store to an adjacent field in the
	 * same line (e.g. page->_mapcount beside _refcount) must invalidate
	 * the reservation, otherwise a following STXR succeeds over a stale
	 * value and silently loses the update. */
	if(cpu->excl_valid) {
		uint64_t gstart = cpu->excl_addr & ~63ULL;
		uint64_t gend = (cpu->excl_addr + cpu->excl_size + 63ULL) &
			~63ULL;
		if(pa < gend && gstart < pa + size)
			cpu->excl_valid = 0;
	}
	if(!ram_fast_write(cpu, pa, size, val))
		mem_write(cpu->vm, pa, val, size);
	return 0;
}
static int va_fetch(ewvm_cpu_t* cpu, uint64_t va, uint32_t* insn) {
	uint64_t pa;
	if(tlb_fast_translate(cpu, va, 0, 1, &pa) != 0)
		return -1;
	uint64_t v = 0;
	if(ram_fast_read(cpu, pa, 4, &v))
		*insn = (uint32_t)v;
	else
		*insn = (uint32_t)mem_read(cpu->vm, pa, 4);
	return 0;
}

/* Exported for the JIT compiler (instruction fetch without fault side effects) */
int cpu_va_fetch(ewvm_cpu_t* cpu, uint64_t va, uint32_t* insn) {
	return va_fetch(cpu, va, insn);
}

/* Exported for the JIT: translate a guest VA to a physical address (exec). */
int cpu_va_to_pa(ewvm_cpu_t* cpu, uint64_t va, uint64_t* pa) {
	return tlb_fast_translate(cpu, va, 0, 1, pa);
}

/* JIT slow-path helper: translate va (filling the software TLB on a miss)
 * and return the host pointer for the access, or 0 on any fault/MMIO so
 * the generated code falls back to the interpreter for that one
 * instruction.  Keeps TLB misses inside native code instead of forcing a
 * full block exit + interpret + re-entry round trip.  No fault side
 * effects: the interpreter re-executes the instruction and delivers the
 * abort properly. */
uint64_t cpu_tlb_refill(ewvm_cpu_t* cpu, uint64_t va, unsigned size,
		int write) {
	uint64_t pa;
	if(!mmu_on(cpu)) {
		pa = va;
	} else {
		uint64_t vpage = va >> 12;
		uint32_t idx = (uint32_t)(vpage & (CPU_TLB_SIZE - 1));
		ewvm_tlb_entry_t* e = &cpu->tlb[idx];
		if(e->valid && e->vpage == vpage) {
			if(!perm_ok(cpu, e->perms, write, 0))
				return 0;
			pa = (e->ppage << 12) | (va & PAGE_MASK);
		} else {
			uint8_t perms = 0;
			if(mmu_walk(cpu, va, &pa, &perms) != 0)
				return 0;
			if(!perm_ok(cpu, perms, write, 0))
				return 0;
			e->vpage = vpage;
			e->ppage = pa >> 12;
			e->asid = 0;
			e->valid = 1;
			e->jit_fast = 0;
			e->host_page = 0;
			ewvm_vm_t* vm = cpu->vm;
			if(vm != NULL && vm->ram != NULL) {
				uint64_t pp = (pa >> 12) << 12;
				uint64_t rb = vm->ram_base;
				uint64_t rs = vm->ram_size;
				if(pp >= rb && pp - rb <= rs &&
						rs - (pp - rb) >= 4096) {
					e->host_page = (uint64_t)(uintptr_t)
						(vm->ram + (pp - rb));
					e->jit_fast = 1;
					if(jit_is_code_page(cpu, pp))
						e->jit_fast |= 2;
				}
			}
			e->perms = tlb_perms_byte(perms, e->jit_fast);
		}
		if(write)
			jit_note_write(cpu, pa, size);
	}
	ewvm_vm_t* vm = cpu->vm;
	if(vm->ram == NULL || pa < vm->ram_base)
		return 0;
	uint64_t off = pa - vm->ram_base;
	if(off > vm->ram_size || vm->ram_size - off < (uint64_t)size)
		return 0;
	return (uint64_t)(uintptr_t)(vm->ram + off);
}

/* JIT fast path for single-register load/store exclusive (LDXR/STXR and
 * their acquire/release forms).  Runs without fault side effects and
 * returns 0 once the instruction completed, or 1 to let the JIT fall back
 * to the interpreter for this instruction (fault, MMIO, page crossing,
 * store to a code page).  On the fallback path no architectural state has
 * been modified yet. */
int cpu_jit_excl(ewvm_cpu_t* cpu, uint32_t insn) {
	int size = (int)((insn >> 30) & 3u);
	int o2 = (int)((insn >> 23) & 1u);
	int L = (int)((insn >> 22) & 1u);
	int o1 = (int)((insn >> 21) & 1u);
	int rs = (int)((insn >> 16) & 31u);
	int rn = (int)((insn >> 5) & 31u);
	int rt = (int)(insn & 31u);
	unsigned bytes = 1u << size;
	if(o2 != 0 || o1 != 0)
		return 1;
	uint64_t base = get_x(cpu, rn);
	if((base & PAGE_MASK) + (uint64_t)bytes > 0x1000ULL)
		return 1;
	if(L) {
		uint64_t pa;
		if(tlb_fast_translate(cpu, base, 0, 0, &pa) != 0)
			return 1;
		uint64_t v = 0;
		if(!ram_fast_read(cpu, pa, bytes, &v))
			return 1;
		cpu->excl_valid = 1;
		cpu->excl_addr = pa;
		cpu->excl_size = bytes;
		set_x(cpu, rt, v);
		return 0;
	}
	uint64_t pa = 0;
	int tr = tlb_fast_translate(cpu, base, 0, 0, &pa) == 0;
	int ok = tr && cpu->excl_valid && cpu->excl_addr == pa &&
		cpu->excl_size == bytes;
	if(ok) {
		uint64_t wpa = 0;
		if(tlb_fast_translate(cpu, base, 1, 0, &wpa) != 0)
			return 1;
		if(jit_is_code_page(cpu, wpa))
			return 1;
	}
	cpu->excl_valid = 0;
	if(ok)
		(void)va_write(cpu, base, bytes, get_x(cpu, rt));
	set_x(cpu, rs, ok ? 0 : 1);
	return 0;
}

/* JIT helper: read a scalar system register for an MRS instruction.
 * Pure read (no architectural state changes); mirrors the interpreter. */
uint64_t cpu_jit_mrs(ewvm_cpu_t* cpu, uint32_t insn) {
        uint32_t op0 = (insn >> 19) & 3u;
        uint32_t op1 = (insn >> 16) & 7u;
        uint32_t crn = (insn >> 12) & 0xFu;
        uint32_t crm = (insn >> 8) & 0xFu;
        uint32_t op2 = (insn >> 5) & 7u;
        return sysreg_read(cpu, op0, op1, crn, crm, op2);
}

/* ---- exceptions ---------------------------------------------------- */

static void take_exception(ewvm_cpu_t* cpu, uint32_t type, uint32_t esr,
		uint64_t far, uint64_t elr) {
	/* Exception entry clears the local exclusive monitor (as on real
	 * hardware); otherwise an IRQ between LDXR and STXR could let the
	 * store "succeed" over a concurrent update and silently lose it. */
	cpu->excl_valid = 0;
	int from_el0 = PSTATE_EL(cpu->pstate) == 0;
	uint64_t base;
	if(from_el0)
		base = 0x400;
	else
		base = (cpu->pstate & 1u) ? 0x200 : 0x000;
	cpu->elr_el1 = elr;
	cpu->spsr_el1 = cpu->pstate;
	if(type == 0) {
		cpu->esr_el1 = esr;
		cpu->far_el1 = far;
	}
	cpu->pstate = (cpu->pstate & 0xF0000000u) |
		PSTATE_D | PSTATE_A | PSTATE_I | PSTATE_F | PSTATE_MODE_EL1h;
	cpu->pc = cpu->vbar_el1 + base + (uint64_t)type * 0x80;
}

static void data_abort(ewvm_cpu_t* cpu, uint64_t elr, uint64_t va,
		int write, int exec) {
	int from_el0 = PSTATE_EL(cpu->pstate) == 0;
	uint32_t ec; /* exception class */
	if(exec)
		ec = from_el0 ? 0x20 : 0x21;
	else
		ec = from_el0 ? 0x24 : 0x25;
	uint32_t dfsr = cpu->abort_dfsr & 0x3fu;
	if(dfsr == 0)
		dfsr = 0x04;
	uint32_t esr = (ec << 26) | (1u << 25) |
		(write ? (1u << 6) : 0u) | dfsr;
	take_exception(cpu, 0, esr, va, elr);
}

int cpu_take_irq(ewvm_cpu_t* cpu) {
	if(cpu->vm->gic == NULL)
		return 0;
	if((cpu->pstate & PSTATE_I) != 0)
		return 0;
	if(!gic_pending(cpu->vm->gic))
		return 0;
	take_exception(cpu, 1, 0, 0, cpu->pc);
	return 1;
}

/* ---- lifecycle ----------------------------------------------------- */

void cpu_init(ewvm_vm_t* vm, ewvm_cpu_t* cpu) {
	memset(cpu, 0, sizeof(*cpu));
	cpu->vm = vm;
	cpu->cntfrq_el0 = TIMER_FREQ;
	cpu->ctr_el0 = 0x84448004ULL;
	cpu->midr_el1 = 0x410fd034ULL;      /* Cortex-A53 */
	cpu->mpidr_el1 = 0x80000000ULL;
	cpu->id_aa64pfr0_el1 = 0x0000000000f00011ULL; /* FP present, no AdvSIMD */
	cpu->sctlr_el1 = 0x30d00800ULL;
	cpu->vbar_el1 = 0;
}

void cpu_reset(ewvm_cpu_t* cpu, uint32_t pstate, uint64_t pc,
		uint64_t x0) {
	cpu->pstate = pstate;
	cpu->pc = pc;
	cpu->x[0] = x0;
	cpu->wfi = 0;
	cpu->halted = 0;
	cpu->poweroff = 0;
	cpu->reset = 0;
	cpu->fault = 0;
	cpu->sctlr_el1 = 0x30d00800ULL;
	cpu->elr_el1 = 0;
	cpu->spsr_el1 = 0;
	cpu->cntv_ctl = 0;
	cpu->cntp_ctl = 0;
	cpu->excl_valid = 0;
	cpu->excl_addr = 0;
	cpu->excl_size = 0;
	cpu_flush_tlb(cpu);
	jit_flush();
}

/* ---- instruction execution ----------------------------------------- */

static int undefined_insn(ewvm_cpu_t* cpu, uint64_t cur_pc) {
	uint32_t esr = (0x00u << 26) | (1u << 25); /* unknown reason */
	take_exception(cpu, 0, esr, 0, cur_pc);
	return -1;
}

static int fp_trap(ewvm_cpu_t* cpu, uint64_t cur_pc) {
	uint32_t esr = (0x00u << 26) | (1u << 25); /* undefined instruction */
	take_exception(cpu, 0, esr, 0, cur_pc);
	return -1;
}

static int ld_mem(ewvm_cpu_t* cpu, uint64_t cur_pc, uint64_t addr,
		unsigned size, uint64_t* out) {
	if((addr & PAGE_MASK) + (uint64_t)size <= 0x1000ULL) {
		if(va_read(cpu, addr, size, out) != 0) {
			data_abort(cpu, cur_pc, addr, 0, 0);
			return -1;
		}
		return 0;
	}
	/* Access straddles a page boundary: translate each byte. */
	uint64_t val = 0;
	for(unsigned i = 0; i < size; i++) {
		uint64_t b = 0;
		if(va_read(cpu, addr + (uint64_t)i, 1, &b) != 0) {
			data_abort(cpu, cur_pc, addr + (uint64_t)i, 0, 0);
			return -1;
		}
		val |= (b & 0xffULL) << (8u * i);
	}
	*out = val;
	return 0;
}

static int st_mem(ewvm_cpu_t* cpu, uint64_t cur_pc, uint64_t addr,
		unsigned size, uint64_t val) {
	if((addr & PAGE_MASK) + (uint64_t)size <= 0x1000ULL) {
		if(va_write(cpu, addr, size, val) != 0) {
			data_abort(cpu, cur_pc, addr, 1, 0);
			return -1;
		}
		return 0;
	}
	for(unsigned i = 0; i < size; i++) {
		uint64_t b = (val >> (8u * i)) & 0xffULL;
		if(va_write(cpu, addr + (uint64_t)i, 1, b) != 0) {
			data_abort(cpu, cur_pc, addr + (uint64_t)i, 1, 0);
			return -1;
		}
	}
	return 0;
}

/* ---- FP/SIMD helpers ----------------------------------------------- */

static unsigned v_esize_log2(uint32_t imm5) {
	if(imm5 == 0)
		return 0xffu;
	unsigned low = imm5 & (0u - imm5);
	unsigned l = 0;
	while(low > 1u) {
		low >>= 1;
		l++;
	}
	if(l > 3u)
		return 0xffu;
	return l;
}

static uint64_t v_el_get(const ewvm_cpu_t* cpu, int r, unsigned esz,
		unsigned index) {
	unsigned bit = index << (3u + esz);
	int w = (int)(bit >> 6);
	unsigned off = bit & 63u;
	uint64_t v = cpu->v[r][w] >> off;
	unsigned bits = 8u << esz;
	if(bits < 64u)
		v &= (1ULL << bits) - 1ULL;
	return v;
}

static void v_el_set(ewvm_cpu_t* cpu, int r, unsigned esz,
		unsigned index, uint64_t val) {
	unsigned bit = index << (3u + esz);
	int w = (int)(bit >> 6);
	unsigned off = bit & 63u;
	unsigned bits = 8u << esz;
	uint64_t raw = val;
	if(bits < 64u)
		raw &= (1ULL << bits) - 1ULL;
	uint64_t mask = (bits >= 64u) ? ~0ULL :
		(((1ULL << bits) - 1ULL) << off);
	cpu->v[r][w] = (cpu->v[r][w] & ~mask) | ((raw << off) & mask);
}

static int ld_vec(ewvm_cpu_t* cpu, uint64_t cur_pc, uint64_t addr,
		unsigned bytes, int rt) {
	uint64_t lo = 0, hi = 0;
	if(bytes == 16u) {
		if(ld_mem(cpu, cur_pc, addr, 8, &lo) != 0)
			return -1;
		if(ld_mem(cpu, cur_pc, addr + 8, 8, &hi) != 0)
			return -1;
	} else {
		if(ld_mem(cpu, cur_pc, addr, bytes, &lo) != 0)
			return -1;
	}
	cpu->v[rt][0] = lo;
	cpu->v[rt][1] = hi;
	return 0;
}

static int st_vec(ewvm_cpu_t* cpu, uint64_t cur_pc, uint64_t addr,
		unsigned bytes, int rt) {
	if(bytes == 16u) {
		if(st_mem(cpu, cur_pc, addr, 8, cpu->v[rt][0]) != 0)
			return -1;
		if(st_mem(cpu, cur_pc, addr + 8, 8, cpu->v[rt][1]) != 0)
			return -1;
		return 0;
	}
	return st_mem(cpu, cur_pc, addr, bytes, cpu->v[rt][0]);
}

static int exec_vec_ldst_single(ewvm_cpu_t* cpu, uint32_t insn,
		uint64_t cur_pc) {
	int size = (int)((insn >> 30) & 3u);
	int opc = (int)((insn >> 22) & 3u);
	int rt = (int)(insn & 31u);
	int rn = (int)((insn >> 5) & 31u);
	unsigned bytes;
	if(opc == 2 || opc == 3) {
		if(size != 0)
			return undefined_insn(cpu, cur_pc);
		bytes = 16u;
	} else {
		bytes = 1u << (unsigned)size;
	}
	int load = (opc == 1 || opc == 3);
	uint64_t base = (rn == 31) ? get_sp(cpu) : cpu->x[rn];
	uint32_t b25_24 = (insn >> 24) & 3u;
	uint64_t addr;
	int wback = 0;
	uint64_t wbval = 0;
	if(b25_24 == 1u) {
		uint64_t imm12 = (insn >> 10) & 0xFFFu;
		addr = base + imm12 * bytes;
	} else if(b25_24 == 0u && ((insn >> 21) & 1u) != 0) {
		if(((insn >> 10) & 3u) != 2u)
			return undefined_insn(cpu, cur_pc);
		int rm = (int)((insn >> 16) & 31u);
		int option = (int)((insn >> 13) & 7u);
		int S = (int)((insn >> 12) & 1u);
		if(option != 2 && option != 3 && option != 6 && option != 7)
			return undefined_insn(cpu, cur_pc);
		unsigned scale = (bytes == 16u) ? 4u : (unsigned)size;
		uint64_t off = extend_val(get_x(cpu, rm), option,
				S ? scale : 0u, 1);
		addr = base + off;
	} else if(b25_24 == 0u) {
		int mode = (int)((insn >> 10) & 3u);
		int64_t imm9 = sext((insn >> 12) & 0x1FFu, 9);
		addr = (mode == 1) ? base : (uint64_t)((int64_t)base + imm9);
		if(mode == 1 || mode == 3) {
			wback = 1;
			wbval = (uint64_t)((int64_t)base + imm9);
		}
	} else {
		return undefined_insn(cpu, cur_pc);
	}
	if(load) {
		if(ld_vec(cpu, cur_pc, addr, bytes, rt) != 0)
			return -1;
	} else {
		if(st_vec(cpu, cur_pc, addr, bytes, rt) != 0)
			return -1;
	}
	if(wback)
		set_rsp(cpu, rn, wbval);
	return 0;
}

/* ---- data processing: immediate ------------------------------------ */

static int exec_dp_imm(ewvm_cpu_t* cpu, uint32_t insn, uint64_t cur_pc) {
	int sf = is64(insn);
	uint64_t m = dmask(sf);
	uint32_t b28_24 = (insn >> 24) & 0x1Fu;
	int rd = (int)(insn & 31u);

	if(b28_24 == 0x10u) { /* ADR / ADRP */
		int op = (int)((insn >> 31) & 1u);
		uint64_t immlo = (insn >> 29) & 3u;
		uint64_t immhi = (insn >> 5) & 0x7FFFFu;
		int64_t imm = sext((immhi << 2) | immlo, 21);
		uint64_t base = op ? (cur_pc & ~0xfffULL) : cur_pc;
		uint64_t val = op ? (base + ((uint64_t)imm << 12))
			: (base + (uint64_t)imm);
		set_x(cpu, rd, val);
		return 0;
	}
	if(b28_24 == 0x11u) { /* add/sub immediate */
		int op = (int)((insn >> 30) & 1u);
		int S = (int)((insn >> 29) & 1u);
		int sh = (int)((insn >> 22) & 3u);
		if(sh > 1)
			return undefined_insn(cpu, cur_pc);
		uint64_t imm12 = (insn >> 10) & 0xFFFu;
		uint64_t imm = sh ? (imm12 << 12) : imm12;
		int rn = (int)((insn >> 5) & 31u);
		uint64_t a = (rn == 31) ? get_sp(cpu) : cpu->x[rn];
		a &= m;
		uint32_t nzcv = 0;
		uint64_t res = add_with_carry(a, imm, sf, op, op, &nzcv);
		res &= m;
		if(S)
			set_nzcv(cpu, nzcv);
		if(rd == 31) {
			if(!S)
				set_sp(cpu, res);
		} else {
			cpu->x[rd] = res;
		}
		return 0;
	}
	if(b28_24 == 0x12u) {
		if(((insn >> 23) & 1u) == 0) { /* logical immediate */
			int opc = (int)((insn >> 29) & 3u);
			uint32_t N = (insn >> 22) & 1u;
			uint32_t immr = (insn >> 16) & 0x3Fu;
			uint32_t imms = (insn >> 10) & 0x3Fu;
			int rn = (int)((insn >> 5) & 31u);
			uint64_t imm = 0;
			if(decode_bitmask(N, imms, immr, sf, &imm) != 0)
				return undefined_insn(cpu, cur_pc);
			uint64_t a = get_x(cpu, rn) & m;
			uint64_t res;
			switch(opc) {
				case 0: res = a & imm; break;
				case 1: res = a | imm; break;
				case 2: res = a ^ imm; break;
				default: res = a & imm; break;
			}
			res &= m;
			if(opc == 3) {
				uint32_t n = (uint32_t)((res >> (sf ? 63 : 31)) & 1u);
				uint32_t z = res == 0 ? 1u : 0u;
				set_nzcv(cpu, (n << 3) | (z << 2));
			}
			set_x(cpu, rd, res);
			return 0;
		}
		/* move wide immediate */
		int opc = (int)((insn >> 29) & 3u);
		int hw = (int)((insn >> 21) & 3u);
		uint64_t imm16 = (insn >> 5) & 0xFFFFu;
		unsigned shift = (unsigned)hw * 16u;
		if(shift >= (unsigned)(sf ? 64 : 32))
			return undefined_insn(cpu, cur_pc);
		uint64_t imm = imm16 << shift;
		uint64_t res;
		switch(opc) {
			case 0: /* MOVN */
				res = (~imm) & m;
				break;
			case 2: /* MOVZ */
				res = imm & m;
				break;
			case 3: /* MOVK */
				res = ((get_x(cpu, rd) & ~(0xFFFFULL << shift)) |
						imm) & m;
				break;
			default:
				return undefined_insn(cpu, cur_pc);
		}
		set_x(cpu, rd, res);
		return 0;
	}
	if(b28_24 == 0x13u) {
		if(((insn >> 23) & 1u) == 0) { /* bitfield */
			int opc = (int)((insn >> 29) & 3u);
			uint32_t N = (insn >> 22) & 1u;
			uint32_t immr = (insn >> 16) & 0x3Fu;
			uint32_t imms = (insn >> 10) & 0x3Fu;
			int rn = (int)((insn >> 5) & 31u);
			if((int)N != sf || opc == 3)
				return undefined_insn(cpu, cur_pc);
			uint64_t dst = get_x(cpu, rd);
			uint64_t src = get_x(cpu, rn);
			uint64_t res = bitfield_move(opc, dst, src,
					immr, imms, sf);
			set_x(cpu, rd, res & m);
			return 0;
		}
		/* extract */
		uint32_t N = (insn >> 22) & 1u;
		if((int)N != sf || ((insn >> 21) & 1u) != 0 ||
				((insn >> 29) & 3u) != 0)
			return undefined_insn(cpu, cur_pc);
		unsigned lsb = (insn >> 10) & 0x3Fu;
		if(!sf && lsb >= 32)
			return undefined_insn(cpu, cur_pc);
		int rm = (int)((insn >> 16) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		uint64_t rnv = get_x(cpu, rn) & m;
		uint64_t rmv = get_x(cpu, rm) & m;
		uint64_t res;
		if(lsb == 0) {
			res = rnv;
		} else {
			unsigned nb = sf ? 64u : 32u;
			res = ((rmv >> lsb) |
				(rnv << (nb - lsb))) & m;
		}
		set_x(cpu, rd, res);
		return 0;
	}
	return undefined_insn(cpu, cur_pc);
}

/* ---- branches, exceptions, system instructions --------------------- */

static int exec_branch_sys(ewvm_cpu_t* cpu, uint32_t insn, uint64_t cur_pc) {
	uint64_t next = cur_pc + 4;
	uint32_t b31_24 = (insn >> 24) & 0xFFu;

	/* conditional branch */
	if(b31_24 == 0x54u) {
		if(((insn >> 4) & 1u) != 0)
			return undefined_insn(cpu, cur_pc);
		int cond = (int)(insn & 0xFu);
		int64_t imm = sext((insn >> 5) & 0x7FFFFu, 19) << 2;
		if(cond_holds(cpu, cond))
			cpu->pc = cur_pc + (uint64_t)imm;
		return 0;
	}
	/* compare and branch (CBZ/CBNZ) */
	if((insn & 0x7E000000u) == 0x34000000u) {
		int op = (int)((insn >> 24) & 1u);
		int sf = is64(insn);
		uint64_t imm = (uint64_t)sext((insn >> 5) & 0x7FFFFu, 19) << 2;
		uint64_t v = get_x(cpu, (int)(insn & 31u)) & dmask(sf);
		if((op == 0 && v == 0) || (op == 1 && v != 0))
			cpu->pc = cur_pc + imm;
		return 0;
	}
	/* test and branch (TBZ/TBNZ) */
	if((insn & 0x7E000000u) == 0x36000000u) {
		int op = (int)((insn >> 24) & 1u);
		int bitpos = (int)((((insn >> 31) & 1u) << 5) |
				((insn >> 19) & 0x1Fu));
		uint64_t imm = (uint64_t)sext((insn >> 5) & 0x3FFFu, 14) << 2;
		uint64_t v = get_x(cpu, (int)(insn & 31u));
		int bit = (int)((v >> bitpos) & 1u);
		if((op == 0 && bit == 0) || (op == 1 && bit != 0))
			cpu->pc = cur_pc + imm;
		return 0;
	}
	/* unconditional branch immediate B/BL */
	if((insn & 0x7C000000u) == 0x14000000u) {
		int link = (int)((insn >> 31) & 1u);
		int64_t imm = sext(insn & 0x3FFFFFFu, 26) << 2;
		if(link)
			set_x(cpu, 30, cur_pc + 4);
		cpu->pc = cur_pc + (uint64_t)imm;
		return 0;
	}
	/* exception generation */
	if(b31_24 == 0xD4u) {
		uint32_t opc = (insn >> 21) & 7u;
		uint32_t imm16 = (insn >> 5) & 0xFFFFu;
		uint32_t op2 = (insn >> 2) & 7u;
		uint32_t LL = insn & 3u;
		if(opc == 0 && op2 == 0) {
			if(LL == 1) { /* SVC */
				uint32_t esr = (0x15u << 26) |
					(1u << 25) | imm16;
				take_exception(cpu, 0, esr, 0, next);
				return -1;
			}
			if(LL == 2 || LL == 3) { /* HVC / SMC => PSCI */
				int64_t r = machine_psci(cpu->vm,
					cpu->x[0], cpu->x[1], cpu->x[2],
					cpu->x[3], cpu->x[4]);
				cpu->x[0] = (uint64_t)r;
				return 0;
			}
			return undefined_insn(cpu, cur_pc);
		}
		if(opc == 1 && op2 == 0 && LL == 0) { /* BRK */
			uint32_t esr = (0x3Cu << 26) | (1u << 25) |
				0xF2000000u | imm16;
			take_exception(cpu, 0, esr, 0, cur_pc);
			return -1;
		}
		if(opc == 2 && op2 == 0 && LL == 0) { /* HLT */
			cpu->halted = 1;
			cpu->fault_pc = cur_pc;
			cpu->fault_esr = (0x3Cu << 26) | (1u << 25) |
				0xF2000000u | imm16;
			return -1;
		}
		return undefined_insn(cpu, cur_pc);
	}
	/* ERET */
	if(insn == 0xD69F03E0u) {
		uint32_t ps = (uint32_t)cpu->spsr_el1;
		uint64_t target = cpu->elr_el1;
		cpu->excl_valid = 0;
		cpu->pstate = ps;
		cpu->pc = target;
		return 0;
	}
	/* unconditional branch register: BR/BLR/RET */
	if((insn & 0xFE000000u) == 0xD6000000u) {
		uint32_t opc = (insn >> 21) & 7u;
		if(((insn >> 16) & 0x1Fu) == 0x1Fu &&
				((insn >> 10) & 0x3Fu) == 0 &&
				(insn & 0x1Fu) == 0) {
			uint64_t target = get_x(cpu,
					(int)((insn >> 5) & 31u));
			if(opc == 0) { /* BR */
				cpu->pc = target;
				return 0;
			}
			if(opc == 1) { /* BLR */
				set_x(cpu, 30, next);
				cpu->pc = target;
				return 0;
			}
			if(opc == 2) { /* RET */
				cpu->pc = target;
				return 0;
			}
		}
		return undefined_insn(cpu, cur_pc);
	}
	/* system instructions: MSR/MRS/hints/barriers/SYS */
	if((insn & 0xFFC00000u) == 0xD5000000u) {
		int L = (int)((insn >> 21) & 1u);
		uint32_t op0 = (insn >> 19) & 3u;
		uint32_t op1 = (insn >> 16) & 7u;
		uint32_t crn = (insn >> 12) & 0xFu;
		uint32_t crm = (insn >> 8) & 0xFu;
		uint32_t op2 = (insn >> 5) & 7u;
		int rt = (int)(insn & 31u);
		if(op0 == 0) {
			if(op1 == 3 && crn == 4 && L == 0 && rt == 31) {
				if(op2 == 6) { /* MSR daifset */
					uint32_t bits = 0;
					if(crm & 1u) bits |= PSTATE_F;
					if(crm & 2u) bits |= PSTATE_I;
					if(crm & 4u) bits |= PSTATE_A;
					if(crm & 8u) bits |= PSTATE_D;
					cpu->pstate |= bits;
					return 0;
				}
				if(op2 == 7) { /* MSR daifclr */
					uint32_t bits = 0;
					if(crm & 1u) bits |= PSTATE_F;
					if(crm & 2u) bits |= PSTATE_I;
					if(crm & 4u) bits |= PSTATE_A;
					if(crm & 8u) bits |= PSTATE_D;
					cpu->pstate &= ~bits;
					return 0;
				}
				return undefined_insn(cpu, cur_pc);
			}
			if(op1 == 0 && crn == 4 && L == 0 && rt == 31) {
				if(op2 == 5) { /* MSR spsel */
					cpu->pstate = (cpu->pstate & ~1u) |
						(crm & 1u);
					return 0;
				}
				if(op2 == 4) { /* MSR pan */
					cpu->pstate =
						(cpu->pstate &
						 ~(1u << 22)) |
						((crm & 1u) << 22);
					return 0;
				}
				return undefined_insn(cpu, cur_pc);
			}
			if(op1 == 3 && crn == 2) { /* hints */
				if(op2 == 3) {
					cpu->wfi = 1;
				}
				return 0;
			}
			if(op1 == 3 && crn == 3) { /* barriers + CLREX */
				if(crm == 2 && op2 == 7)
					cpu->excl_valid = 0;
				return 0;
			}
			return 0; /* other unallocated SYS forms: nop */
		}
		if(op0 == 1) { /* SYS: cache/TLB maintenance */
			if((insn & 0xFFFFFFE0u) == 0xD50B7420u) {
				/* DC ZVA: zero 64 bytes */
				uint64_t va = get_x(cpu, rt) & ~63ULL;
				for(int i = 0; i < 64; i += 8) {
					if(va_write(cpu, va + (uint64_t)i,
							8, 0) != 0) {
						data_abort(cpu, cur_pc,
							va, 1, 0);
						return -1;
					}
				}
				return 0;
			}
			if(crn == 8) /* TLBI */
				cpu_flush_tlb(cpu);
			else if(crn == 7 && crm == 5) { /* IC IVAU / IALLU */
			        if(op2 == 1) jit_invalidate_page(cpu, get_x(cpu, rt));
			        /* IALLU: notdirty tracking already invalidated translations
			         * when the code was written, so no full flush is needed. */
			} else if(crn == 7 && crm == 1) { /* IC IALLUIS */
			        /* notdirty tracking handles code writes; no full flush. */
			}
			return 0;
		}
		/* register MRS / MSR */
		if(L) {
			uint64_t v = sysreg_read(cpu, op0, op1, crn,
					crm, op2);
			if(rt != 31)
				set_x(cpu, rt, v);
		} else {
			uint64_t v = get_x(cpu, rt);
			sysreg_write(cpu, op0, op1, crn, crm, op2, v);
		}
		return 0;
	}
	return undefined_insn(cpu, cur_pc);
}

/* ---- loads and stores ---------------------------------------------- */

static int single_load(ewvm_cpu_t* cpu, uint64_t cur_pc, uint64_t addr,
		int size, int opc, int rt) {
	unsigned bytes = 1u << size;
	uint64_t raw = 0;
	if(ld_mem(cpu, cur_pc, addr, bytes, &raw) != 0)
		return -1;
	uint64_t val;
	if(opc == 1) {
		val = raw; /* LDR: zero-extend for sub-word/word */
	} else if(opc == 2) {
		if(size == 0)
			val = (uint64_t)(uint32_t)(int32_t)(int8_t)raw;
		else if(size == 1)
			val = (uint64_t)(uint32_t)(int32_t)(int16_t)raw;
		else if(size == 2)
			val = (uint64_t)(int64_t)(int32_t)(uint32_t)raw;
		else
			return undefined_insn(cpu, cur_pc);
	} else if(opc == 3) {
		if(size == 0)
			val = (uint64_t)(int64_t)(int8_t)raw;
		else if(size == 1)
			val = (uint64_t)(int64_t)(int16_t)raw;
		else
			return undefined_insn(cpu, cur_pc);
	} else {
		return undefined_insn(cpu, cur_pc);
	}
	set_x(cpu, rt, val);
	return 0;
}

static int exec_exclusive(ewvm_cpu_t* cpu, uint32_t insn, uint64_t cur_pc) {
	int size = (int)((insn >> 30) & 3u);
	int o2 = (int)((insn >> 23) & 1u);
	int L = (int)((insn >> 22) & 1u);
	int o1 = (int)((insn >> 21) & 1u);
	int rs = (int)((insn >> 16) & 31u);
	int rt2 = (int)((insn >> 10) & 31u);
	int rn = (int)((insn >> 5) & 31u);
	int rt = (int)(insn & 31u);
	unsigned bytes = 1u << size;
	uint64_t base = get_x(cpu, rn);

	if(o2 == 0 && o1 == 0) { /* LDXR/STXR and acquire/release forms */
		if(L) {
			uint64_t v = 0;
			if(ld_mem(cpu, cur_pc, base, bytes, &v) != 0)
				return -1;
			set_x(cpu, rt, v);
			uint64_t pa;
			if(cpu_translate(cpu, base, 0, 0, &pa) == 0) {
				cpu->excl_valid = 1;
				cpu->excl_addr = pa;
				cpu->excl_size = bytes;
			}
		} else {
			uint64_t pa;
			/* Translate with read perms only to obtain the PA for the
			 * monitor comparison (must match the LDXR read translate).
			 * The actual store below performs the write-permission check
			 * and raises a data abort on a RO/COW page; pre-checking write
			 * here would swallow that fault and livelock the retry loop. */
			int ok = cpu_translate(cpu, base, 0, 0, &pa) == 0 &&
				cpu->excl_valid &&
				cpu->excl_addr == pa &&
				cpu->excl_size == bytes;
			cpu->excl_valid = 0;
			if(ok) {
				if(st_mem(cpu, cur_pc, base, bytes,
						get_x(cpu, rt)) != 0)
					return -1;
			}
			set_x(cpu, rs, ok ? 0 : 1);
		}
		return 0;
	}
	if(o2 == 0 && o1 == 1) { /* pair exclusive LDXP/STXP */
		uint64_t addr2 = base + bytes;
		if(L) {
			uint64_t v1 = 0, v2 = 0;
			if(ld_mem(cpu, cur_pc, base, bytes, &v1) != 0)
				return -1;
			if(ld_mem(cpu, cur_pc, addr2, bytes, &v2) != 0)
				return -1;
			set_x(cpu, rt, v1);
			set_x(cpu, rt2, v2);
			uint64_t pa;
			if(cpu_translate(cpu, base, 0, 0, &pa) == 0) {
				cpu->excl_valid = 1;
				cpu->excl_addr = pa;
				cpu->excl_size = bytes * 2u;
			}
		} else {
			uint64_t pa;
			int ok = cpu_translate(cpu, base, 0, 0, &pa) == 0 &&
				cpu->excl_valid &&
				cpu->excl_addr == pa &&
				cpu->excl_size == bytes * 2u;
			cpu->excl_valid = 0;
			if(ok) {
				if(st_mem(cpu, cur_pc, base, bytes,
						get_x(cpu, rt)) != 0)
					return -1;
				if(st_mem(cpu, cur_pc, addr2, bytes,
						get_x(cpu, rt2)) != 0)
					return -1;
			}
			set_x(cpu, rs, ok ? 0 : 1);
		}
		return 0;
	}
	if(o2 == 1 && o1 == 0) { /* ordered LDAR/STLR */
		if(L) {
			uint64_t v = 0;
			if(ld_mem(cpu, cur_pc, base, bytes, &v) != 0)
				return -1;
			set_x(cpu, rt, v);
		} else {
			if(st_mem(cpu, cur_pc, base, bytes,
					get_x(cpu, rt)) != 0)
				return -1;
		}
		return 0;
	}
	return undefined_insn(cpu, cur_pc);
}

static int exec_pair(ewvm_cpu_t* cpu, uint32_t insn, uint64_t cur_pc) {
	int opc = (int)((insn >> 30) & 3u);
	int V = (int)((insn >> 26) & 1u);
	if(opc == 3)
		return undefined_insn(cpu, cur_pc);
	if(((insn >> 25) & 1u) != 0)
		return undefined_insn(cpu, cur_pc);
	int mode = (int)((insn >> 23) & 3u);
	int L = (int)((insn >> 22) & 1u);
	if(!V && opc == 1 && L == 0)
		return undefined_insn(cpu, cur_pc);
	int64_t imm7 = sext((insn >> 15) & 0x7Fu, 7);
	int rt2 = (int)((insn >> 10) & 31u);
	int rn = (int)((insn >> 5) & 31u);
	int rt = (int)(insn & 31u);
	unsigned esize;
	if(V)
		esize = (opc == 0) ? 4u : (opc == 1) ? 8u : 16u;
	else
		esize = (opc == 2) ? 8u : 4u;
	int64_t off = imm7 * (int64_t)esize;
	uint64_t base = (rn == 31) ? get_sp(cpu) : cpu->x[rn];
	uint64_t addr = (mode == 1) ? base : (uint64_t)((int64_t)base + off);
	if(V) {
		if(L) {
			if(ld_vec(cpu, cur_pc, addr, esize, rt) != 0)
				return -1;
			if(ld_vec(cpu, cur_pc, addr + esize, esize, rt2) != 0)
				return -1;
		} else {
			if(st_vec(cpu, cur_pc, addr, esize, rt) != 0)
				return -1;
			if(st_vec(cpu, cur_pc, addr + esize, esize, rt2) != 0)
				return -1;
		}
		if(mode == 1 || mode == 3)
			set_rsp(cpu, rn, (uint64_t)((int64_t)base + off));
		return 0;
	}
	if(L) {
		uint64_t v1 = 0, v2 = 0;
		if(ld_mem(cpu, cur_pc, addr, esize, &v1) != 0)
			return -1;
		if(ld_mem(cpu, cur_pc, addr + esize, esize, &v2) != 0)
			return -1;
		if(opc == 1) { /* LDPSW */
			v1 = (uint64_t)(int64_t)(int32_t)(uint32_t)v1;
			v2 = (uint64_t)(int64_t)(int32_t)(uint32_t)v2;
		} else if(opc == 0) {
			v1 &= 0xffffffffULL;
			v2 &= 0xffffffffULL;
		}
		set_x(cpu, rt, v1);
		set_x(cpu, rt2, v2);
		if(mode == 1 || mode == 3)
			set_rsp(cpu, rn, (uint64_t)((int64_t)base + off));
	} else {
		if(st_mem(cpu, cur_pc, addr, esize, get_x(cpu, rt)) != 0)
			return -1;
		if(st_mem(cpu, cur_pc, addr + esize, esize, get_x(cpu, rt2)) != 0)
			return -1;
		if(mode == 1 || mode == 3)
			set_rsp(cpu, rn, (uint64_t)((int64_t)base + off));
	}
	return 0;
}

static int exec_ldst(ewvm_cpu_t* cpu, uint32_t insn, uint64_t cur_pc) {
	uint32_t bits29_27 = (insn >> 27) & 7u;

	/* load/store exclusive, ordered */
	if(((insn >> 24) & 0x3Fu) == 0x08u)
		return exec_exclusive(cpu, insn, cur_pc);

	/* load/store pair */
	if(bits29_27 == 5u)
		return exec_pair(cpu, insn, cur_pc);

	/* load register literal */
	if(bits29_27 == 3u) {
		if(((insn >> 24) & 3u) != 0)
			return undefined_insn(cpu, cur_pc);
		int opc = (int)((insn >> 30) & 3u);
		uint64_t imm = (uint64_t)sext((insn >> 5) & 0x7FFFFu, 19) << 2;
		uint64_t addr = cur_pc + imm;
		int rt = (int)(insn & 31u);
		if(((insn >> 26) & 1u) != 0) {
			unsigned bytes;
			if(opc == 0)
				bytes = 4u;
			else if(opc == 1)
				bytes = 8u;
			else if(opc == 2)
				bytes = 16u;
			else
				return undefined_insn(cpu, cur_pc);
			if(ld_vec(cpu, cur_pc, addr, bytes, rt) != 0)
				return -1;
			return 0;
		}
		if(opc == 3)
			return 0; /* PRFM literal */
		if(opc == 0) {
			uint64_t v = 0;
			if(ld_mem(cpu, cur_pc, addr, 4, &v) != 0)
				return -1;
			set_x(cpu, rt, (uint32_t)v);
		} else if(opc == 1) {
			uint64_t v = 0;
			if(ld_mem(cpu, cur_pc, addr, 8, &v) != 0)
				return -1;
			set_x(cpu, rt, v);
		} else {
			uint64_t v = 0;
			if(ld_mem(cpu, cur_pc, addr, 4, &v) != 0)
				return -1;
			set_x(cpu, rt, (uint64_t)(int64_t)(int32_t)(uint32_t)v);
		}
		return 0;
	}

	/* load/store single register */
	if(bits29_27 == 7u) {
		int size = (int)((insn >> 30) & 3u);
		int V = (int)((insn >> 26) & 1u);
		if(V)
			return exec_vec_ldst_single(cpu, insn, cur_pc);
		int opc = (int)((insn >> 22) & 3u);
		int rt = (int)(insn & 31u);
		int rn = (int)((insn >> 5) & 31u);
		unsigned bytes = 1u << size;
		if(size == 3 && opc == 2)
			return 0; /* PRFM */
		if((size == 3 && opc == 3) || (size == 2 && opc == 3))
			return undefined_insn(cpu, cur_pc);
		uint64_t base = (rn == 31) ? get_sp(cpu) : cpu->x[rn];
		uint32_t b25_24 = (insn >> 24) & 3u;
		if(b25_24 == 1u) { /* unsigned immediate offset */
			uint64_t imm12 = (insn >> 10) & 0xFFFu;
			uint64_t addr = base + imm12 * bytes;
			if(opc == 0) {
				if(st_mem(cpu, cur_pc, addr, bytes,
						get_x(cpu, rt)) != 0)
					return -1;
				return 0;
			}
			return single_load(cpu, cur_pc, addr, size, opc, rt);
		}
		if(b25_24 == 0u) {
			if(((insn >> 21) & 1u) != 0) { /* register offset */
				if(((insn >> 10) & 3u) != 2u)
					return undefined_insn(cpu, cur_pc);
				int rm = (int)((insn >> 16) & 31u);
				int option = (int)((insn >> 13) & 7u);
				int S = (int)((insn >> 12) & 1u);
				if(option != 2 && option != 3 &&
						option != 6 && option != 7)
					return undefined_insn(cpu, cur_pc);
				uint64_t off = extend_val(get_x(cpu, rm),
					option, S ? (unsigned)size : 0u, 1);
				uint64_t addr = base + off;
				if(opc == 0) {
					if(st_mem(cpu, cur_pc, addr, bytes,
							get_x(cpu, rt)) != 0)
						return -1;
					return 0;
				}
				return single_load(cpu, cur_pc, addr,
						size, opc, rt);
			}
			/* unscaled / post-index / unprivileged / pre-index */
			int mode = (int)((insn >> 10) & 3u);
			int64_t imm9 = sext((insn >> 12) & 0x1FFu, 9);
			uint64_t addr = (mode == 1) ? base :
				(uint64_t)((int64_t)base + imm9);
			if(opc == 0) {
				if(st_mem(cpu, cur_pc, addr, bytes,
						get_x(cpu, rt)) != 0)
					return -1;
			} else {
				if(single_load(cpu, cur_pc, addr, size,
						opc, rt) != 0)
					return -1;
			}
			if(mode == 1 || mode == 3)
				set_rsp(cpu, rn,
					(uint64_t)((int64_t)base + imm9));
			return 0;
		}
		return undefined_insn(cpu, cur_pc);
	}
	return undefined_insn(cpu, cur_pc);
}

/* ---- data processing: register ------------------------------------- */

static int exec_dp_reg(ewvm_cpu_t* cpu, uint32_t insn, uint64_t cur_pc) {
	int sf = is64(insn);
	uint64_t m = dmask(sf);
	uint32_t b28_24 = (insn >> 24) & 0x1Fu;

	/* logical shifted register */
	if(b28_24 == 0x0Au) {
		int opc = (int)((insn >> 29) & 3u);
		int shift = (int)((insn >> 22) & 3u);
		int N = (int)((insn >> 21) & 1u);
		int rm = (int)((insn >> 16) & 31u);
		unsigned imm6 = (insn >> 10) & 0x3Fu;
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		if(!sf && (imm6 & 32u) != 0)
			return undefined_insn(cpu, cur_pc);
		uint64_t op2 = shift_val(get_x(cpu, rm), shift, imm6, sf) & m;
		if(N)
			op2 = (~op2) & m;
		uint64_t lhs = get_x(cpu, rn) & m;
		uint64_t res;
		switch(opc) {
			case 0: res = lhs & op2; break;
			case 1: res = lhs | op2; break;
			case 2: res = lhs ^ op2; break;
			default: res = lhs & op2; break;
		}
		res &= m;
		if(opc == 3) {
			uint32_t n = (uint32_t)((res >> (sf ? 63 : 31)) & 1u);
			uint32_t z = res == 0 ? 1u : 0u;
			set_nzcv(cpu, (n << 3) | (z << 2));
		}
		set_x(cpu, rd, res);
		return 0;
	}

	/* add/sub shifted or extended register */
	if(b28_24 == 0x0Bu) {
		int op = (int)((insn >> 30) & 1u);
		int S = (int)((insn >> 29) & 1u);
		int bit21 = (int)((insn >> 21) & 1u);
		int rm = (int)((insn >> 16) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t op2;
		if(bit21 == 0) {
			int shift = (int)((insn >> 22) & 3u);
			unsigned imm6 = (insn >> 10) & 0x3Fu;
			if(!sf && (imm6 & 32u) != 0)
				return undefined_insn(cpu, cur_pc);
			op2 = shift_val(get_x(cpu, rm), shift, imm6, sf) & m;
		} else {
			int option = (int)((insn >> 13) & 7u);
			unsigned imm3 = (insn >> 10) & 7u;
			if(imm3 > 4)
				return undefined_insn(cpu, cur_pc);
			op2 = extend_val(get_x(cpu, rm), option, imm3, sf) & m;
		}
		uint64_t a = (bit21 == 1 && rn == 31) ?
			get_sp(cpu) : get_x(cpu, rn);
		a &= m;
		uint32_t nzcv = 0;
		uint64_t res = add_with_carry(a, op2, sf, op, op, &nzcv);
		res &= m;
		if(S)
			set_nzcv(cpu, nzcv);
		if(bit21 == 1) {
			if(rd == 31) {
				if(!S)
					set_sp(cpu, res);
			} else {
				cpu->x[rd] = res;
			}
		} else {
			set_x(cpu, rd, res);
		}
		return 0;
	}

	/* add/sub with carry */
	if((insn & 0x1FE0FC00u) == 0x1A000000u) {
		int op = (int)((insn >> 30) & 1u);
		int S = (int)((insn >> 29) & 1u);
		int rm = (int)((insn >> 16) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint32_t carry_in = (get_nzcv(cpu) >> 1) & 1u;
		uint32_t nzcv = 0;
		uint64_t res = add_with_carry(get_x(cpu, rn) & m,
			get_x(cpu, rm) & m, sf, carry_in, op, &nzcv);
		res &= m;
		if(S)
			set_nzcv(cpu, nzcv);
		set_x(cpu, rd, res);
		return 0;
	}

	/* conditional select */
	if((insn & 0x1FE00000u) == 0x1A800000u) {
		int op = (int)((insn >> 30) & 1u);
		int S = (int)((insn >> 29) & 1u);
		int rm = (int)((insn >> 16) & 31u);
		int cond = (int)((insn >> 12) & 0xFu);
		int o2 = (int)((insn >> 10) & 3u);
		if(S != 0 || (o2 & 2) != 0)
			return undefined_insn(cpu, cur_pc);
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t res;
		if(cond_holds(cpu, cond)) {
			res = get_x(cpu, rn);
		} else {
			res = get_x(cpu, rm);
			if(op)
				res = (~res) & m;
			if(o2 & 1)
				res = (res + 1) & m;
		}
		set_x(cpu, rd, res & m);
		return 0;
	}

	/* conditional compare */
	if((insn & 0x1FE00400u) == 0x1A400000u) {
		int op = (int)((insn >> 30) & 1u);
		int S = (int)((insn >> 29) & 1u);
		int is_imm = (int)((insn >> 11) & 1u);
		int cond = (int)((insn >> 12) & 0xFu);
		int rn = (int)((insn >> 5) & 31u);
		uint32_t nzcv_imm = insn & 0xFu;
		if(S != 1 || ((insn >> 4) & 1u) != 0)
			return undefined_insn(cpu, cur_pc);
		uint64_t op2;
		if(is_imm) {
			op2 = (uint64_t)((insn >> 16) & 31u);
		} else {
			op2 = get_x(cpu, (int)((insn >> 16) & 31u)) & m;
		}
		if(cond_holds(cpu, cond)) {
			uint32_t nzcv = 0;
			uint64_t a = get_x(cpu, rn) & m;
			(void)add_with_carry(a, op2 & m, sf, op,
					op ? 1 : 0, &nzcv);
			set_nzcv(cpu, nzcv);
		} else {
			set_nzcv(cpu, nzcv_imm);
		}
		return 0;
	}

	/* data processing (2 source): UDIV/SDIV/LSLV/LSRV/ASRV/RORV */
	if((insn & 0x5FE00000u) == 0x1AC00000u) {
		int rm = (int)((insn >> 16) & 31u);
		int opcode = (int)((insn >> 10) & 0x3Fu);
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t a = get_x(cpu, rn) & m;
		uint64_t b = get_x(cpu, rm) & m;
		uint64_t res;
		switch(opcode) {
			case 2: /* UDIV */
				if(b == 0)
					res = 0;
				else if(sf)
					res = a / b;
				else
					res = (uint32_t)a / (uint32_t)b;
				break;
			case 3: /* SDIV */
				if(b == 0) {
					res = 0;
				} else if(sf) {
					if((int64_t)b == -1)
						res = 0 - a;
					else
						res = (uint64_t)((int64_t)a /
							(int64_t)b);
				} else {
					uint32_t ua = (uint32_t)a;
					uint32_t ub = (uint32_t)b;
					if((int32_t)ub == -1)
						res = 0u - ua;
					else
						res = (uint32_t)
							((int32_t)ua /
							 (int32_t)ub);
				}
				break;
			case 8: /* LSLV */
				res = sf ? (a << (b & 63u)) :
					(uint64_t)((uint32_t)a <<
						(b & 31u));
				break;
			case 9: /* LSRV */
				res = sf ? (a >> (b & 63u)) :
					(uint64_t)((uint32_t)a >>
						(b & 31u));
				break;
			case 10: /* ASRV */
				if(sf)
					res = (uint64_t)((int64_t)a >>
							(b & 63u));
				else
					res = (uint64_t)(uint32_t)
						((int32_t)(uint32_t)a >>
						 (b & 31u));
				break;
			case 11: /* RORV */
				if(sf)
					res = ror_bits(a,
						(unsigned)(b & 63u), 64);
				else
					res = ror_bits((uint32_t)a,
						(unsigned)(b & 31u), 32);
				break;
			default:
				return undefined_insn(cpu, cur_pc);
		}
		set_x(cpu, rd, res & m);
		return 0;
	}

	/* data processing (1 source): RBIT/REV16/REV32/REV/CLZ/CLS */
	if((insn & 0x5FE00000u) == 0x5AC00000u) {
		int opcode = (int)((insn >> 10) & 0x3Fu);
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t a = get_x(cpu, rn) & m;
		unsigned nbits = sf ? 64u : 32u;
		uint64_t res;
		switch(opcode) {
			case 0: { /* RBIT */
				res = 0;
				for(unsigned i = 0; i < nbits; i++)
					if((a >> i) & 1u)
						res |= 1ULL << (nbits - 1u - i);
				break;
			}
			case 1: { /* REV16 */
				res = 0;
				for(unsigned i = 0; i < nbits; i += 16u) {
					uint64_t h = (a >> i) & 0xFFFFu;
					uint64_t r = ((h & 0xFFu) << 8) |
						((h >> 8) & 0xFFu);
					res |= r << i;
				}
				break;
			}
			case 2: { /* REV32 */
				res = 0;
				for(unsigned i = 0; i < nbits; i += 32u) {
					uint32_t w = (uint32_t)
						((a >> i) & 0xFFFFFFFFULL);
					uint32_t r = ((w & 0xFFu) << 24) |
						((w & 0xFF00u) << 8) |
						((w >> 8) & 0xFF00u) |
						((w >> 24) & 0xFFu);
					res |= (uint64_t)r << i;
				}
				break;
			}
			case 3: { /* REV */
				res = 0;
				for(unsigned i = 0; i < nbits; i += 8u) {
					uint64_t b = (a >> i) & 0xFFu;
					res |= b << (nbits - 8u - i);
				}
				break;
			}
			case 4: { /* CLZ */
				res = 0;
				for(unsigned i = 0; i < nbits; i++) {
					if((a >> (nbits - 1u - i)) & 1u)
						break;
					res++;
				}
				break;
			}
			case 5: { /* CLS */
				uint64_t sign = (a >> (nbits - 1u)) & 1u;
				uint64_t v = sign ? ((~a) & m) : a;
				res = 0;
				for(unsigned i = 0; i < nbits; i++) {
					if((v >> (nbits - 1u - i)) & 1u)
						break;
					res++;
				}
				if(res > 0)
					res--;
				break;
			}
			default:
				return undefined_insn(cpu, cur_pc);
		}
		set_x(cpu, rd, res & m);
		return 0;
	}

	/* data processing (3 source): multiply / multiply-add */
	if((insn & 0x1F000000u) == 0x1B000000u) {
		int op31 = (int)((insn >> 21) & 7u);
		int rm = (int)((insn >> 16) & 31u);
		int o0 = (int)((insn >> 15) & 1u);
		int ra = (int)((insn >> 10) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t a = get_x(cpu, rn) & m;
		uint64_t b = get_x(cpu, rm) & m;
		if(op31 == 0) {
			uint64_t prod = sf ? (a * b) :
				(uint64_t)((uint32_t)(a * b));
			uint64_t acc = get_x(cpu, ra) & m;
			uint64_t res = o0 ? (acc - prod) : (acc + prod);
			set_x(cpu, rd, res & m);
			return 0;
		}
		if(!sf)
			return undefined_insn(cpu, cur_pc);
		if(op31 == 1 || op31 == 5) {
			uint64_t prod;
			if(op31 == 1) {
				int64_t sa = (int64_t)(int32_t)(uint32_t)a;
				int64_t sb = (int64_t)(int32_t)(uint32_t)b;
				prod = (uint64_t)(sa * sb);
			} else {
				uint64_t ua = (uint64_t)(uint32_t)a;
				uint64_t ub = (uint64_t)(uint32_t)b;
				prod = ua * ub;
			}
			uint64_t acc = get_x(cpu, ra);
			uint64_t res = o0 ? (acc - prod) : (acc + prod);
			set_x(cpu, rd, res);
			return 0;
		}
		if(op31 == 2 || op31 == 6) {
			if(o0 != 0 || ra != 31)
				return undefined_insn(cpu, cur_pc);
			uint64_t high;
			if(op31 == 2) {
				__int128 p = (__int128)(int64_t)a *
						(int64_t)b;
				high = (uint64_t)((unsigned __int128)p >> 64);
			} else {
				unsigned __int128 p =
					(unsigned __int128)a *
					(unsigned __int128)b;
				high = (uint64_t)(p >> 64);
			}
			set_x(cpu, rd, high);
			return 0;
		}
		return undefined_insn(cpu, cur_pc);
	}
	return undefined_insn(cpu, cur_pc);
}

/* ---- scalar FP helpers --------------------------------------------- */

static inline float fp_u2f(uint32_t u) {
	float f;
	memcpy(&f, &u, sizeof(f));
	return f;
}
static inline uint32_t fp_f2u(float f) {
	uint32_t u;
	memcpy(&u, &f, sizeof(u));
	return u;
}
static inline double fp_u2d(uint64_t u) {
	double d;
	memcpy(&d, &u, sizeof(d));
	return d;
}
static inline uint64_t fp_d2u(double d) {
	uint64_t u;
	memcpy(&u, &d, sizeof(u));
	return u;
}

static float fp_sqrt_s(float x) {
#if defined(__aarch64__)
	float r;
	__asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
	return r;
#else
	return __builtin_sqrtf(x);
#endif
}
static double fp_sqrt_d(double x) {
#if defined(__aarch64__)
	double r;
	__asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x));
	return r;
#else
	return __builtin_sqrt(x);
#endif
}
static float fp_fma_s(float a, float b, float c) {
#if defined(__aarch64__)
	float r;
	__asm__("fmadd %s0, %s1, %s2, %s3"
		: "=w"(r) : "w"(a), "w"(b), "w"(c));
	return r;
#else
	return __builtin_fmaf(a, b, c);
#endif
}
static double fp_fma_d(double a, double b, double c) {
#if defined(__aarch64__)
	double r;
	__asm__("fmadd %d0, %d1, %d2, %d3"
		: "=w"(r) : "w"(a), "w"(b), "w"(c));
	return r;
#else
	return __builtin_fma(a, b, c);
#endif
}

/* Round finite x to an integral value using FP rounding mode:
 * 0 nearest-even, 1 +inf, 2 -inf, 3 toward zero. */
static double fp_round_int(double x, int rmode, int ties_away) {
	if(x != x)
		return x;
	if(x >= 9223372036854775808.0 || x <= -9223372036854775808.0)
		return x;
	int64_t i = (int64_t)x;
	double t = (double)i;
	double frac = x - t;
	if(frac == 0.0)
		return t;
	if(rmode == 3)
		return t;
	if(rmode == 1)
		return frac > 0.0 ? t + 1.0 : t;
	if(rmode == 2)
		return frac < 0.0 ? t - 1.0 : t;
	if(frac > 0.5 || frac < -0.5)
		return frac > 0.0 ? t + 1.0 : t - 1.0;
	if(frac == 0.5 || frac == -0.5) {
		if(ties_away || (i & 1))
			return frac > 0.0 ? t + 1.0 : t - 1.0;
		return t;
	}
	return t;
}

static uint64_t fp_to_int(double x, int is_unsigned, int rmode,
		int ties_away, int sf) {
	if(x != x)
		return 0;
	double r = fp_round_int(x, rmode, ties_away);
	if(is_unsigned) {
		if(r < 0.0)
			return 0;
		if(sf) {
			if(r >= 18446744073709551616.0)
				return ~0ULL;
			return (uint64_t)r;
		}
		if(r >= 4294967296.0)
			return 0xFFFFFFFFULL;
		return (uint32_t)r;
	}
	if(sf) {
		if(r < -9223372036854775808.0)
			return 0x8000000000000000ULL;
		if(r >= 9223372036854775808.0)
			return 0x7FFFFFFFFFFFFFFFULL;
		return (uint64_t)(int64_t)r;
	}
	if(r < -2147483648.0)
		return (uint64_t)(uint32_t)0x80000000u;
	if(r >= 2147483648.0)
		return 0x7FFFFFFFULL;
	return (uint64_t)(uint32_t)(int32_t)r;
}

static uint32_t fp_cmp_nzcv(double a, double b) {
	if(a != a || b != b)
		return 0x3u;
	if(a == b)
		return 0x6u;
	if(a < b)
		return 0x8u;
	return 0x2u;
}

static uint64_t fp_maxmin_bits(uint64_t a, uint64_t b, int type,
		int is_max, int is_nm) {
	uint64_t signmask = type ? (1ULL << 63) : (1ULL << 31);
	double va = type ? fp_u2d(a) : (double)fp_u2f((uint32_t)a);
	double vb = type ? fp_u2d(b) : (double)fp_u2f((uint32_t)b);
	int na = (va != va);
	int nb = (vb != vb);
	if(na || nb) {
		if(is_nm) {
			if(na && nb)
				return type ? 0x7FF8000000000000ULL :
					0x7FC00000ULL;
			return na ? b : a;
		}
		return type ? 0x7FF8000000000000ULL : 0x7FC00000ULL;
	}
	if(va == vb) {
		int sa = (a & signmask) != 0;
		int sb = (b & signmask) != 0;
		if(is_max)
			return (!sa) ? a : ((!sb) ? b : a);
		return sa ? a : (sb ? b : a);
	}
	if(is_max)
		return va > vb ? a : b;
	return va < vb ? a : b;
}

/* ---- FP/SIMD data processing --------------------------------------- */

static int exec_fp_simd(ewvm_cpu_t* cpu, uint32_t insn, uint64_t cur_pc) {
	int rd = (int)(insn & 31u);
	int rn = (int)((insn >> 5) & 31u);
	/* scalar FP <-> general register moves (used as bit moves) */
	if((insn & 0xFFFFFC00u) == 0x1E260000u) { /* FMOV Wd, Sn */
		set_x(cpu, rd, (uint32_t)cpu->v[rn][0]);
		return 0;
	}
	if((insn & 0xFFFFFC00u) == 0x9E660000u) { /* FMOV Xd, Dn */
		set_x(cpu, rd, cpu->v[rn][0]);
		return 0;
	}
	if((insn & 0xFFFFFC00u) == 0x9EAF0000u) { /* FMOV Vd.D[1], Xn */
		cpu->v[rd][1] = get_x(cpu, rn);
		return 0;
	}
	if((insn & 0xFFFFFC00u) == 0x9EAE0000u) { /* FMOV Xd, Vn.D[1] */
		set_x(cpu, rd, cpu->v[rn][1]);
		return 0;
	}
	if((insn & 0xFFFFFC00u) == 0x1E270000u) { /* FMOV Sd, Wn */
		cpu->v[rd][0] = (uint64_t)(uint32_t)get_x(cpu, rn);
		cpu->v[rd][1] = 0;
		return 0;
	}
	if((insn & 0xFFFFFC00u) == 0x9E670000u) { /* FMOV Dd, Xn */
		cpu->v[rd][0] = get_x(cpu, rn);
		cpu->v[rd][1] = 0;
		return 0;
	}
	if((insn & 0xFFFFFC00u) == 0x1E204000u) { /* FMOV Sd, Sn */
		cpu->v[rd][0] = (uint32_t)cpu->v[rn][0];
		cpu->v[rd][1] = 0;
		return 0;
	}
	if((insn & 0xFFFFFC00u) == 0x1E604000u) { /* FMOV Dd, Dn */
		cpu->v[rd][0] = cpu->v[rn][0];
		cpu->v[rd][1] = 0;
		return 0;
	}
	int sf = (int)((insn >> 31) & 1u);
	int ftype = (int)((insn >> 22) & 1u); /* 0 single, 1 double */

	/* scalar FP fused multiply-add (3 source) */
	if((insn & 0xFF000000u) == 0x1F000000u) {
		int rm = (int)((insn >> 16) & 31u);
		int ra = (int)((insn >> 10) & 31u);
		int o1 = (int)((insn >> 21) & 1u);
		int o0 = (int)((insn >> 15) & 1u);
		if(ftype == 0) {
			float a = fp_u2f((uint32_t)cpu->v[rn][0]);
			float b = fp_u2f((uint32_t)cpu->v[rm][0]);
			float c = fp_u2f((uint32_t)cpu->v[ra][0]);
			float r;
			if(!o1 && !o0)
				r = fp_fma_s(a, b, c);
			else if(!o1)
				r = fp_fma_s(-a, b, c);
			else if(!o0)
				r = -fp_fma_s(a, b, c);
			else
				r = fp_fma_s(a, b, -c);
			cpu->v[rd][0] = fp_f2u(r);
			cpu->v[rd][1] = 0;
		} else {
			double a = fp_u2d(cpu->v[rn][0]);
			double b = fp_u2d(cpu->v[rm][0]);
			double c = fp_u2d(cpu->v[ra][0]);
			double r;
			if(!o1 && !o0)
				r = fp_fma_d(a, b, c);
			else if(!o1)
				r = fp_fma_d(-a, b, c);
			else if(!o0)
				r = -fp_fma_d(a, b, c);
			else
				r = fp_fma_d(a, b, -c);
			cpu->v[rd][0] = fp_d2u(r);
			cpu->v[rd][1] = 0;
		}
		return 0;
	}

	if((insn & 0x7F800000u) == 0x1E000000u) {
		/* scalar FP one-source */
		if((insn & 0xFFA07C00u) == 0x1E204000u) {
			int opc = (int)((insn >> 15) & 0x3Fu);
			int t = (int)((insn >> 22) & 1u);
			uint64_t bits = t ? cpu->v[rn][0] :
				(uint32_t)cpu->v[rn][0];
			switch(opc) {
			case 0: /* FMOV */
				break;
			case 1: /* FABS */
				bits &= ~(t ? (1ULL << 63) : (1ULL << 31));
				break;
			case 2: /* FNEG */
				bits ^= t ? (1ULL << 63) : (1ULL << 31);
				break;
			case 3: /* FSQRT */
				if(t)
					bits = fp_d2u(fp_sqrt_d(fp_u2d(bits)));
				else
					bits = fp_f2u(fp_sqrt_s(
						fp_u2f((uint32_t)bits)));
				break;
			case 4: /* FCVT Sd, Dn */
			case 5: /* FCVT Dd, Sn */
				if(opc == 4) {
					bits = fp_f2u((float)fp_u2d(bits));
					t = 0;
				} else {
					bits = fp_d2u((double)fp_u2f(
						(uint32_t)bits));
					t = 1;
				}
				break;
			case 8: case 9: case 10: case 11:
			case 12: case 14: case 15: {
				int rmode;
				int ties_away = 0;
				switch(opc) {
				case 8: case 14: rmode = 0; break;
				case 9: rmode = 1; break;
				case 10: rmode = 2; break;
				case 11: rmode = 3; break;
				case 12: rmode = 0; ties_away = 1;
					break;
				default:
					rmode = (int)((cpu->fpcr >> 22) & 3u);
					break;
				}
				if(t) {
					double v = fp_u2d(bits);
					if(v == v)
						bits = fp_d2u(fp_round_int(v,
							rmode, ties_away));
				} else {
					float v = fp_u2f((uint32_t)bits);
					if(v == v)
						bits = fp_f2u((float)
							fp_round_int((double)v,
							rmode, ties_away));
				}
				break;
			}
			default:
				return fp_trap(cpu, cur_pc);
			}
			cpu->v[rd][0] = t ? bits : (uint32_t)bits;
			cpu->v[rd][1] = 0;
			return 0;
		}

		/* scalar FP immediate */
		if((insn & 0xFFA01C00u) == 0x1E201000u) {
			unsigned imm8 = (insn >> 13) & 0xFFu;
			unsigned sign = (imm8 >> 7) & 1u;
			unsigned b = (imm8 >> 6) & 1u;
			unsigned c = (imm8 >> 5) & 1u;
			unsigned d = (imm8 >> 4) & 1u;
			unsigned sl = imm8 & 0xFu;
			if(ftype == 0) {
				unsigned exp = ((1u - b) << 7) |
					((b ? 0x1Fu : 0u) << 2) |
					(c << 1) | d;
				cpu->v[rd][0] = (uint32_t)((sign << 31) |
					(exp << 23) | (sl << 19));
				cpu->v[rd][1] = 0;
			} else {
				unsigned exp = ((1u - b) << 10) |
					((b ? 0xFFu : 0u) << 2) |
					(c << 1) | d;
				cpu->v[rd][0] = ((uint64_t)sign << 63) |
					((uint64_t)exp << 52) |
					((uint64_t)sl << 48);
				cpu->v[rd][1] = 0;
			}
			return 0;
		}

		/* scalar FP compare */
		if((insn & 0xFFA0FC00u) == 0x1E202000u) {
			int rm = (int)((insn >> 16) & 31u);
			int zero = ((insn & 0xFu) == 8u);
			double a, b;
			if(ftype == 0) {
				a = (double)fp_u2f((uint32_t)cpu->v[rn][0]);
				b = zero ? 0.0 : (double)fp_u2f(
					(uint32_t)cpu->v[rm][0]);
			} else {
				a = fp_u2d(cpu->v[rn][0]);
				b = zero ? 0.0 : fp_u2d(cpu->v[rm][0]);
			}
			set_nzcv(cpu, fp_cmp_nzcv(a, b));
			return 0;
		}

		/* scalar FP conditional select */
		if((insn & 0xFFA00C00u) == 0x1E200C00u) {
			int rm = (int)((insn >> 16) & 31u);
			int cond = (int)((insn >> 12) & 0xFu);
			int src = cond_holds(cpu, cond) ? rn : rm;
			cpu->v[rd][0] = ftype ? cpu->v[src][0] :
				(uint32_t)cpu->v[src][0];
			cpu->v[rd][1] = 0;
			return 0;
		}

		/* scalar FP conditional compare */
		if((insn & 0xFFA00C00u) == 0x1E200400u) {
			int rm = (int)((insn >> 16) & 31u);
			int cond = (int)((insn >> 12) & 0xFu);
			if(!cond_holds(cpu, cond)) {
				set_nzcv(cpu, (uint32_t)(insn & 0xFu));
				return 0;
			}
			double a, b;
			if(ftype == 0) {
				a = (double)fp_u2f((uint32_t)cpu->v[rn][0]);
				b = (double)fp_u2f((uint32_t)cpu->v[rm][0]);
			} else {
				a = fp_u2d(cpu->v[rn][0]);
				b = fp_u2d(cpu->v[rm][0]);
			}
			set_nzcv(cpu, fp_cmp_nzcv(a, b));
			return 0;
		}

		/* scalar FP two-source */
		if((insn & 0xFFA00C00u) == 0x1E200800u) {
			int rm = (int)((insn >> 16) & 31u);
			int opc = (int)((insn >> 12) & 0xFu);
			if(opc >= 4 && opc <= 7) {
				int is_max = (opc == 4 || opc == 6);
				int is_nm = (opc >= 6);
				cpu->v[rd][0] = ftype ?
					fp_maxmin_bits(cpu->v[rn][0],
						cpu->v[rm][0], 1,
						is_max, is_nm) :
					(uint32_t)fp_maxmin_bits(
						(uint32_t)cpu->v[rn][0],
						(uint32_t)cpu->v[rm][0], 0,
						is_max, is_nm);
				cpu->v[rd][1] = 0;
				return 0;
			}
			if(ftype == 0) {
				float a = fp_u2f((uint32_t)cpu->v[rn][0]);
				float b = fp_u2f((uint32_t)cpu->v[rm][0]);
				float r;
				switch(opc) {
				case 0: r = a * b; break;
				case 1: r = a / b; break;
				case 2: r = a + b; break;
				case 3: r = a - b; break;
				case 8: r = a * b; r = -r; break;
				default:
					return fp_trap(cpu, cur_pc);
				}
				cpu->v[rd][0] = fp_f2u(r);
				cpu->v[rd][1] = 0;
			} else {
				double a = fp_u2d(cpu->v[rn][0]);
				double b = fp_u2d(cpu->v[rm][0]);
				double r;
				switch(opc) {
				case 0: r = a * b; break;
				case 1: r = a / b; break;
				case 2: r = a + b; break;
				case 3: r = a - b; break;
				case 8: r = -(a * b); break;
				default:
					return fp_trap(cpu, cur_pc);
				}
				cpu->v[rd][0] = fp_d2u(r);
				cpu->v[rd][1] = 0;
			}
			return 0;
		}

		/* conversion between FP and integer */
		if((insn & 0x7FA0FC00u) == 0x1E200000u) {
			int opc5 = (int)((insn >> 16) & 0x1Fu);
			int sub = opc5 & 7;
			int rmode = (int)((opc5 >> 3) & 3u);
			if(sub == 2 || sub == 3) { /* SCVTF / UCVTF */
				uint64_t x = get_x(cpu, rn);
				if(!sf)
					x &= 0xFFFFFFFFULL;
				if(ftype == 0) {
					float f;
					if(sub == 2) {
						int64_t sv = sf ? (int64_t)x :
							(int64_t)(int32_t)(uint32_t)x;
						f = (float)sv;
					} else {
						uint64_t uv = sf ? x :
							(uint32_t)x;
						f = (float)uv;
					}
					cpu->v[rd][0] = fp_f2u(f);
					cpu->v[rd][1] = 0;
				} else {
					double d;
					if(sub == 2) {
						int64_t sv = sf ? (int64_t)x :
							(int64_t)(int32_t)(uint32_t)x;
						d = (double)sv;
					} else {
						uint64_t uv = sf ? x :
							(uint32_t)x;
						d = (double)uv;
					}
					cpu->v[rd][0] = fp_d2u(d);
					cpu->v[rd][1] = 0;
				}
				return 0;
			}
			int is_unsigned = sub & 1;
			int ties_away = (sub & 4) != 0;
			double v = ftype ? fp_u2d(cpu->v[rn][0]) :
				(double)fp_u2f((uint32_t)cpu->v[rn][0]);
			uint64_t r = fp_to_int(v, is_unsigned, rmode,
				ties_away, sf);
			set_x(cpu, rd, sf ? r : (r & 0xFFFFFFFFULL));
			return 0;
		}

		return fp_trap(cpu, cur_pc);
	}

	if(insn & 0x10000000u)
		return fp_trap(cpu, cur_pc);
	int Q = (int)((insn >> 30) & 1u);

	/* modified immediate: MOVI/MVNI */
	if((insn & 0x9FF80C00u) == 0x0F000400u) {
		int op = (int)((insn >> 29) & 1u);
		int cmode = (int)((insn >> 12) & 0xFu);
		unsigned abc = (insn >> 16) & 7u;
		unsigned defgh = (insn >> 5) & 0x1Fu;
		uint8_t imm8 = (uint8_t)((abc << 5) | defgh);
		uint64_t lo = 0, hi = 0;
		switch(cmode) {
		case 0: case 2: case 4: case 6: {
			uint64_t imm32 = (uint64_t)imm8 << ((cmode >> 1) * 8);
			if(op)
				imm32 = ~imm32 & 0xFFFFFFFFULL;
			lo = imm32 | (imm32 << 32);
			hi = lo;
			break;
		}
		case 8: case 10: {
			uint64_t h = (uint64_t)imm8 << (cmode == 10 ? 8 : 0);
			if(op)
				h = ~h & 0xFFFFULL;
			lo = h * 0x0001000100010001ULL;
			hi = lo;
			break;
		}
		case 14:
			if(op == 0) {
				uint64_t b = imm8;
				lo = b * 0x0101010101010101ULL;
				hi = lo;
			} else {
				uint64_t v = 0;
				for(int i = 0; i < 8; i++)
					if(imm8 & (1u << i))
						v |= 0xFFULL << (8 * i);
				lo = v;
				hi = v;
			}
			break;
		default:
			return fp_trap(cpu, cur_pc);
		}
		cpu->v[rd][0] = lo;
		cpu->v[rd][1] = Q ? hi : 0;
		return 0;
	}

	/* DUP (general) */
	if((insn & 0xBFE0FC00u) == 0x0E000C00u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = v_esize_log2(imm5);
		if(esz == 0xffu)
			return undefined_insn(cpu, cur_pc);
		unsigned bits = 8u << esz;
		uint64_t val = get_x(cpu, rn);
		if(bits < 64u)
			val &= (1ULL << bits) - 1ULL;
		cpu->v[rd][0] = 0;
		cpu->v[rd][1] = 0;
		unsigned n = Q ? (16u >> esz) : (8u >> esz);
		for(unsigned i = 0; i < n; i++)
			v_el_set(cpu, rd, esz, i, val);
		return 0;
	}

	/* DUP (element) */
	if((insn & 0xBFE0FC00u) == 0x0E000400u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = v_esize_log2(imm5);
		if(esz == 0xffu)
			return undefined_insn(cpu, cur_pc);
		unsigned idx = imm5 >> (esz + 1u);
		uint64_t val = v_el_get(cpu, rn, esz, idx);
		cpu->v[rd][0] = 0;
		cpu->v[rd][1] = 0;
		unsigned n = Q ? (16u >> esz) : (8u >> esz);
		for(unsigned i = 0; i < n; i++)
			v_el_set(cpu, rd, esz, i, val);
		return 0;
	}

	/* UMOV / MOV (from vector, general) */
	if((insn & 0xBFE0FC00u) == 0x0E003C00u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = v_esize_log2(imm5);
		if(esz == 0xffu)
			return undefined_insn(cpu, cur_pc);
		unsigned idx = imm5 >> (esz + 1u);
		uint64_t val = v_el_get(cpu, rn, esz, idx);
		set_x(cpu, rd, Q ? val : (val & 0xFFFFFFFFULL));
		return 0;
	}

	/* SMOV */
	if((insn & 0xBFE0FC00u) == 0x0E002C00u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = v_esize_log2(imm5);
		if(esz == 0xffu)
			return undefined_insn(cpu, cur_pc);
		unsigned idx = imm5 >> (esz + 1u);
		uint64_t val = v_el_get(cpu, rn, esz, idx);
		unsigned bits = 8u << esz;
		if(bits < 64u) {
			uint64_t sign = 1ULL << (bits - 1u);
			if(val & sign)
				val |= ~((1ULL << bits) - 1ULL);
		}
		set_x(cpu, rd, Q ? val : (val & 0xFFFFFFFFULL));
		return 0;
	}

	/* INS (general) */
	if((insn & 0xBFE0FC00u) == 0x0E001C00u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = v_esize_log2(imm5);
		if(esz == 0xffu)
			return undefined_insn(cpu, cur_pc);
		unsigned idx = imm5 >> (esz + 1u);
		v_el_set(cpu, rd, esz, idx, get_x(cpu, rn));
		return 0;
	}

	/* INS (element) */
	if((insn & 0x9FE0FC00u) == 0x0E001400u) {
		uint32_t imm5 = (insn >> 16) & 0x1Fu;
		unsigned esz = v_esize_log2(imm5);
		if(esz == 0xffu)
			return undefined_insn(cpu, cur_pc);
		unsigned dst = imm5 >> (esz + 1u);
		unsigned imm4 = (insn >> 11) & 0xFu;
		unsigned src = imm4 >> esz;
		uint64_t val = v_el_get(cpu, rn, esz, src);
		v_el_set(cpu, rd, esz, dst, val);
		return 0;
	}

	/* TBL / TBX (vector table lookup) */
	if((insn & 0xBFE08C00u) == 0x0E000000u) {
		int rm = (int)((insn >> 16) & 31u);
		int len = (int)((insn >> 13) & 3u) + 1;
		int tbx = (int)((insn >> 12) & 1u);
		unsigned n = Q ? 16u : 8u;
		unsigned per = Q ? 16u : 8u;
		uint8_t table[64];
		for(int k = 0; k < len; k++) {
			int r = (rn + k) & 31;
			for(unsigned j = 0; j < per; j++)
				table[k * (int)per + j] = (uint8_t)v_el_get(
					cpu, r, 0, j);
		}
		uint8_t out[16];
		for(unsigned j = 0; j < n; j++) {
			unsigned idx = (unsigned)v_el_get(cpu, rm, 0, j) &
				0xFFu;
			if(idx < (unsigned)(len * (int)per))
				out[j] = table[idx];
			else
				out[j] = tbx ? (uint8_t)v_el_get(cpu, rd,
					0, j) : 0;
		}
		cpu->v[rd][0] = 0;
		cpu->v[rd][1] = 0;
		for(unsigned j = 0; j < n; j++)
			v_el_set(cpu, rd, 0, j, out[j]);
		return 0;
	}

	/* CNT (vector): per-byte population count */
	if((insn & 0xBF3FFC00u) == 0x0E205800u) {
		unsigned n = Q ? 16u : 8u;
		uint64_t lo = 0, hi = 0;
		for(unsigned i = 0; i < n; i++) {
			unsigned byte = (unsigned)v_el_get(cpu, rn, 0, i);
			unsigned c = 0;
			while(byte != 0) {
				c += byte & 1u;
				byte >>= 1;
			}
			if(i < 8u)
				lo |= (uint64_t)c << (i * 8u);
			else
				hi |= (uint64_t)c << ((i - 8u) * 8u);
		}
		cpu->v[rd][0] = lo;
		cpu->v[rd][1] = hi;
		return 0;
	}

	/* ADDV (vector reduce add) */
	if((insn & 0xBF3FFC00u) == 0x0E31B800u) {
		int size = (int)((insn >> 22) & 3u);
		if(size > 2)
			return fp_trap(cpu, cur_pc);
		unsigned esz = (unsigned)size;
		unsigned bits = 8u << esz;
		uint64_t mask = (1ULL << bits) - 1ULL;
		unsigned n = Q ? (16u >> esz) : (8u >> esz);
		uint64_t sum = 0;
		for(unsigned i = 0; i < n; i++)
			sum += v_el_get(cpu, rn, esz, i) & mask;
		cpu->v[rd][0] = sum & mask;
		cpu->v[rd][1] = 0;
		return 0;
	}

	/* SSHLL/USHLL/SXTL/UXTL (vector shift left long) */
	if((insn & 0x9F80FC00u) == 0x0F00A400u) {
		unsigned immh = (insn >> 19) & 0xFu;
		unsigned immb = (insn >> 16) & 7u;
		if(immh == 0)
			return fp_trap(cpu, cur_pc);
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
			return fp_trap(cpu, cur_pc);
		unsigned shift = ((immh << 3) | immb) - esize;
		if(shift >= esize)
			return fp_trap(cpu, cur_pc);
		unsigned esz = 0;
		while((8u << esz) < esize)
			esz++;
		int U = (int)((insn >> 29) & 1u);
		int hi_half = (int)((insn >> 30) & 1u);
		unsigned n = 64u / esize;
		uint64_t smask = (1ULL << esize) - 1ULL;
		unsigned dst_esz = esz + 1u;
		uint64_t dmask2 = (dst_esz >= 3) ? ~0ULL :
			((1ULL << (8u << dst_esz)) - 1ULL);
		uint64_t out[8];
		for(unsigned i = 0; i < n; i++) {
			unsigned idx = (hi_half ? n : 0u) + i;
			uint64_t v = v_el_get(cpu, rn, esz, idx) &
				smask;
			if(!U && (v & (1ULL << (esize - 1u))))
				v |= ~smask;
			out[i] = (v << shift) & dmask2;
		}
		cpu->v[rd][0] = 0;
		cpu->v[rd][1] = 0;
		for(unsigned i = 0; i < n; i++)
			v_el_set(cpu, rd, dst_esz, i, out[i]);
		return 0;
	}

	/* permute: ZIP/UZP/TRN */
	if((insn & 0xBF208C00u) == 0x0E000800u) {
		int size = (int)((insn >> 22) & 3u);
		int rm = (int)((insn >> 16) & 31u);
		int opc = (int)((insn >> 12) & 7u);
		unsigned n = Q ? (16u >> (unsigned)size) :
			(8u >> (unsigned)size);
		unsigned half = n >> 1;
		uint64_t out[16];
		for(unsigned i = 0; i < half; i++) {
			uint64_t a = v_el_get(cpu, rn, (unsigned)size, i);
			uint64_t b = v_el_get(cpu, rm, (unsigned)size, i);
			uint64_t a_hi = v_el_get(cpu, rn, (unsigned)size,
				i + half);
			uint64_t b_hi = v_el_get(cpu, rm, (unsigned)size,
				i + half);
			uint64_t a_even = v_el_get(cpu, rn, (unsigned)size,
				i * 2u);
			uint64_t a_odd = v_el_get(cpu, rn, (unsigned)size,
				i * 2u + 1u);
			uint64_t b_even = v_el_get(cpu, rm, (unsigned)size,
				i * 2u);
			uint64_t b_odd = v_el_get(cpu, rm, (unsigned)size,
				i * 2u + 1u);
			switch(opc) {
			case 3: /* zip1 */
				out[i * 2u] = a; out[i * 2u + 1u] = b;
				break;
			case 7: /* zip2 */
				out[i * 2u] = a_hi;
				out[i * 2u + 1u] = b_hi;
				break;
			case 1: /* uzp1 */
				out[i] = a_even; out[i + half] = b_even;
				break;
			case 5: /* uzp2 */
				out[i] = a_odd; out[i + half] = b_odd;
				break;
			case 2: /* trn1 */
				out[i * 2u] = a_even;
				out[i * 2u + 1u] = b_even;
				break;
			case 6: /* trn2 */
				out[i * 2u] = a_odd;
				out[i * 2u + 1u] = b_odd;
				break;
			default:
				return fp_trap(cpu, cur_pc);
			}
		}
		cpu->v[rd][0] = 0;
		cpu->v[rd][1] = 0;
		for(unsigned i = 0; i < n; i++)
			v_el_set(cpu, rd, (unsigned)size, i, out[i]);
		return 0;
	}

	/* EXT (vector extract) */
	if((insn & 0xBFE08400u) == 0x2E000000u) {
		int rm = (int)((insn >> 16) & 31u);
		unsigned imm4 = (unsigned)((insn >> 11) & 0xFu);
		unsigned bytes = Q ? 16u : 8u;
		uint8_t src[32];
		for(unsigned i = 0; i < bytes; i++) {
			src[i] = (uint8_t)v_el_get(cpu, rn, 0, i);
			src[bytes + i] = (uint8_t)v_el_get(cpu, rm, 0, i);
		}
		uint8_t out[16];
		for(unsigned i = 0; i < bytes; i++)
			out[i] = src[imm4 + i];
		cpu->v[rd][0] = 0;
		cpu->v[rd][1] = 0;
		for(unsigned i = 0; i < bytes; i++)
			v_el_set(cpu, rd, 0, i, out[i]);
		return 0;
	}

	/* shift by immediate (vector and scalar) */
	if((insn & 0x9F800400u) == 0x0F000400u ||
			(insn & 0x9F800400u) == 0x1F000400u) {
		int scalar = (int)((insn >> 28) & 1u);
		int U = (int)((insn >> 29) & 1u);
		unsigned immh = (insn >> 19) & 0xFu;
		unsigned immb = (insn >> 16) & 7u;
		int opc = (int)((insn >> 11) & 0x1Fu);
		if(immh == 0)
			return fp_trap(cpu, cur_pc);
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
			return fp_trap(cpu, cur_pc);
		unsigned esz = 0;
		while((8u << esz) < esize)
			esz++;
		unsigned val = (immh << 3) | immb;
		int left = (opc == 0x0a || opc == 0x0c || opc == 0x0e);
		unsigned shift;
		if(left) {
			if(val < esize)
				return fp_trap(cpu, cur_pc);
			shift = val - esize;
			if(shift >= esize)
				return fp_trap(cpu, cur_pc);
		} else {
			if(val > 2u * esize)
				return fp_trap(cpu, cur_pc);
			shift = 2u * esize - val;
			if(shift == 0 || shift > esize)
				return fp_trap(cpu, cur_pc);
		}
		uint64_t mask = (esize >= 64) ? ~0ULL :
			((1ULL << esize) - 1ULL);
		unsigned n = scalar ? 1u :
			(Q ? (16u >> esz) : (8u >> esz));
		uint64_t out[16];
		for(unsigned i = 0; i < n; i++) {
			uint64_t a = v_el_get(cpu, rn, esz, i) & mask;
			uint64_t d = v_el_get(cpu, rd, esz, i) & mask;
			uint64_t r = 0;
			switch(opc) {
			case 0x00: /* USHR / SSHR */
				if(U) {
					r = (shift >= esize) ? 0 :
						(a >> shift);
				} else if(shift >= esize) {
					r = (a & (1ULL << (esize - 1u))) ?
						mask : 0;
				} else {
					r = (uint64_t)(sext(a,
						(int)esize) >> shift);
				}
				break;
			case 0x0a: /* SHL / SLI */
				if(!U) {
					r = (a << shift) & mask;
				} else {
					uint64_t lowmask = (shift == 0) ? 0 :
						((1ULL << shift) - 1ULL);
					r = ((a << shift) |
						(d & lowmask)) & mask;
				}
				break;
			case 0x08: /* SRI */
				if(!U)
					return fp_trap(cpu, cur_pc);
				{
					uint64_t high;
					if(shift >= esize)
						high = mask;
					else if(shift == 0)
						high = 0;
					else
						high = (~((1ULL <<
							(esize - shift)) - 1ULL)) &
							mask;
					uint64_t sh = (shift >= 64) ? 0 :
						(a >> shift);
					r = (sh | (d & high)) & mask;
				}
				break;
			case 0x02: /* SRSHR / URSHR */
			case 0x04: /* SRSRA / URSRA */
				if(U) {
					unsigned __int128 t =
						(unsigned __int128)a +
						((unsigned __int128)1 <<
						 (shift - 1u));
					uint64_t rr = (uint64_t)(t >> shift);
					if(opc == 0x04)
						rr += d;
					r = rr & mask;
				} else {
					__int128 sa = sext(a, (int)esize);
					__int128 t = sa + ((__int128)1 <<
						(shift - 1u));
					int64_t rr = (int64_t)(t >> shift);
					if(opc == 0x04)
						rr = (int64_t)((uint64_t)rr + d);
					r = (uint64_t)rr & mask;
				}
				break;
			case 0x0e: /* SQSHL / UQSHL */
				if(!U) {
					__int128 sa = sext(a, (int)esize);
					__int128 sh = sa << shift;
					__int128 lo, hi;
					if(esize == 64) {
						lo = -((__int128)1 << 63);
						hi = ((__int128)1 << 63) - 1;
					} else {
						lo = -((__int128)1 <<
							(esize - 1u));
						hi = ((__int128)1 <<
							(esize - 1u)) - 1;
					}
					if(sh > hi)
						sh = hi;
					if(sh < lo)
						sh = lo;
					r = (uint64_t)sh & mask;
				} else {
					unsigned __int128 sh =
						(unsigned __int128)a <<
						shift;
					unsigned __int128 hi =
						(((unsigned __int128)1) <<
						 esize) - 1u;
					if(sh > hi)
						sh = hi;
					r = (uint64_t)sh & mask;
				}
				break;
			default:
				return fp_trap(cpu, cur_pc);
			}
			out[i] = r & mask;
		}
		cpu->v[rd][0] = 0;
		cpu->v[rd][1] = 0;
		for(unsigned i = 0; i < n; i++)
			v_el_set(cpu, rd, esz, i, out[i]);
		return 0;
	}

	/* two-register miscellaneous */
	if((insn & 0x9F3E0C00u) == 0x0E200800u) {
		int U = (int)((insn >> 29) & 1u);
		int size = (int)((insn >> 22) & 3u);
		int opc = (int)((insn >> 12) & 0x1Fu);
		unsigned esz = (unsigned)size;
		unsigned bits = 8u << esz;
		uint64_t mask = (bits >= 64u) ? ~0ULL :
			((1ULL << bits) - 1ULL);
		unsigned n = Q ? (16u >> esz) : (8u >> esz);
		uint64_t out[16];
		switch(opc) {
		case 0x0: { /* REV64 (U=0) / REV32 (U=1) */
			unsigned container = U ? 32u : 64u;
			if(bits > container ||
					(container % bits) != 0)
				return fp_trap(cpu, cur_pc);
			unsigned per = container / bits;
			if(n < per || (n % per) != 0)
				return fp_trap(cpu, cur_pc);
			unsigned containers = n / per;
			for(unsigned c = 0; c < containers; c++) {
				for(unsigned j = 0; j < per; j++) {
					unsigned idx = c * per +
						(per - 1u - j);
					out[c * per + j] =
						v_el_get(cpu, rn, esz,
							idx);
				}
			}
			break;
		}
		case 0x1: { /* REV16 */
			if(U || bits != 8 || (n & 1u))
				return fp_trap(cpu, cur_pc);
			for(unsigned i = 0; i < n; i += 2) {
				out[i] = v_el_get(cpu, rn, esz, i + 1u);
				out[i + 1u] = v_el_get(cpu, rn, esz, i);
			}
			break;
		}
		case 0x4: { /* CLS (U=0) / CLZ (U=1) */
			if(bits > 32u && size == 3)
				return fp_trap(cpu, cur_pc);
			for(unsigned i = 0; i < n; i++) {
				uint64_t a = v_el_get(cpu, rn, esz, i);
				unsigned c = 0;
				if(U) {
					for(int b = (int)bits - 1; b >= 0;
							b--) {
						if(a & (1ULL << b))
							break;
						c++;
					}
				} else {
					uint64_t sign = 1ULL <<
						(bits - 1u);
					uint64_t x = (a & sign) ?
						((~a) & mask) : a;
					for(int b = (int)bits - 1; b >= 0;
							b--) {
						if(x & (1ULL << b))
							break;
						c++;
					}
					if(c > 0)
						c--;
				}
				out[i] = c;
			}
			break;
		}
		case 0x5: { /* MVN (U=1) */
			if(!U)
				return fp_trap(cpu, cur_pc);
			for(unsigned i = 0; i < n; i++)
				out[i] = ~v_el_get(cpu, rn, esz, i) &
					mask;
			break;
		}
		case 0x9: { /* CMEQ #0 */
			if(U)
				return fp_trap(cpu, cur_pc);
			for(unsigned i = 0; i < n; i++)
				out[i] = (v_el_get(cpu, rn, esz,
					i) == 0) ? mask : 0;
			break;
		}
		case 0xb: { /* ABS (U=0) / NEG (U=1) */
			for(unsigned i = 0; i < n; i++) {
				uint64_t a = v_el_get(cpu, rn, esz, i);
				if(U) {
					out[i] = (0ULL - a) & mask;
				} else {
					int64_t sa = sext(a, (int)bits);
					out[i] = (sa < 0 ?
						(0ULL - a) : a) & mask;
				}
			}
			break;
		}
		case 0xf: { /* FABS (U=0) / FNEG (U=1), sz 10=32-bit 11=64-bit */
			if(size != 2 && size != 3)
				return fp_trap(cpu, cur_pc);
			uint64_t sign = 1ULL << (bits - 1u);
			for(unsigned i = 0; i < n; i++) {
				uint64_t a = v_el_get(cpu, rn, esz, i);
				out[i] = U ? (a ^ sign) : (a & ~sign);
			}
			break;
		}
		case 0x12: { /* XTN (Q=0) / XTN2 (Q=1) */
			if(U || size > 2)
				return fp_trap(cpu, cur_pc);
			unsigned half = 8u >> esz;
			for(unsigned i = 0; i < half; i++)
				out[i] = Q ? v_el_get(cpu, rd, esz, i) :
					0;
			for(unsigned i = 0; i < half; i++) {
				unsigned di = (Q ? half : 0u) + i;
				if(di >= n)
					break;
				out[di] = v_el_get(cpu, rn, esz + 1u, i);
			}
			for(unsigned i = (Q ? n : half); i < n; i++)
				out[i] = 0;
			break;
		}
		default:
			return fp_trap(cpu, cur_pc);
		}
		cpu->v[rd][0] = 0;
		cpu->v[rd][1] = 0;
		for(unsigned i = 0; i < n; i++)
			v_el_set(cpu, rd, esz, i, out[i]);
		return 0;
	}

	/* three same: vector bitwise, add, sub */
	if((insn & 0x9F200400u) == 0x0E200400u) {
		int U = (int)((insn >> 29) & 1u);
		int size = (int)((insn >> 22) & 3u);
		int rm = (int)((insn >> 16) & 31u);
		int opcode = (int)((insn >> 11) & 0x1Fu);
		if(opcode == 3) { /* logical / bitwise select */
			int ormode = (int)((insn >> 23) & 1u);
			int inv = (int)((insn >> 22) & 1u);
			uint64_t a0 = cpu->v[rn][0], a1 = cpu->v[rn][1];
			uint64_t b0 = cpu->v[rm][0], b1 = cpu->v[rm][1];
			uint64_t d0 = cpu->v[rd][0], d1 = cpu->v[rd][1];
			uint64_t r0, r1;
			if(!U) {
				if(inv) {
					b0 = ~b0;
					b1 = ~b1;
				}
				if(ormode) {
					r0 = a0 | b0;
					r1 = a1 | b1;
				} else {
					r0 = a0 & b0;
					r1 = a1 & b1;
				}
			} else {
				switch((ormode << 1) | inv) {
				case 0: /* EOR */
					r0 = a0 ^ b0;
					r1 = a1 ^ b1;
					break;
				case 1: /* BSL */
					r0 = (d0 & a0) | (~d0 & b0);
					r1 = (d1 & a1) | (~d1 & b1);
					break;
				case 2: /* BIT */
					r0 = (a0 & b0) | (d0 & ~b0);
					r1 = (a1 & b1) | (d1 & ~b1);
					break;
				default: /* BIF */
					r0 = (a0 & ~b0) | (d0 & b0);
					r1 = (a1 & ~b1) | (d1 & b1);
					break;
				}
			}
			cpu->v[rd][0] = r0;
			cpu->v[rd][1] = Q ? r1 : 0;
			return 0;
		}
		if(opcode == 16) { /* ADD / SUB */
			unsigned bits = 8u << (unsigned)size;
			uint64_t m = (bits >= 64u) ? ~0ULL :
				((1ULL << bits) - 1ULL);
			unsigned n = Q ? 16u : 8u;
			unsigned stride = bits / 8u;
			unsigned count = n / stride;
			uint64_t r[16];
			for(unsigned i = 0; i < count; i++) {
				unsigned bit = i * bits;
				int w = (int)(bit >> 6);
				unsigned off = bit & 63u;
				uint64_t a = (cpu->v[rn][w] >> off) & m;
				uint64_t b = (cpu->v[rm][w] >> off) & m;
				uint64_t v = U ? (a - b) : (a + b);
				r[i] = v & m;
			}
			cpu->v[rd][0] = 0;
			cpu->v[rd][1] = 0;
			for(unsigned i = 0; i < count; i++)
				v_el_set(cpu, rd, (unsigned)size, i, r[i]);
			return 0;
		}
		if(opcode == 17) { /* CMEQ (register) */
			if(!U)
				return fp_trap(cpu, cur_pc);
			unsigned bits = 8u << (unsigned)size;
			uint64_t m = (bits >= 64u) ? ~0ULL :
				((1ULL << bits) - 1ULL);
			unsigned n = Q ? (16u >> (unsigned)size) :
				(8u >> (unsigned)size);
			uint64_t out[16];
			for(unsigned i = 0; i < n; i++) {
				uint64_t a = v_el_get(cpu, rn,
					(unsigned)size, i);
				uint64_t b = v_el_get(cpu, rm,
					(unsigned)size, i);
				out[i] = a == b ? m : 0;
			}
			cpu->v[rd][0] = 0;
			cpu->v[rd][1] = 0;
			for(unsigned i = 0; i < n; i++)
				v_el_set(cpu, rd, (unsigned)size, i, out[i]);
			return 0;
		}
		if(opcode == 12 || opcode == 13) { /* MAX / MIN */
			if(size > 2)
				return fp_trap(cpu, cur_pc);
			unsigned bits = 8u << (unsigned)size;
			unsigned n = Q ? (16u >> (unsigned)size) :
				(8u >> (unsigned)size);
			int is_max = (opcode == 12);
			uint64_t out[16];
			for(unsigned i = 0; i < n; i++) {
				uint64_t a = v_el_get(cpu, rn,
					(unsigned)size, i);
				uint64_t b = v_el_get(cpu, rm,
					(unsigned)size, i);
				int take_a;
				if(U)
					take_a = is_max ? (a > b) :
						(a < b);
				else {
					int64_t sa = sext(a, (int)bits);
					int64_t sb = sext(b, (int)bits);
					take_a = is_max ? (sa > sb) :
						(sa < sb);
				}
				out[i] = take_a ? a : b;
			}
			cpu->v[rd][0] = 0;
			cpu->v[rd][1] = 0;
			for(unsigned i = 0; i < n; i++)
				v_el_set(cpu, rd, (unsigned)size, i, out[i]);
			return 0;
		}
		if(opcode == 20 || opcode == 21 || opcode == 23) {
			/* pairwise MAX/MIN, ADDP */
			int is_add = (opcode == 23);
			int is_max = (opcode == 20);
			if(!is_add && size > 2)
				return fp_trap(cpu, cur_pc);
			unsigned bits = 8u << (unsigned)size;
			uint64_t m = (bits >= 64u) ? ~0ULL :
				((1ULL << bits) - 1ULL);
			unsigned n = Q ? (16u >> (unsigned)size) :
				(8u >> (unsigned)size);
			if(n < 2u || (n & 1u))
				return fp_trap(cpu, cur_pc);
			unsigned half = n >> 1;
			uint64_t out[16];
			for(unsigned i = 0; i < half; i++) {
				uint64_t a0 = v_el_get(cpu, rn,
					(unsigned)size, i * 2u);
				uint64_t a1 = v_el_get(cpu, rn,
					(unsigned)size, i * 2u + 1u);
				uint64_t b0 = v_el_get(cpu, rm,
					(unsigned)size, i * 2u);
				uint64_t b1 = v_el_get(cpu, rm,
					(unsigned)size, i * 2u + 1u);
				uint64_t ra, rb;
				if(is_add) {
					ra = (a0 + a1) & m;
					rb = (b0 + b1) & m;
				} else {
					int ta, tb;
					if(U) {
						ta = is_max ? (a0 > a1) :
							(a0 < a1);
						tb = is_max ? (b0 > b1) :
							(b0 < b1);
					} else {
						int64_t sa0 = sext(a0,
							(int)bits);
						int64_t sa1 = sext(a1,
							(int)bits);
						int64_t sb0 = sext(b0,
							(int)bits);
						int64_t sb1 = sext(b1,
							(int)bits);
						ta = is_max ? (sa0 > sa1) :
							(sa0 < sa1);
						tb = is_max ? (sb0 > sb1) :
							(sb0 < sb1);
					}
					ra = ta ? a0 : a1;
					rb = tb ? b0 : b1;
				}
				out[i] = ra;
				out[half + i] = rb;
			}
			cpu->v[rd][0] = 0;
			cpu->v[rd][1] = 0;
			for(unsigned i = 0; i < n; i++)
				v_el_set(cpu, rd, (unsigned)size, i, out[i]);
			return 0;
		}
	}
	return fp_trap(cpu, cur_pc);
}

/* ---- top-level dispatch and execution loop ------------------------- */

static int exec_insn(ewvm_cpu_t* cpu, uint32_t insn, uint64_t cur_pc) {
	unsigned op0 = (insn >> 25) & 0xFu;
	if((op0 & 0xEu) == 0x8u)
		return exec_dp_imm(cpu, insn, cur_pc);
	if((op0 & 0xEu) == 0xAu)
		return exec_branch_sys(cpu, insn, cur_pc);
	if((op0 & 0x5u) == 0x4u)
		return exec_ldst(cpu, insn, cur_pc);
	if((op0 & 0x7u) == 0x5u)
		return exec_dp_reg(cpu, insn, cur_pc);
	if((op0 & 0x7u) == 0x7u)
		return exec_fp_simd(cpu, insn, cur_pc);
	return undefined_insn(cpu, cur_pc);
}

/* ---- fast-path execution ------------------------------------------- */
/*
 * The generic handlers in exec_insn() stay the reference implementation for
 * every encoding, including faults and rare forms.  The helpers below cover
 * the instruction shapes that dominate normal code (immediate arithmetic,
 * register arithmetic, branches, and single/pair register loads and stores)
 * directly from cpu_run() to avoid the nested call chain and re-decoding on
 * every guest instruction.  A helper returns 1 when it fully executed the
 * instruction and 0 when the caller must fall back to exec_insn().
 */

/* No-split access that hits both the software TLB and RAM; returns 0 on a
 * miss, page crossing, permission fault or MMIO so the slow path re-runs the
 * access (and performs the walk / fault / byte-wise split). */
EWVM_INLINE int fast_ld(ewvm_cpu_t* cpu, uint64_t va, unsigned size,
		uint64_t* out) {
	if(EWVM_UNLIKELY((va & PAGE_MASK) + (uint64_t)size > 0x1000ULL))
		return 0;
	uint64_t pa;
	ewvm_vm_t* vm = cpu->vm;
	if(mmu_on(cpu)) {
		uint64_t vpage = va >> 12;
		uint32_t idx = (uint32_t)(vpage & (CPU_TLB_SIZE - 1));
		const ewvm_tlb_entry_t* e = &cpu->tlb[idx];
		if(EWVM_UNLIKELY(!e->valid || e->vpage != vpage))
			return 0;
		if(EWVM_UNLIKELY(!perm_ok(cpu, e->perms, 0, 0)))
			return 0;
		pa = (e->ppage << 12) | (va & PAGE_MASK);
	} else {
		pa = va;
	}
	uint64_t off = pa - vm->ram_base;
	if(EWVM_UNLIKELY(off > vm->ram_size ||
			vm->ram_size - off < (uint64_t)size))
		return 0;
	const uint8_t* p = vm->ram + off;
	uint64_t v;
	switch(size) {
		case 1: v = p[0]; break;
		case 2: v = (uint64_t)p[0] | ((uint64_t)p[1] << 8); break;
		case 4: { uint32_t x; memcpy(&x, p, 4); v = x; break; }
		default: { uint64_t x; memcpy(&x, p, 8); v = x; break; }
	}
	*out = v;
	return 1;
}

EWVM_INLINE int fast_st(ewvm_cpu_t* cpu, uint64_t va, unsigned size,
		uint64_t val) {
	if(EWVM_UNLIKELY((va & PAGE_MASK) + (uint64_t)size > 0x1000ULL))
		return 0;
	uint64_t pa;
	ewvm_vm_t* vm = cpu->vm;
	if(mmu_on(cpu)) {
		uint64_t vpage = va >> 12;
		uint32_t idx = (uint32_t)(vpage & (CPU_TLB_SIZE - 1));
		const ewvm_tlb_entry_t* e = &cpu->tlb[idx];
		if(EWVM_UNLIKELY(!e->valid || e->vpage != vpage))
			return 0;
		if(EWVM_UNLIKELY(!perm_ok(cpu, e->perms, 1, 0)))
			return 0;
		/* notdirty: code page -> slow path so the write invalidates JIT */
		if(EWVM_UNLIKELY(e->jit_fast & 2))
			return 0;
		pa = (e->ppage << 12) | (va & PAGE_MASK);
	} else {
		pa = va;
	}
	uint64_t off = pa - vm->ram_base;
	if(EWVM_UNLIKELY(off > vm->ram_size ||
			vm->ram_size - off < (uint64_t)size))
		return 0;
	if(EWVM_UNLIKELY(cpu->excl_valid)) {
		uint64_t gstart = cpu->excl_addr & ~63ULL;
		uint64_t gend = (cpu->excl_addr + cpu->excl_size + 63ULL) &
			~63ULL;
		if(pa < gend && gstart < pa + (uint64_t)size)
			cpu->excl_valid = 0;
	}
	uint8_t* p = vm->ram + off;
	switch(size) {
		case 1: p[0] = (uint8_t)val; break;
		case 2:
			p[0] = (uint8_t)val;
			p[1] = (uint8_t)(val >> 8);
			break;
		case 4: { uint32_t x = (uint32_t)val; memcpy(p, &x, 4); break; }
		default: memcpy(p, &val, 8); break;
	}
	return 1;
}

EWVM_INLINE int fast_dp_imm(ewvm_cpu_t* cpu, uint32_t insn) {
	uint32_t b = (insn >> 24) & 0x1Fu;
	int sf = (int)((insn >> 31) & 1u);
	uint64_t m = dmask(sf);
	if(b == 0x11u) { /* add/sub immediate */
		int op = (int)((insn >> 30) & 1u);
		int S = (int)((insn >> 29) & 1u);
		int sh = (int)((insn >> 22) & 3u);
		if(EWVM_UNLIKELY(sh > 1))
			return 0;
		uint64_t imm = (insn >> 10) & 0xFFFu;
		if(sh)
			imm <<= 12;
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t a = (rn == 31) ? get_sp(cpu) : cpu->x[rn];
		uint32_t nzcv = 0;
		uint64_t res = add_with_carry(a & m, imm, sf, op, op, &nzcv);
		res &= m;
		if(S)
			set_nzcv(cpu, nzcv);
		if(rd == 31) {
			if(!S)
				set_sp(cpu, res);
		} else {
			cpu->x[rd] = res;
		}
		return 1;
	}
	if(b == 0x12u && ((insn >> 23) & 1u) == 0) { /* logical immediate */
		int opc = (int)((insn >> 29) & 3u);
		uint32_t N = (insn >> 22) & 1u;
		uint32_t immr = (insn >> 16) & 0x3Fu;
		uint32_t imms = (insn >> 10) & 0x3Fu;
		uint64_t imm = 0;
		if(EWVM_UNLIKELY(decode_bitmask(N, imms, immr, sf, &imm) != 0))
			return 0;
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t a = get_x(cpu, rn) & m;
		uint64_t res;
		if(opc == 0)
			res = a & imm;
		else if(opc == 1)
			res = a | imm;
		else if(opc == 2)
			res = a ^ imm;
		else
			res = a & imm;
		res &= m;
		if(opc == 3) {
			uint32_t n = (uint32_t)((res >> (sf ? 63 : 31)) & 1u);
			uint32_t z = res == 0 ? 1u : 0u;
			set_nzcv(cpu, (n << 3) | (z << 2));
		}
		set_x(cpu, rd, res);
		return 1;
	}
	if(b == 0x12u && ((insn >> 23) & 1u) != 0) { /* MOVN/MOVZ/MOVK */
		int opc = (int)((insn >> 29) & 3u);
		unsigned shift = (unsigned)((insn >> 21) & 3u) * 16u;
		if(EWVM_UNLIKELY(shift >= (unsigned)(sf ? 64 : 32)))
			return 0;
		uint64_t imm = ((uint64_t)((insn >> 5) & 0xFFFFu)) << shift;
		int rd = (int)(insn & 31u);
		uint64_t res;
		if(opc == 0) /* MOVN */
			res = (~imm) & m;
		else if(opc == 2) /* MOVZ */
			res = imm & m;
		else if(opc == 3) /* MOVK */
			res = ((get_x(cpu, rd) & ~(0xFFFFULL << shift)) | imm) & m;
		else
			return 0;
		set_x(cpu, rd, res);
		return 1;
	}
	if(b == 0x13u && ((insn >> 23) & 1u) == 0) { /* bitfield */
		int opc = (int)((insn >> 29) & 3u);
		uint32_t N = (insn >> 22) & 1u;
		if(EWVM_UNLIKELY((int)N != sf || opc == 3))
			return 0;
		uint32_t immr = (insn >> 16) & 0x3Fu;
		uint32_t imms = (insn >> 10) & 0x3Fu;
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t res = bitfield_move(opc, get_x(cpu, rd),
				get_x(cpu, rn), immr, imms, sf);
		set_x(cpu, rd, res & m);
		return 1;
	}
	if(b == 0x13u && ((insn >> 23) & 1u) != 0) { /* extract */
		uint32_t N = (insn >> 22) & 1u;
		if(EWVM_UNLIKELY((int)N != sf || ((insn >> 21) & 1u) != 0 ||
				((insn >> 29) & 3u) != 0))
			return 0;
		unsigned lsb = (insn >> 10) & 0x3Fu;
		if(EWVM_UNLIKELY(!sf && lsb >= 32))
			return 0;
		int rm = (int)((insn >> 16) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t rnv = get_x(cpu, rn) & m;
		uint64_t rmv = get_x(cpu, rm) & m;
		uint64_t res;
		if(lsb == 0) {
			res = rnv;
		} else {
			unsigned nb = sf ? 64u : 32u;
			res = ((rmv >> lsb) | (rnv << (nb - lsb))) & m;
		}
		set_x(cpu, rd, res);
		return 1;
	}
	return 0;
}

EWVM_INLINE int fast_dp_reg(ewvm_cpu_t* cpu, uint32_t insn) {
	int sf = (int)((insn >> 31) & 1u);
	uint64_t m = dmask(sf);
	uint32_t b = (insn >> 24) & 0x1Fu;
	if(b == 0x0Au) { /* logical shifted register */
		int opc = (int)((insn >> 29) & 3u);
		int shift = (int)((insn >> 22) & 3u);
		int N = (int)((insn >> 21) & 1u);
		int rm = (int)((insn >> 16) & 31u);
		unsigned imm6 = (insn >> 10) & 0x3Fu;
		if(EWVM_UNLIKELY(!sf && (imm6 & 32u) != 0))
			return 0;
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t op2 = shift_val(get_x(cpu, rm), shift, imm6, sf) & m;
		if(N)
			op2 = (~op2) & m;
		uint64_t lhs = get_x(cpu, rn) & m;
		uint64_t res;
		if(opc == 0)
			res = lhs & op2;
		else if(opc == 1)
			res = lhs | op2;
		else if(opc == 2)
			res = lhs ^ op2;
		else
			res = lhs & op2;
		res &= m;
		if(opc == 3) {
			uint32_t n = (uint32_t)((res >> (sf ? 63 : 31)) & 1u);
			uint32_t z = res == 0 ? 1u : 0u;
			set_nzcv(cpu, (n << 3) | (z << 2));
		}
		set_x(cpu, rd, res);
		return 1;
	}
	if(b == 0x0Bu) { /* add/sub shifted or extended register */
		int op = (int)((insn >> 30) & 1u);
		int S = (int)((insn >> 29) & 1u);
		int bit21 = (int)((insn >> 21) & 1u);
		int rm = (int)((insn >> 16) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		int rd = (int)(insn & 31u);
		uint64_t op2;
		if(bit21 == 0) {
			int shift = (int)((insn >> 22) & 3u);
			unsigned imm6 = (insn >> 10) & 0x3Fu;
			if(EWVM_UNLIKELY(!sf && (imm6 & 32u) != 0))
				return 0;
			op2 = shift_val(get_x(cpu, rm), shift, imm6, sf) & m;
		} else {
			int option = (int)((insn >> 13) & 7u);
			unsigned imm3 = (insn >> 10) & 7u;
			if(EWVM_UNLIKELY(imm3 > 4))
				return 0;
			op2 = extend_val(get_x(cpu, rm), option, imm3, sf) & m;
		}
		uint64_t a = (bit21 == 1 && rn == 31) ? get_sp(cpu) :
			get_x(cpu, rn);
		a &= m;
		uint32_t nzcv = 0;
		uint64_t res = add_with_carry(a, op2, sf, op, op, &nzcv);
		res &= m;
		if(S)
			set_nzcv(cpu, nzcv);
		if(bit21 == 1) {
			if(rd == 31) {
				if(!S)
					set_sp(cpu, res);
			} else {
				cpu->x[rd] = res;
			}
		} else {
			set_x(cpu, rd, res);
		}
		return 1;
	}
	if(b == 0x1Au) {
		/* add/sub with carry */
		if((insn & 0x1FE0FC00u) == 0x1A000000u) {
			int op = (int)((insn >> 30) & 1u);
			int S = (int)((insn >> 29) & 1u);
			int rm = (int)((insn >> 16) & 31u);
			int rn = (int)((insn >> 5) & 31u);
			int rd = (int)(insn & 31u);
			uint32_t carry_in = (get_nzcv(cpu) >> 1) & 1u;
			uint32_t nzcv = 0;
			uint64_t res = add_with_carry(get_x(cpu, rn) & m,
				get_x(cpu, rm) & m, sf, carry_in, op, &nzcv);
			res &= m;
			if(S)
				set_nzcv(cpu, nzcv);
			set_x(cpu, rd, res);
			return 1;
		}
		/* conditional select */
		if((insn & 0x1FE00000u) == 0x1A800000u) {
			int op = (int)((insn >> 30) & 1u);
			int S = (int)((insn >> 29) & 1u);
			int rm = (int)((insn >> 16) & 31u);
			int cond = (int)((insn >> 12) & 0xFu);
			int o2 = (int)((insn >> 10) & 3u);
			if(EWVM_UNLIKELY(S != 0 || (o2 & 2) != 0))
				return 0;
			int rn = (int)((insn >> 5) & 31u);
			int rd = (int)(insn & 31u);
			uint64_t res;
			if(cond_holds(cpu, cond)) {
				res = get_x(cpu, rn);
			} else {
				res = get_x(cpu, rm);
				if(op)
					res = (~res) & m;
				if(o2 & 1)
					res = (res + 1) & m;
			}
			set_x(cpu, rd, res & m);
			return 1;
		}
		/* conditional compare */
		if((insn & 0x1FE00400u) == 0x1A400000u) {
			int op = (int)((insn >> 30) & 1u);
			int S = (int)((insn >> 29) & 1u);
			int is_imm = (int)((insn >> 11) & 1u);
			int cond = (int)((insn >> 12) & 0xFu);
			int rn = (int)((insn >> 5) & 31u);
			uint32_t nzcv_imm = insn & 0xFu;
			if(EWVM_UNLIKELY(S != 1 || ((insn >> 4) & 1u) != 0))
				return 0;
			uint64_t op2;
			if(is_imm) {
				op2 = (uint64_t)((insn >> 16) & 31u);
			} else {
				op2 = get_x(cpu,
					(int)((insn >> 16) & 31u)) & m;
			}
			if(cond_holds(cpu, cond)) {
				uint32_t nzcv = 0;
				uint64_t a = get_x(cpu, rn) & m;
				(void)add_with_carry(a, op2 & m, sf, op,
						op ? 1 : 0, &nzcv);
				set_nzcv(cpu, nzcv);
			} else {
				set_nzcv(cpu, nzcv_imm);
			}
			return 1;
		}
		/* data processing (2 source): UDIV/SDIV/LSLV/LSRV/ASRV/RORV */
		if((insn & 0x5FE00000u) == 0x1AC00000u) {
			int rm = (int)((insn >> 16) & 31u);
			int opcode = (int)((insn >> 10) & 0x3Fu);
			int rn = (int)((insn >> 5) & 31u);
			int rd = (int)(insn & 31u);
			uint64_t a = get_x(cpu, rn) & m;
			uint64_t bv = get_x(cpu, rm) & m;
			uint64_t res;
			if(opcode == 8) /* LSLV */
				res = sf ? (a << (bv & 63u)) :
					(uint64_t)((uint32_t)a <<
						(bv & 31u));
			else if(opcode == 9) /* LSRV */
				res = sf ? (a >> (bv & 63u)) :
					(uint64_t)((uint32_t)a >>
						(bv & 31u));
			else if(opcode == 10) /* ASRV */
				res = sf ? (uint64_t)((int64_t)a >>
						(bv & 63u)) :
					(uint64_t)(uint32_t)((int32_t)
						(uint32_t)a >> (bv & 31u));
			else if(opcode == 11) /* RORV */
				res = sf ? ror_bits(a,
						(unsigned)(bv & 63u), 64) :
					ror_bits((uint32_t)a,
						(unsigned)(bv & 31u), 32);
			else if(opcode == 2) { /* UDIV */
				if(bv == 0)
					res = 0;
				else if(sf)
					res = a / bv;
				else
					res = (uint32_t)a / (uint32_t)bv;
			} else if(opcode == 3) { /* SDIV */
				if(bv == 0) {
					res = 0;
				} else if(sf) {
					if((int64_t)bv == -1)
						res = 0 - a;
					else
						res = (uint64_t)
							((int64_t)a /
							 (int64_t)bv);
				} else {
					uint32_t ua = (uint32_t)a;
					uint32_t ub = (uint32_t)bv;
					if((int32_t)ub == -1)
						res = 0u - ua;
					else
						res = (uint32_t)
							((int32_t)ua /
							 (int32_t)ub);
				}
			} else {
				return 0;
			}
			set_x(cpu, rd, res & m);
			return 1;
		}
		/* data processing (1 source): RBIT/REV/CLZ/CLS */
		if((insn & 0x5FE00000u) == 0x5AC00000u) {
			int opcode = (int)((insn >> 10) & 0x3Fu);
			int rn = (int)((insn >> 5) & 31u);
			int rd = (int)(insn & 31u);
			uint64_t a = get_x(cpu, rn) & m;
			uint64_t res;
			if(opcode == 4) { /* CLZ */
				res = 0;
				for(unsigned i = 0; i < (sf ? 64u : 32u);
						i++) {
					if((a >> ((sf ? 64u : 32u)
							- 1u - i)) & 1u)
						break;
					res++;
				}
			} else if(opcode == 1) { /* REV16 */
				res = 0;
				for(unsigned i = 0; i < (sf ? 64u : 32u);
						i += 16u) {
					uint64_t h = (a >> i) & 0xFFFFu;
					uint64_t r = ((h & 0xFFu) << 8) |
						((h >> 8) & 0xFFu);
					res |= r << i;
				}
			} else if(opcode == 2) { /* REV32 */
				res = 0;
				for(unsigned i = 0; i < (sf ? 64u : 32u);
						i += 32u) {
					uint32_t w = (uint32_t)
						((a >> i) & 0xFFFFFFFFULL);
					uint32_t r = ((w & 0xFFu) << 24) |
						((w & 0xFF00u) << 8) |
						((w >> 8) & 0xFF00u) |
						((w >> 24) & 0xFFu);
					res |= (uint64_t)r << i;
				}
			} else if(opcode == 3) { /* REV */
				unsigned nb = sf ? 64u : 32u;
				res = 0;
				for(unsigned i = 0; i < nb; i += 8u) {
					uint64_t bv2 = (a >> i) & 0xFFu;
					res |= bv2 << (nb - 8u - i);
				}
			} else {
				return 0;
			}
			set_x(cpu, rd, res & m);
			return 1;
		}
		return 0;
	}
	if(b == 0x1Bu) {
		if((insn & 0x1F000000u) == 0x1B000000u) { /* dp3 */
			int op31 = (int)((insn >> 21) & 7u);
			int rm = (int)((insn >> 16) & 31u);
			int o0 = (int)((insn >> 15) & 1u);
			int ra = (int)((insn >> 10) & 31u);
			int rn = (int)((insn >> 5) & 31u);
			int rd = (int)(insn & 31u);
			uint64_t a = get_x(cpu, rn) & m;
			uint64_t bv = get_x(cpu, rm) & m;
			if(op31 == 0) {
				uint64_t prod = sf ? (a * bv) :
					(uint64_t)((uint32_t)(a * bv));
				uint64_t acc = get_x(cpu, ra) & m;
				uint64_t res = o0 ? (acc - prod) :
					(acc + prod);
				set_x(cpu, rd, res & m);
				return 1;
			}
			if(EWVM_UNLIKELY(!sf))
				return 0;
			if(op31 == 1 || op31 == 5) {
				uint64_t prod;
				if(op31 == 1) {
					int64_t sa =
						(int64_t)(int32_t)(uint32_t)a;
					int64_t sb =
						(int64_t)(int32_t)(uint32_t)bv;
					prod = (uint64_t)(sa * sb);
				} else {
					prod = (uint64_t)(uint32_t)a *
						(uint64_t)(uint32_t)bv;
				}
				uint64_t acc = get_x(cpu, ra);
				uint64_t res = o0 ? (acc - prod) :
					(acc + prod);
				set_x(cpu, rd, res);
				return 1;
			}
			if(op31 == 2 || op31 == 6) {
				if(EWVM_UNLIKELY(o0 != 0 || ra != 31))
					return 0;
				uint64_t high;
				if(op31 == 2) {
					__int128 p = (__int128)(int64_t)a *
							(int64_t)bv;
					high = (uint64_t)
						((unsigned __int128)p >> 64);
				} else {
					unsigned __int128 p =
						(unsigned __int128)a *
						(unsigned __int128)bv;
					high = (uint64_t)(p >> 64);
				}
				set_x(cpu, rd, high);
				return 1;
			}
		}
		return 0;
	}
	return 0;
}

EWVM_INLINE int fast_branch(ewvm_cpu_t* cpu, uint32_t insn,
		uint64_t cur_pc) {
	/* unconditional branch immediate B/BL */
	if((insn & 0x7C000000u) == 0x14000000u) {
		int link = (int)((insn >> 31) & 1u);
		int64_t imm = sext(insn & 0x3FFFFFFu, 26) << 2;
		if(link)
			set_x(cpu, 30, cur_pc + 4);
		cpu->pc = cur_pc + (uint64_t)imm;
		return 1;
	}
	/* conditional branch */
	if(((insn >> 24) & 0xFFu) == 0x54u) {
		if(EWVM_UNLIKELY(((insn >> 4) & 1u) != 0))
			return 0;
		int cond = (int)(insn & 0xFu);
		int64_t imm = sext((insn >> 5) & 0x7FFFFu, 19) << 2;
		if(cond_holds(cpu, cond))
			cpu->pc = cur_pc + (uint64_t)imm;
		return 1;
	}
	/* compare and branch (CBZ/CBNZ) */
	if((insn & 0x7E000000u) == 0x34000000u) {
		int op = (int)((insn >> 24) & 1u);
		int cb_sf = (int)((insn >> 31) & 1u);
		uint64_t imm = (uint64_t)sext((insn >> 5) & 0x7FFFFu, 19) << 2;
		uint64_t v = get_x(cpu, (int)(insn & 31u)) & dmask(cb_sf);
		if((op == 0 && v == 0) || (op == 1 && v != 0))
			cpu->pc = cur_pc + imm;
		return 1;
	}
	/* test and branch (TBZ/TBNZ) */
	if((insn & 0x7E000000u) == 0x36000000u) {
		int op = (int)((insn >> 24) & 1u);
		int bitpos = (int)((((insn >> 31) & 1u) << 5) |
				((insn >> 19) & 0x1Fu));
		uint64_t imm = (uint64_t)sext((insn >> 5) & 0x3FFFu, 14) << 2;
		uint64_t v = get_x(cpu, (int)(insn & 31u));
		int bit = (int)((v >> bitpos) & 1u);
		if((op == 0 && bit == 0) || (op == 1 && bit != 0))
			cpu->pc = cur_pc + imm;
		return 1;
	}
	/* BR/BLR/RET */
	if((insn & 0xFE000000u) == 0xD6000000u) {
		uint32_t opc = (insn >> 21) & 7u;
		if(((insn >> 16) & 0x1Fu) == 0x1Fu &&
				((insn >> 10) & 0x3Fu) == 0 &&
				(insn & 0x1Fu) == 0) {
			uint64_t target = get_x(cpu,
					(int)((insn >> 5) & 31u));
			if(opc == 0) { /* BR */
				cpu->pc = target;
				return 1;
			}
			if(opc == 1) { /* BLR */
				set_x(cpu, 30, cur_pc + 4);
				cpu->pc = target;
				return 1;
			}
			if(opc == 2) { /* RET */
				cpu->pc = target;
				return 1;
			}
		}
		return 0;
	}
	/* hints, barriers, DAIF and generic timer reads */
	if((insn & 0xFFC00000u) == 0xD5000000u) {
		int L = (int)((insn >> 21) & 1u);
		uint32_t sop0 = (insn >> 19) & 3u;
		uint32_t op1 = (insn >> 16) & 7u;
		uint32_t crn = (insn >> 12) & 0xFu;
		uint32_t crm = (insn >> 8) & 0xFu;
		uint32_t op2 = (insn >> 5) & 7u;
		int rt = (int)(insn & 31u);
		if(sop0 == 0 && op1 == 3 && crn == 2) { /* hints */
			if(op2 == 3)
				cpu->wfi = 1;
			return 1;
		}
		if(sop0 == 0 && op1 == 3 && crn == 3) { /* barriers + CLREX */
			if(crm == 2 && op2 == 7)
				cpu->excl_valid = 0;
			return 1;
		}
		if(sop0 == 0 && op1 == 3 && crn == 4 && L == 0 &&
				rt == 31) { /* MSR daifset / daifclr */
			uint32_t bits = 0;
			if(crm & 1u) bits |= PSTATE_F;
			if(crm & 2u) bits |= PSTATE_I;
			if(crm & 4u) bits |= PSTATE_A;
			if(crm & 8u) bits |= PSTATE_D;
			if(op2 == 6)
				cpu->pstate |= bits;
			else if(op2 == 7)
				cpu->pstate &= ~bits;
			else
				return 0;
			return 1;
		}
		if(L && sop0 == 3 && op1 == 3 && crn == 14 && crm == 0 &&
				op2 <= 2) { /* CNTFRQ/CNTPCT/CNTVCT */
			uint64_t v;
			if(op2 == 0)
				v = cpu->cntfrq_el0;
			else if(op2 == 1)
				v = cntpct_now(cpu);
			else
				v = cpu_cntvct(cpu);
			if(rt != 31)
				set_x(cpu, rt, v);
			return 1;
		}
	}
	return 0;
}

EWVM_INLINE int fast_ldst(ewvm_cpu_t* cpu, uint32_t insn,
		uint64_t cur_pc) {
	(void)cur_pc;
	uint32_t b29_27 = (insn >> 27) & 7u;
	if(b29_27 == 7u) {
		if(((insn >> 26) & 1u) != 0)
			return 0; /* vector load/store single */
		int size = (int)((insn >> 30) & 3u);
		int opc = (int)((insn >> 22) & 3u);
		if(size == 3 && opc == 2)
			return 1; /* PRFM */
		if(EWVM_UNLIKELY((size == 3 && opc == 3) ||
				(size == 2 && opc == 3)))
			return 0;
		if(((insn >> 24) & 3u) != 1u)
			return 0; /* unsigned immediate offset only */
		int rt = (int)(insn & 31u);
		int rn = (int)((insn >> 5) & 31u);
		unsigned bytes = 1u << size;
		uint64_t base = (rn == 31) ? get_sp(cpu) : cpu->x[rn];
		uint64_t addr = base +
			((uint64_t)((insn >> 10) & 0xFFFu)) * bytes;
		if(opc == 0) {
			if(EWVM_UNLIKELY(!fast_st(cpu, addr, bytes,
					get_x(cpu, rt))))
				return 0;
			return 1;
		}
		uint64_t raw = 0;
		if(EWVM_UNLIKELY(!fast_ld(cpu, addr, bytes, &raw)))
			return 0;
		uint64_t val;
		if(opc == 1) {
			val = raw;
		} else if(opc == 2) {
			if(size == 0)
				val = (uint64_t)(uint32_t)(int32_t)(int8_t)raw;
			else if(size == 1)
				val = (uint64_t)(uint32_t)(int32_t)(int16_t)raw;
			else
				val = (uint64_t)(int64_t)(int32_t)(uint32_t)raw;
		} else {
			if(size == 0)
				val = (uint64_t)(int64_t)(int8_t)raw;
			else
				val = (uint64_t)(int64_t)(int16_t)raw;
		}
		set_x(cpu, rt, val);
		return 1;
	}
	if(b29_27 == 5u) { /* load/store pair (integer registers) */
		int opc = (int)((insn >> 30) & 3u);
		if(opc == 3 || ((insn >> 25) & 1u) != 0 ||
				((insn >> 26) & 1u) != 0)
			return 0;
		int mode = (int)((insn >> 23) & 3u);
		int L = (int)((insn >> 22) & 1u);
		if(!L && (opc == 1 || opc == 3))
			return 0;
		int64_t imm7 = sext((insn >> 15) & 0x7Fu, 7);
		int rt2 = (int)((insn >> 10) & 31u);
		int rn = (int)((insn >> 5) & 31u);
		int rt = (int)(insn & 31u);
		unsigned esize = (opc == 2) ? 8u : 4u;
		int64_t off = imm7 * (int64_t)esize;
		uint64_t base = (rn == 31) ? get_sp(cpu) : cpu->x[rn];
		uint64_t addr = (mode == 1) ? base :
			(uint64_t)((int64_t)base + off);
		if(L) {
			uint64_t v1 = 0, v2 = 0;
			if(EWVM_UNLIKELY(!fast_ld(cpu, addr, esize, &v1) ||
					!fast_ld(cpu, addr + esize, esize,
						&v2)))
				return 0;
			if(opc == 1) { /* LDPSW */
				v1 = (uint64_t)(int64_t)(int32_t)(uint32_t)v1;
				v2 = (uint64_t)(int64_t)(int32_t)(uint32_t)v2;
			} else if(opc == 0) {
				v1 &= 0xffffffffULL;
				v2 &= 0xffffffffULL;
			}
			set_x(cpu, rt, v1);
			set_x(cpu, rt2, v2);
			if(mode == 1 || mode == 3)
				set_rsp(cpu, rn,
					(uint64_t)((int64_t)base + off));
		} else {
			if(EWVM_UNLIKELY(!fast_st(cpu, addr, esize,
					get_x(cpu, rt))))
				return 0;
			if(EWVM_UNLIKELY(!fast_st(cpu, addr + esize, esize,
					get_x(cpu, rt2))))
				return 0;
			if(mode == 1 || mode == 3)
				set_rsp(cpu, rn,
					(uint64_t)((int64_t)base + off));
		}
		return 1;
	}
	return 0;
}

int cpu_run(ewvm_cpu_t* cpu, uint32_t max_insns) {
	ewvm_vm_t* vm = cpu->vm;
#if defined(__aarch64__)
	{
		int jr = jit_run(cpu, max_insns);
		if(jr != -2)
			return jr;
	}
#endif
	/* Cached host pointer to the 4 KiB page currently being fetched from;
	 * dropped whenever the guest flushes its TLB (tlb_gen changes). */
	const uint8_t* fpage = NULL;
	uint64_t fvpage = ~0ULL;
	uint32_t fgen = 0;
	uint32_t n = 0;
	uint64_t icount = cpu->icount;
	while(n < max_insns) {
		if(EWVM_UNLIKELY(cpu->wfi)) {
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
		/* Timer / IRQ poll every 1024 instructions keeps ~1 ms timer
		 * resolution at interpreter speed without paying for the host
		 * clock query on every step. */
		if((n & 8191u) == 0) {
			if(EWVM_UNLIKELY(cpu->halted || cpu->poweroff ||
					cpu->fault || cpu->reset ||
					vm->stop_requested)) {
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
		uint64_t cur_pc = cpu->pc;
		uint32_t insn;
		if(EWVM_LIKELY(fpage != NULL && (cur_pc >> 12) == fvpage &&
				fgen == cpu->tlb_gen)) {
			memcpy(&insn, fpage + (cur_pc & 0xFFFu), 4);
		} else {
			fpage = NULL;
			uint64_t pa = 0;
			if(tlb_fast_translate(cpu, cur_pc, 0, 1, &pa) == 0) {
				uint64_t page = pa & ~PAGE_MASK;
				uint64_t off = page - vm->ram_base;
				if(off <= vm->ram_size &&
						vm->ram_size - off >= 4096ULL) {
					fpage = vm->ram + off;
					fvpage = cur_pc >> 12;
					fgen = cpu->tlb_gen;
					memcpy(&insn,
						fpage + (cur_pc & 0xFFFu), 4);
				}
			}
			if(fpage == NULL) {
				if(va_fetch(cpu, cur_pc, &insn) != 0) {
					data_abort(cpu, cur_pc, cur_pc, 0, 1);
					icount++;
					n++;
					continue;
				}
			}
		}
		cpu->pc = cur_pc + 4;
		int r = 0;
		unsigned op0 = (insn >> 25) & 0xFu;
		int handled;
		if(EWVM_LIKELY((op0 & 0xEu) == 0x8u))
			handled = fast_dp_imm(cpu, insn);
		else if((op0 & 0xEu) == 0xAu)
			handled = fast_branch(cpu, insn, cur_pc);
		else if((op0 & 0x5u) == 0x4u)
			handled = fast_ldst(cpu, insn, cur_pc);
		else if((op0 & 0x7u) == 0x5u)
			handled = fast_dp_reg(cpu, insn);
		else
			handled = 0;
		if(EWVM_UNLIKELY(!handled))
			r = exec_insn(cpu, insn, cur_pc);
		icount++;
		n++;
		if(EWVM_UNLIKELY(cpu->wfi))
			continue;
		if(EWVM_UNLIKELY(r != 0)) {
			/* exceptions and halt/stop paths: return to the top
			 * where exit conditions are checked */
			if(EWVM_UNLIKELY(cpu->halted || cpu->poweroff ||
					cpu->fault || cpu->reset ||
					vm->stop_requested)) {
				cpu->icount = icount;
				return 1;
			}
		}
	}
	cpu->icount = icount;
	return 0;
}

/* Execute exactly one guest instruction (used by the JIT dispatcher for
 * fallback instructions such as system registers, exclusive ops, FP/SIMD). */
int cpu_interp_one(ewvm_cpu_t* cpu) {
	uint64_t cur_pc = cpu->pc;
	uint32_t insn;
	if(va_fetch(cpu, cur_pc, &insn) != 0) {
		data_abort(cpu, cur_pc, cur_pc, 0, 1);
		cpu->icount++;
		return -1;
	}
	cpu->pc = cur_pc + 4;
	int r = 0;
	unsigned op0 = (insn >> 25) & 0xFu;
	int handled;
	if((op0 & 0xEu) == 0x8u)
		handled = fast_dp_imm(cpu, insn);
	else if((op0 & 0xEu) == 0xAu)
		handled = fast_branch(cpu, insn, cur_pc);
	else if((op0 & 0x5u) == 0x4u)
		handled = fast_ldst(cpu, insn, cur_pc);
	else if((op0 & 0x7u) == 0x5u)
		handled = fast_dp_reg(cpu, insn);
	else
		handled = 0;
	if(!handled)
		r = exec_insn(cpu, insn, cur_pc);
	cpu->icount++;
	return r;
}
