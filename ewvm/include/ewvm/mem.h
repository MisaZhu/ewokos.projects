/* Guest physical address space: RAM window + MMIO dispatch. */
#ifndef EWVM_MEM_H
#define EWVM_MEM_H

#include <stdint.h>
#include <ewvm/ewvm.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ewvm_mmio_ops {
	uint32_t (*read)(void* ctx, uint64_t off, unsigned size);
	void     (*write)(void* ctx, uint64_t off, uint64_t val, unsigned size);
} ewvm_mmio_ops_t;

void     mem_setup(ewvm_vm_t* vm, uint8_t* ram, uint64_t ram_size,
		uint64_t ram_base);
int      mem_add_mmio(ewvm_vm_t* vm, const char* name, uint64_t base,
		uint64_t size, const ewvm_mmio_ops_t* ops, void* ctx);

/* Host pointer for a guest physical range, or NULL when the range is
 * not (entirely) backed by RAM. */
uint8_t* mem_ram_host(ewvm_vm_t* vm, uint64_t pa);

/* Guest *physical* access helpers (MMIO aware). */
uint64_t mem_read(ewvm_vm_t* vm, uint64_t pa, unsigned size);
void     mem_write(ewvm_vm_t* vm, uint64_t pa, uint64_t val, unsigned size);

/* Copy helpers that split across RAM / MMIO boundaries. */
void     mem_read_buf(ewvm_vm_t* vm, uint64_t pa, void* dst, uint32_t len);
void     mem_write_buf(ewvm_vm_t* vm, uint64_t pa, const void* src,
		uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* EWVM_MEM_H */
