/* GICv2 distributor + CPU interface (single core). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"

#define MAX_IRQ  128
#define W32      (MAX_IRQ / 32)

struct gic_state {
	ewvm_vm_t* vm;
	uint32_t dist_ctlr;
	uint32_t cpu_ctlr;
	uint32_t pmr;
	uint32_t bpr;
	uint32_t enabled[W32];
	uint32_t pending[W32];
	uint32_t active[W32];
	uint8_t  priority[MAX_IRQ];
	uint8_t  target[MAX_IRQ];
	uint32_t config[MAX_IRQ / 16];   /* 2 bits per irq */
	uint32_t last_ack;
};

static inline int test_bit(const uint32_t* b, uint32_t i) {
	return (b[i >> 5] >> (i & 31)) & 1u;
}
static inline void set_bit(uint32_t* b, uint32_t i) {
	b[i >> 5] |= (1u << (i & 31));
}
static inline void clr_bit(uint32_t* b, uint32_t i) {
	b[i >> 5] &= ~(1u << (i & 31));
}

static int gic_deliverable(const struct gic_state* g) {
	if((g->dist_ctlr & 3u) == 0 || (g->cpu_ctlr & 1u) == 0)
		return 0;
	if(g->pmr == 0)
		return 0;
	/* Fast reject: no enabled pending inactive line at all.  This runs on
	 * every IRQ poll of the interpreter, so avoid the per-line priority
	 * scan while the GIC is idle. */
	uint32_t any = 0;
	for(int w = 0; w < W32; w++)
		any |= g->enabled[w] & g->pending[w] & ~g->active[w];
	if(any == 0)
		return 0;
	for(uint32_t i = 0; i < MAX_IRQ; i++) {
		if(!test_bit(g->enabled, i) || !test_bit(g->pending, i))
			continue;
		if(test_bit(g->active, i))
			continue;
		if(g->priority[i] >= (uint8_t)g->pmr)
			continue;
		return 1;
	}
	return 0;
}

/* GIC distributor registers */
static uint32_t gicd_read(struct gic_state* g, uint64_t off, unsigned size) {
	(void)size;
	if(off == 0x000) return g->dist_ctlr;
	if(off == 0x004) {
		/* ITLinesNumber: (89/32)-1 = 1 (64 lines) ... advertise 64 SPIs
		 * worth: bits [4:0] = (MAX_IRQ/32)-1, CPUNumber=0 */
		return (uint32_t)((MAX_IRQ / 32 - 1) & 0x1f);
	}
	if(off == 0x008) return 0x0100043b; /* IIDR */
	if(off >= 0x080 && off < 0x084) {
		uint32_t v = 0;
		for(uint32_t i = 0; i < 32 && i < MAX_IRQ; i++)
			if(g->target[i] & 1) v |= (1u << i);
		return v;
	}
	if(off >= 0x100 && off < 0x100 + W32 * 4)
		return g->enabled[(off - 0x100) / 4];
	if(off >= 0x180 && off < 0x180 + W32 * 4)
		return g->enabled[(off - 0x180) / 4];
	if(off >= 0x200 && off < 0x200 + W32 * 4)
		return g->pending[(off - 0x200) / 4];
	if(off >= 0x280 && off < 0x280 + W32 * 4)
		return g->pending[(off - 0x280) / 4];
	if(off >= 0x300 && off < 0x300 + W32 * 4)
		return g->active[(off - 0x300) / 4];
	if(off >= 0x380 && off < 0x380 + W32 * 4)
		return g->active[(off - 0x380) / 4];
	if(off >= 0x400 && off < 0x400 + MAX_IRQ) {
		uint64_t i = off - 0x400;
		uint32_t v = 0;
		for(unsigned k = 0; k < 4 && i + k < MAX_IRQ; k++)
			v |= (uint32_t)g->priority[i + k] << (8 * k);
		return v;
	}
	if(off >= 0x800 && off < 0x800 + MAX_IRQ) {
		uint64_t i = off - 0x800;
		uint32_t v = 0;
		for(unsigned k = 0; k < 4 && i + k < MAX_IRQ; k++)
			v |= (uint32_t)g->target[i + k] << (8 * k);
		return v;
	}
	if(off >= 0xc00 && off < 0xc00 + (MAX_IRQ / 16) * 4)
		return g->config[(off - 0xc00) / 4];
	return 0;
}

static void gicd_write(struct gic_state* g, uint64_t off, uint64_t val,
		unsigned size) {
	uint32_t v = (uint32_t)val;
	if(off == 0x000) {
		g->dist_ctlr = v & 3u;
		return;
	}
	if(off == 0x080) {
		for(uint32_t i = 0; i < 32; i++)
			g->target[i] = (v & (1u << i)) ? 1 : 0;
		return;
	}
	if(off >= 0x100 && off < 0x100 + W32 * 4) {
		g->enabled[(off - 0x100) / 4] |= v;
		return;
	}
	if(off >= 0x180 && off < 0x180 + W32 * 4) {
		g->enabled[(off - 0x180) / 4] &= ~v;
		return;
	}
	if(off >= 0x200 && off < 0x200 + W32 * 4) {
		uint32_t* b = &g->pending[(off - 0x200) / 4];
		*b |= v;
		return;
	}
	if(off >= 0x280 && off < 0x280 + W32 * 4) {
		uint32_t* b = &g->pending[(off - 0x280) / 4];
		*b &= ~v;
		return;
	}
	if(off >= 0x300 && off < 0x300 + W32 * 4) {
		g->active[(off - 0x300) / 4] |= v;
		return;
	}
	if(off >= 0x380 && off < 0x380 + W32 * 4) {
		g->active[(off - 0x380) / 4] &= ~v;
		return;
	}
	if(off >= 0x400 && off < 0x400 + MAX_IRQ) {
		uint64_t i = off - 0x400;
		if(size == 1) {
			if(i < MAX_IRQ) g->priority[i] = (uint8_t)v;
		} else {
			for(unsigned k = 0; k < size && i + k < MAX_IRQ; k++)
				g->priority[i + k] = (uint8_t)(v >> (8 * k));
		}
		return;
	}
	if(off >= 0x800 && off < 0x800 + MAX_IRQ) {
		uint64_t i = off - 0x800;
		if(size == 1) {
			if(i < MAX_IRQ) g->target[i] = (uint8_t)v;
		} else {
			for(unsigned k = 0; k < size && i + k < MAX_IRQ; k++)
				g->target[i + k] = (uint8_t)(v >> (8 * k));
		}
		return;
	}
	if(off >= 0xc00 && off < 0xc00 + (MAX_IRQ / 16) * 4) {
		g->config[(off - 0xc00) / 4] = v;
		return;
	}
	if(off == 0xf00) {
		/* SGIR: software generated interrupt. Single core, so only
		 * self-targeted SGIs matter (Linux uses them for irq_work
		 * self-IPIs and reschedule IPIs). Filter 0 = target list,
		 * 1 = all other CPUs (nobody here), 2 = requester only. */
		uint32_t intid = v & 0xfu;
		uint32_t filter = (v >> 24) & 3u;
		uint32_t targets = (v >> 16) & 0xffu;
		if(filter == 2 || (filter == 0 && (targets & 1u)))
			set_bit(g->pending, intid);
		return;
	}
}

static uint32_t gicd_mmio_read(void* ctx, uint64_t off, unsigned size) {
	return gicd_read((struct gic_state*)ctx, off, size);
}
static void gicd_mmio_write(void* ctx, uint64_t off, uint64_t val,
		unsigned size) {
	gicd_write((struct gic_state*)ctx, off, val, size);
}
static const ewvm_mmio_ops_t gicd_ops = { gicd_mmio_read, gicd_mmio_write };

static uint32_t gicc_read(struct gic_state* g, uint64_t off, unsigned size) {
	(void)size;
	switch(off) {
		case 0x000: return g->cpu_ctlr;
		case 0x004: return g->pmr;
		case 0x008: return g->bpr;
		case 0x00c: return gic_ack(g);
		case 0x014: return g->last_ack; /* RPR */
		case 0x018: {
			/* HPPIR: highest priority pending irq without acking */
			uint32_t best = 1023;
			uint32_t prio = 256;
			for(uint32_t i = 0; i < MAX_IRQ; i++) {
				if(!test_bit(g->enabled, i) || !test_bit(g->pending, i))
					continue;
				if(g->priority[i] < prio) {
					prio = g->priority[i];
					best = i;
				}
			}
			return best;
		}
		case 0x0fc: return 0x0102043b; /* IIDR */
	}
	return 0;
}

static void gicc_write(struct gic_state* g, uint64_t off, uint64_t val,
		unsigned size) {
	(void)size;
	uint32_t v = (uint32_t)val;
	switch(off) {
		case 0x000: g->cpu_ctlr = v & 3u; return;
		case 0x004: g->pmr = v & 0xff; return;
		case 0x008: g->bpr = v & 7; return;
		case 0x010: gic_eoi(g, v & 0x3ff); return;
		case 0x1000: /* GICC_DIR (deactivate, split EOI mode) */
			gic_eoi(g, v & 0x3ff);
			return;
	}
}

static uint32_t gicc_mmio_read(void* ctx, uint64_t off, unsigned size) {
	return gicc_read((struct gic_state*)ctx, off, size);
}
static void gicc_mmio_write(void* ctx, uint64_t off, uint64_t val,
		unsigned size) {
	gicc_write((struct gic_state*)ctx, off, val, size);
}
static const ewvm_mmio_ops_t gicc_ops = { gicc_mmio_read, gicc_mmio_write };

gic_state_t* gic_create(ewvm_vm_t* vm) {
	struct gic_state* g = (struct gic_state*)calloc(1, sizeof(*g));
	if(g == NULL)
		return NULL;
	g->vm = vm;
	g->last_ack = 1023;
	gic_reset(g);
	mem_add_mmio(vm, "gicd", EWVM_GICD_BASE, 0x10000, &gicd_ops, g);
	mem_add_mmio(vm, "gicc", EWVM_GICC_BASE, 0x10000, &gicc_ops, g);
	vm->gic = g;
	return g;
}

void gic_destroy(gic_state_t* g) {
	free(g);
}

void gic_reset(gic_state_t* g) {
	memset(g->enabled, 0, sizeof(g->enabled));
	memset(g->pending, 0, sizeof(g->pending));
	memset(g->active, 0, sizeof(g->active));
	memset(g->target, 0, sizeof(g->target));
	memset(g->config, 0, sizeof(g->config));
	for(uint32_t i = 0; i < MAX_IRQ; i++)
		g->priority[i] = 0xa0;
	g->dist_ctlr = 0;
	g->cpu_ctlr = 0;
	g->pmr = 0;
	g->bpr = 0;
	g->last_ack = 1023;
}

void gic_raise(gic_state_t* g, uint32_t intid) {
	if(g == NULL || intid >= MAX_IRQ)
		return;
	set_bit(g->pending, intid);
}

void gic_lower(gic_state_t* g, uint32_t intid) {
	if(g == NULL || intid >= MAX_IRQ)
		return;
	clr_bit(g->pending, intid);
}

uint32_t gic_ack(gic_state_t* g) {
	if(g == NULL || (g->dist_ctlr & 3u) == 0 || (g->cpu_ctlr & 1u) == 0)
		return 1023;
	uint32_t best = 1023;
	uint32_t prio = (g->pmr < 256) ? g->pmr : 256;
	for(uint32_t i = 0; i < MAX_IRQ; i++) {
		if(!test_bit(g->enabled, i) || !test_bit(g->pending, i))
			continue;
		if(test_bit(g->active, i))
			continue;
		if(g->priority[i] < prio) {
			prio = g->priority[i];
			best = i;
		}
	}
	if(best != 1023) {
		clr_bit(g->pending, best);
		set_bit(g->active, best);
		g->last_ack = best;
	} else {
		g->last_ack = 1023;
	}
	return best;
}

void gic_eoi(gic_state_t* g, uint32_t intid) {
	if(g == NULL || intid >= MAX_IRQ)
		return;
	clr_bit(g->active, intid);
}

int gic_pending(const gic_state_t* g) {
	return gic_deliverable(g);
}
