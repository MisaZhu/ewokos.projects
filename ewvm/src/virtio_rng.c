/* virtio-rng: guest entropy from the host RNG callback. */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

#define RNG_QUEUE_MAX 64

struct virtio_rng_state {
	ewvm_virtio_dev_t* dev;
	uint32_t lcg;
};

static uint32_t rng_next(struct virtio_rng_state* s) {
	ewvm_vm_t* vm = s->dev->vm;
	if(vm->host.random != NULL)
		return vm->host.random(vm->host.priv);
	s->lcg = s->lcg * 1664525u + 1013904223u;
	return s->lcg;
}

static void rng_notify(void* priv, uint32_t queue) {
	struct virtio_rng_state* s = (struct virtio_rng_state*)priv;
	ewvm_virtio_dev_t* dev = s->dev;
	if(dev == NULL || queue != 0)
		return;
	uint16_t head = 0;
	int processed = 0;
	while(vq_pop(dev, 0, &head)) {
		vq_desc_t d;
		vq_desc_get(dev, 0, head, &d);
		if((d.flags & VIRTQ_DESC_F_WRITE) != 0 && d.len > 0) {
			uint8_t* hp = vq_gpa_host(dev, d.addr, d.len);
			uint32_t off = 0;
			while(off < d.len) {
				uint32_t r = rng_next(s);
				uint32_t n = d.len - off;
				if(n > 4)
					n = 4;
				if(hp != NULL)
					memcpy(hp + off, &r, n);
				else
					mem_write_buf(dev->vm, d.addr + off,
							&r, n);
				off += n;
			}
		}
		vq_push_used(dev, 0, head, d.len);
		if(++processed >= 16)
			break;
	}
	if(processed > 0)
		vq_notify_used(dev);
}

static uint32_t rng_queue_max(void* priv, uint32_t queue) {
	(void)priv;
	(void)queue;
	return RNG_QUEUE_MAX;
}

static void rng_destroy(void* priv) {
	free(priv);
}

ewvm_virtio_dev_t* virtio_rng_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq) {
	if(vm == NULL)
		return NULL;
	struct virtio_rng_state* s =
		(struct virtio_rng_state*)calloc(1, sizeof(*s));
	if(s == NULL)
		return NULL;
	s->lcg = 0x1234567u;
	ewvm_virtio_dev_t* dev = virtio_mmio_add(vm, base, irq,
			VIRTIO_ID_RNG, 0, 1, s);
	if(dev == NULL) {
		free(s);
		return NULL;
	}
	dev->notify = rng_notify;
	dev->queue_max = rng_queue_max;
	dev->destroy = rng_destroy;
	s->dev = dev;
	return dev;
}
