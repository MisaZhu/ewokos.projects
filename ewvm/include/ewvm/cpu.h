/* AArch64 vCPU: architectural state + interpreter entry points. */
#ifndef EWVM_CPU_H
#define EWVM_CPU_H

#include <stdint.h>
#include <ewvm/ewvm.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CPU_TLB_SIZE 2048

typedef struct {
	uint64_t vpage;   /* guest virtual page (va >> 12) */
	uint64_t ppage;   /* guest physical page (pa >> 12) */
	uint8_t  perms;   /* 1 RO, 2 EL0 access, 4 UXN, 8 PXN */
	uint8_t  asid;
	uint8_t  valid;
	uint8_t  jit_fast;   /* non-zero if host_page is valid for JIT fast path */
	uint8_t  pad[4];
	uint64_t host_page;  /* host pointer to the mapped guest RAM page */
} ewvm_tlb_entry_t;

/* PSTATE bit layout kept in ewvm_cpu_t.pstate (matches SPSR_EL1):
 * [31:28] N Z C V, [9:6] D A I F, [3:0] M (0b0101 = EL1h). */
#define PSTATE_N  (1u << 31)
#define PSTATE_Z  (1u << 30)
#define PSTATE_C  (1u << 29)
#define PSTATE_V  (1u << 28)
#define PSTATE_D  (1u << 9)
#define PSTATE_A  (1u << 8)
#define PSTATE_I  (1u << 7)
#define PSTATE_F  (1u << 6)
#define PSTATE_EL(p)   (((p) >> 2) & 3u)
#define PSTATE_SP(p)   ((p) & 1u)
#define PSTATE_MODE_EL0T 0x0u
#define PSTATE_MODE_EL1t 0x4u
#define PSTATE_MODE_EL1h 0x5u

typedef struct ewvm_cpu {
	ewvm_vm_t* vm;

	/* general purpose + SP banking */
	uint64_t x[31];
	uint64_t sp_el[2];        /* [0] = SP_EL0, [1] = SP_EL1 */
	uint64_t pc;
	uint32_t pstate;

	/* FP/SIMD (16-byte aligned for JIT q accesses) */
	uint64_t v[32][2] __attribute__((aligned(16)));
	uint32_t fpcr, fpsr;

	/* EL1 exception state */
	uint64_t elr_el1, spsr_el1, esr_el1, far_el1, vbar_el1;

	/* MMU / system control */
	uint64_t sctlr_el1, ttbr0_el1, ttbr1_el1, tcr_el1, mair_el1;
	uint64_t cpacr_el1, actlr_el1;
	uint64_t vbar_el2;        /* unused, kept for HCR-less systems */
	uint32_t contextidr_el1;
	uint64_t tpidr_el0, tpidr_el1, tpidrro_el0;
	uint64_t mpidr_el1, midr_el1, revidr_el1;

	/* generic timer */
	uint64_t cntfrq_el0;
	uint64_t cntv_ctl, cntv_cval;
	uint64_t cntp_ctl, cntp_cval;
	uint64_t cntvoff;
	uint64_t cntkctl_el1;

	/* cache / tlb config read-only values */
	uint64_t ctr_el0, clidr_el1, ccsidr_el1, id_aa64pfr0_el1;

	/* TLB */
	ewvm_tlb_entry_t tlb[CPU_TLB_SIZE];
	uint32_t tlb_gen;         /* bumped on every flush (guards fetch cache) */

	/* transient MMU fault status */
	uint32_t abort_dfsr;
	uint64_t abort_far;

	/* local exclusive monitor (single vCPU) */
	uint64_t excl_addr;
	uint32_t excl_size;
	int      excl_valid;

	/* execution state */
	uint64_t icount;
	uint32_t cpuid;           /* MPIDR affinity value */
	int      wfi;             /* waiting for interrupt */
	int      halted;          /* PSCI CPU_OFF */
	int      poweroff;        /* PSCI SYSTEM_OFF */
	int      reset;           /* PSCI SYSTEM_RESET */
	int      fault;           /* unrecoverable guest fault */
	uint64_t fault_pc;
	uint32_t fault_esr;
} ewvm_cpu_t;

void cpu_init(ewvm_vm_t* vm, ewvm_cpu_t* cpu);
void cpu_reset(ewvm_cpu_t* cpu, uint32_t pstate, uint64_t pc, uint64_t x0);
int  cpu_run(ewvm_cpu_t* cpu, uint32_t max_insns);

/* Timer / interrupt plumbing (implemented in cpu.c, used by vm.c). */
uint64_t cpu_cntvct(const ewvm_cpu_t* cpu);
void     cpu_timer_poll(ewvm_cpu_t* cpu);
int      cpu_take_irq(ewvm_cpu_t* cpu);

void     cpu_flush_tlb(ewvm_cpu_t* cpu);

#ifdef __cplusplus
}
#endif

#endif /* EWVM_CPU_H */
