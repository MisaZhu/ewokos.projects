/* Guest physical memory: RAM window + MMIO dispatch. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"

void mem_setup(ewvm_vm_t* vm, uint8_t* ram, uint64_t ram_size,
		uint64_t ram_base) {
	vm->ram = ram;
	vm->ram_size = ram_size;
	vm->ram_base = ram_base;
	vm->nmmio = 0;
	vm->unmapped_accesses = 0;
}

int mem_add_mmio(ewvm_vm_t* vm, const char* name, uint64_t base,
		uint64_t size, const ewvm_mmio_ops_t* ops, void* ctx) {
	if(vm->nmmio >= EWVM_MAX_MMIO || ops == NULL)
		return -1;
	ewvm_mmio_region_t* r = &vm->mmio[vm->nmmio++];
	r->base = base;
	r->size = size;
	r->ops = ops;
	r->ctx = ctx;
	snprintf(r->name, sizeof(r->name), "%s", name != NULL ? name : "mmio");
	return 0;
}

uint8_t* mem_ram_host(ewvm_vm_t* vm, uint64_t pa) {
	if(vm->ram == NULL || pa < vm->ram_base)
		return NULL;
	uint64_t off = pa - vm->ram_base;
	if(off >= vm->ram_size)
		return NULL;
	return vm->ram + off;
}

static inline int in_ram(const ewvm_vm_t* vm, uint64_t pa, unsigned size) {
	if(vm->ram == NULL || pa < vm->ram_base)
		return 0;
	uint64_t off = pa - vm->ram_base;
	return off <= vm->ram_size && (uint64_t)size <= vm->ram_size - off;
}

uint64_t mem_read(ewvm_vm_t* vm, uint64_t pa, unsigned size) {
	if(in_ram(vm, pa, size)) {
		const uint8_t* p = vm->ram + (pa - vm->ram_base);
		switch(size) {
			case 1: return p[0];
			case 2: return (uint64_t)p[0] | ((uint64_t)p[1] << 8);
			case 4: {
				uint32_t v;
				memcpy(&v, p, 4);
				return v;
			}
			case 8: {
				uint64_t v;
				memcpy(&v, p, 8);
				return v;
			}
		}
	}
	for(int i = 0; i < vm->nmmio; i++) {
		ewvm_mmio_region_t* r = &vm->mmio[i];
		if(pa >= r->base && pa + size <= r->base + r->size) {
			if(r->ops->read != NULL)
				return r->ops->read(r->ctx, pa - r->base, size);
			return 0;
		}
	}
	vm->unmapped_accesses++;
	return 0;
}

uint64_t ewvm_dbg_mmio_w[EWVM_MAX_MMIO]; /* TEMP diag */
uint64_t ewvm_dbg_ram_w;                 /* TEMP diag */

void mem_write(ewvm_vm_t* vm, uint64_t pa, uint64_t val, unsigned size) {
	if(in_ram(vm, pa, size)) {
		ewvm_dbg_ram_w++; /* TEMP diag */
		uint8_t* p = vm->ram + (pa - vm->ram_base);
		switch(size) {
			case 1: p[0] = (uint8_t)val; return;
			case 2: p[0] = (uint8_t)val; p[1] = (uint8_t)(val >> 8); return;
			case 4: { uint32_t v = (uint32_t)val; memcpy(p, &v, 4); return; }
			case 8: { uint64_t v = val; memcpy(p, &v, 8); return; }
		}
	}
	for(int i = 0; i < vm->nmmio; i++) {
		ewvm_mmio_region_t* r = &vm->mmio[i];
		if(pa >= r->base && pa + size <= r->base + r->size) {
			{ /* TEMP diag: count writes per region */
				static uint64_t cnt[EWVM_MAX_MMIO];
				static int rep;
				cnt[i]++;
				if((++rep & 0xfffff) == 0) {
					fprintf(stderr, "[mmio-w]");
					for(int j = 0; j < vm->nmmio; j++)
						fprintf(stderr, " %s=%llu", vm->mmio[j].name,
								(unsigned long long)cnt[j]);
					fprintf(stderr, "\n");
				}
			}
			if(r->ops->write != NULL)
				r->ops->write(r->ctx, pa - r->base, val, size);
			return;
		}
	}
	{ /* TEMP diag: log first unmapped writes */
		static int n;
		if(n < 30) {
			fprintf(stderr, "[mmio-w] unmapped pa=%llx val=%llx size=%u\n",
					(unsigned long long)pa, (unsigned long long)val, size);
			n++;
		}
	}
	vm->unmapped_accesses++;
}

void mem_read_buf(ewvm_vm_t* vm, uint64_t pa, void* dst, uint32_t len) {
	uint8_t* out = (uint8_t*)dst;
	uint32_t done = 0;
	while(done < len) {
		uint64_t cur = pa + done;
		uint32_t remain = len - done;
		/* fast path: whole request inside RAM */
		if(in_ram(vm, cur, remain)) {
			memcpy(out + done, vm->ram + (cur - vm->ram_base), remain);
			return;
		}
		/* RAM prefix */
		if(cur >= vm->ram_base && cur < vm->ram_base + vm->ram_size) {
			uint64_t off = cur - vm->ram_base;
			uint32_t n = (uint32_t)(vm->ram_size - off);
			if(n > remain) n = remain;
			memcpy(out + done, vm->ram + off, n);
			done += n;
			continue;
		}
		/* MMIO: do it a byte at a time for sub-word correctness */
		out[done] = (uint8_t)mem_read(vm, cur, 1);
		done++;
	}
}

void mem_write_buf(ewvm_vm_t* vm, uint64_t pa, const void* src,
		uint32_t len) {
	const uint8_t* in = (const uint8_t*)src;
	uint32_t done = 0;
	while(done < len) {
		uint64_t cur = pa + done;
		uint32_t remain = len - done;
		if(in_ram(vm, cur, remain)) {
			memcpy(vm->ram + (cur - vm->ram_base), in + done, remain);
			return;
		}
		if(cur >= vm->ram_base && cur < vm->ram_base + vm->ram_size) {
			uint64_t off = cur - vm->ram_base;
			uint32_t n = (uint32_t)(vm->ram_size - off);
			if(n > remain) n = remain;
			memcpy(vm->ram + off, in + done, n);
			done += n;
			continue;
		}
		mem_write(vm, cur, in[done], 1);
		done++;
	}
}
