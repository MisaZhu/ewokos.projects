/* Flattened Device Tree (DTB) writer. */
#include <string.h>
#include <ewvm/fdt.h>

#define FDT_MAGIC     0xd00dfeedu
#define FDT_VERSION   17
#define FDT_LAST_COMP 16
#define HDR_SIZE      40
#define RSV_SIZE      16

#define FDT_BEGIN_NODE 1
#define FDT_END_NODE   2
#define FDT_PROP       3
#define FDT_END        9

static void put_be32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

void fdt_begin(ewvm_fdt_t* f, void* buf, size_t cap) {
	memset(f, 0, sizeof(*f));
	f->buf = (uint8_t*)buf;
	f->cap = cap;
	if(cap < HDR_SIZE + RSV_SIZE + 64)
		f->overflow = 1;
}

static void st_u32(ewvm_fdt_t* f, uint32_t v) {
	if(f->st_len + 4 > sizeof(f->st)) {
		f->overflow = 1;
		return;
	}
	put_be32(f->st + f->st_len, v);
	f->st_len += 4;
}

static void st_bytes(ewvm_fdt_t* f, const void* p, size_t len) {
	if(f->st_len + len > sizeof(f->st)) {
		f->overflow = 1;
		return;
	}
	memcpy(f->st + f->st_len, p, len);
	f->st_len += len;
}

static uint32_t fdt_string(ewvm_fdt_t* f, const char* s) {
	size_t pos = 0;
	while(pos < f->str_len) {
		if(strcmp(f->str + pos, s) == 0)
			return (uint32_t)pos;
		pos += strlen(f->str + pos) + 1;
	}
	size_t len = strlen(s) + 1;
	if(f->str_len + len > sizeof(f->str)) {
		f->overflow = 1;
		return 0;
	}
	uint32_t off = (uint32_t)f->str_len;
	memcpy(f->str + f->str_len, s, len);
	f->str_len += len;
	return off;
}

static void pad4(ewvm_fdt_t* f) {
	while((f->st_len & 3u) != 0) {
		uint8_t z = 0;
		st_bytes(f, &z, 1);
	}
}

void fdt_begin_node(ewvm_fdt_t* f, const char* name) {
	st_u32(f, FDT_BEGIN_NODE);
	st_bytes(f, name, strlen(name) + 1);
	pad4(f);
	f->depth++;
}

void fdt_end_node(ewvm_fdt_t* f) {
	st_u32(f, FDT_END_NODE);
	f->depth--;
}

void fdt_prop(ewvm_fdt_t* f, const char* name, const void* data, size_t len) {
	uint32_t nameoff = fdt_string(f, name);
	st_u32(f, FDT_PROP);
	st_u32(f, (uint32_t)len);
	st_u32(f, nameoff);
	if(len > 0)
		st_bytes(f, data, len);
	pad4(f);
}

void fdt_prop_u32(ewvm_fdt_t* f, const char* name, uint32_t v) {
	uint8_t b[4];
	put_be32(b, v);
	fdt_prop(f, name, b, 4);
}

void fdt_prop_u64(ewvm_fdt_t* f, const char* name, uint64_t v) {
	uint8_t b[8];
	put_be32(b, (uint32_t)(v >> 32));
	put_be32(b + 4, (uint32_t)v);
	fdt_prop(f, name, b, 8);
}

void fdt_prop_empty(ewvm_fdt_t* f, const char* name) {
	fdt_prop(f, name, NULL, 0);
}

void fdt_prop_string(ewvm_fdt_t* f, const char* name, const char* s) {
	fdt_prop(f, name, s, strlen(s) + 1);
}

void fdt_prop_u32_array(ewvm_fdt_t* f, const char* name,
		const uint32_t* v, size_t n) {
	uint8_t tmp[128];
	if(n > sizeof(tmp) / 4)
		n = sizeof(tmp) / 4;
	for(size_t i = 0; i < n; i++)
		put_be32(tmp + i * 4, v[i]);
	fdt_prop(f, name, tmp, n * 4);
}

size_t fdt_finish(ewvm_fdt_t* f, uint32_t boot_cpuid) {
	if(f->overflow)
		return 0;
	st_u32(f, FDT_END);
	size_t struct_off = HDR_SIZE + RSV_SIZE;
	size_t off_strings = struct_off + f->st_len;
	size_t total = off_strings + f->str_len;
	if(total > f->cap)
		return 0;

	memset(f->buf, 0, HDR_SIZE + RSV_SIZE); /* empty mem_rsvmap */
	memcpy(f->buf + struct_off, f->st, f->st_len);
	memcpy(f->buf + off_strings, f->str, f->str_len);

	put_be32(f->buf + 0, FDT_MAGIC);
	put_be32(f->buf + 4, (uint32_t)total);
	put_be32(f->buf + 8, (uint32_t)struct_off);
	put_be32(f->buf + 12, (uint32_t)off_strings);
	put_be32(f->buf + 16, HDR_SIZE);
	put_be32(f->buf + 20, FDT_VERSION);
	put_be32(f->buf + 24, FDT_LAST_COMP);
	put_be32(f->buf + 28, boot_cpuid);
	put_be32(f->buf + 32, (uint32_t)f->str_len);
	put_be32(f->buf + 36, (uint32_t)f->st_len);
	return total;
}
