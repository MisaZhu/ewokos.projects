/* Internal VM state shared by ewvm modules (not a public header). */
#ifndef EWVM_INTERNAL_H
#define EWVM_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include <ewvm/ewvm.h>
#include <ewvm/mem.h>
#include <ewvm/cpu.h>
#include <ewvm/device.h>
#include <ewvm/virtio.h>
#include <ewvm/disk.h>

typedef struct {
	uint64_t base;
	uint64_t size;
	const ewvm_mmio_ops_t* ops;
	void*    ctx;
	char     name[24];
} ewvm_mmio_region_t;

struct ewvm_vm {
	ewvm_config_t cfg;
	ewvm_host_t   host;
	int           verbose;

	/* guest physical memory */
	uint8_t* ram;
	uint64_t ram_size;
	uint64_t ram_base;
	ewvm_mmio_region_t mmio[EWVM_MAX_MMIO];
	int      nmmio;
	uint64_t unmapped_accesses;

	/* cpu */
	ewvm_cpu_t cpu;

	/* platform */
	gic_state_t*  gic;
	uart_state_t* uart;
	rtc_state_t*  rtc;
	uint64_t      timer_poll_ns;

	/* storage */
	ewvm_disk_t*  disks[EWVM_MAX_DISKS];
	int           ndisks;
	void*         blk[EWVM_MAX_DISKS];

	/* virtio devices (opaque handles) */
	ewvm_virtio_dev_t* virtio_devs[EWVM_VIRTIO_MAX];
	int           nvirtio;
	void* gpu;
	void* kbd;
	void* mouse;
	void* rng;
	void* net;
	uint32_t mouse_buttons;

	/* boot / FDT */
	int      guest_loaded;
	uint64_t boot_pc;
	uint32_t boot_pstate;
	uint8_t* dtb_buf;
	uint64_t dtb_pa;
	uint64_t dtb_size;
	uint64_t initrd_pa;
	uint64_t initrd_size;

	/* lifecycle */
	int      running;
	int      stop_requested;
	int      exit_code;
};

/* logging */
void vm_log(ewvm_vm_t* vm, const char* fmt, ...);
void vm_error(ewvm_vm_t* vm, const char* fmt, ...);

/* interrupt plumbing */
void vm_raise_irq(ewvm_vm_t* vm, uint32_t intid);
void vm_lower_irq(ewvm_vm_t* vm, uint32_t intid);
void vm_request_stop(ewvm_vm_t* vm, int code);

/* virtio transport teardown (frees transports and device priv state) */
void virtio_mmio_destroy_all(ewvm_vm_t* vm);

/* JIT (jit.c) and interpreter helpers (cpu.c) */
int  jit_run(ewvm_cpu_t* cpu, uint32_t max_insns);
void jit_flush(void);
void jit_invalidate_page(ewvm_cpu_t* cpu, uint64_t va);
void jit_invalidate_all(void);
int  cpu_va_fetch(ewvm_cpu_t* cpu, uint64_t va, uint32_t* insn);
int  cpu_va_to_pa(ewvm_cpu_t* cpu, uint64_t va, uint64_t* pa);
uint64_t cpu_tlb_refill(ewvm_cpu_t* cpu, uint64_t va, unsigned size,
	int write);
int  cpu_jit_excl(ewvm_cpu_t* cpu, uint32_t insn);
uint64_t cpu_jit_mrs(ewvm_cpu_t* cpu, uint32_t insn);
int  cpu_interp_one(ewvm_cpu_t* cpu);
int  jit_is_code_page(ewvm_cpu_t* cpu, uint64_t pa);
void jit_note_write(ewvm_cpu_t* cpu, uint64_t pa, unsigned size);

#endif /* EWVM_INTERNAL_H */
