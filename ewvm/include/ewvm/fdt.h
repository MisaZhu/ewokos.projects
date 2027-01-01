/* Flattened Device Tree (FDT / DTB) writer.
 *
 * Node/property tokens are accumulated in the builder's scratch blocks
 * and serialised into the caller's buffer by fdt_finish(), which writes
 * the big-endian header.  A virt board DT is well under 4 KiB.
 */
#ifndef EWVM_FDT_H
#define EWVM_FDT_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EWVM_FDT_STRUCT_MAX  8192
#define EWVM_FDT_STRINGS_MAX 2048

typedef struct {
	uint8_t* buf;       /* destination buffer (set by fdt_begin) */
	size_t   cap;
	uint8_t  st[EWVM_FDT_STRUCT_MAX];
	size_t   st_len;
	char     str[EWVM_FDT_STRINGS_MAX];
	size_t   str_len;
	int      depth;
	int      overflow;
} ewvm_fdt_t;

void   fdt_begin(ewvm_fdt_t* f, void* buf, size_t cap);
void   fdt_begin_node(ewvm_fdt_t* f, const char* name);
void   fdt_end_node(ewvm_fdt_t* f);
void   fdt_prop(ewvm_fdt_t* f, const char* name, const void* data,
		size_t len);
void   fdt_prop_u32(ewvm_fdt_t* f, const char* name, uint32_t v);
void   fdt_prop_u64(ewvm_fdt_t* f, const char* name, uint64_t v);
void   fdt_prop_empty(ewvm_fdt_t* f, const char* name);
void   fdt_prop_string(ewvm_fdt_t* f, const char* name, const char* s);
void   fdt_prop_u32_array(ewvm_fdt_t* f, const char* name,
		const uint32_t* v, size_t n);
/* Finish: writes the header, returns total size or 0 on overflow. */
size_t fdt_finish(ewvm_fdt_t* f, uint32_t boot_cpuid);

#ifdef __cplusplus
}
#endif

#endif /* EWVM_FDT_H */
