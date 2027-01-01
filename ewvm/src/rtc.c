/* PL031 RTC model. */
#include <stdlib.h>
#include "internal.h"

struct rtc_state {
	ewvm_vm_t* vm;
	uint32_t load_val;
	uint32_t match;
	uint32_t cr;
	uint32_t imsc;
	uint32_t ris;
	uint64_t base_ns;
};

static uint32_t rtc_now(struct rtc_state* r) {
	uint64_t ns = 0;
	if(r->vm->host.real_ns != NULL)
		ns = r->vm->host.real_ns(r->vm->host.priv);
	return (uint32_t)(ns / 1000000000ULL);
}

static uint32_t rtc_read(struct rtc_state* r, uint64_t off, unsigned size) {
	(void)size;
	switch(off) {
		case 0x000: return rtc_now(r);
		case 0x004: return r->match;
		case 0x008: return r->load_val;
		case 0x00c: return r->cr;
		case 0x010: return r->imsc;
		case 0x014: return r->ris;
		case 0x018: return r->ris & r->imsc;
		/* PrimeCell ID registers */
		case 0xfe0: return 0x31;
		case 0xfe4: return 0x10;
		case 0xfe8: return 0x04;
		case 0xfec: return 0x00;
		case 0xff0: return 0x0d;
		case 0xff4: return 0xf0;
		case 0xff8: return 0x05;
		case 0xffc: return 0xb1;
	}
	return 0;
}

static void rtc_write(struct rtc_state* r, uint64_t off, uint64_t val,
		unsigned size) {
	(void)size;
	uint32_t v = (uint32_t)val;
	switch(off) {
		case 0x004: r->match = v; break;
		case 0x008: r->load_val = v; break;
		case 0x00c: r->cr = v & 1; break;
		case 0x010: r->imsc = v & 1; break;
		case 0x01c: r->ris &= ~(v & 1); break;
	}
}

static uint32_t rtc_mmio_read(void* ctx, uint64_t off, unsigned size) {
	return rtc_read((struct rtc_state*)ctx, off, size);
}
static void rtc_mmio_write(void* ctx, uint64_t off, uint64_t val,
		unsigned size) {
	rtc_write((struct rtc_state*)ctx, off, val, size);
}
static const ewvm_mmio_ops_t rtc_ops = { rtc_mmio_read, rtc_mmio_write };

rtc_state_t* rtc_create(ewvm_vm_t* vm) {
	struct rtc_state* r = (struct rtc_state*)calloc(1, sizeof(*r));
	if(r == NULL)
		return NULL;
	r->vm = vm;
	rtc_reset(r);
	mem_add_mmio(vm, "pl031", EWVM_RTC_BASE, 0x1000, &rtc_ops, r);
	vm->rtc = r;
	return r;
}

void rtc_destroy(rtc_state_t* r) {
	free(r);
}

void rtc_reset(rtc_state_t* r) {
	r->load_val = 0;
	r->match = 0;
	r->cr = 1;
	r->imsc = 0;
	r->ris = 0;
}
