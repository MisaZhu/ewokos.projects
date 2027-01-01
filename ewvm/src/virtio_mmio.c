/* virtio-mmio modern (version 2) transport. */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

#define VREG_MAGIC          0x000
#define VREG_VERSION        0x004
#define VREG_DEVICE_ID      0x008
#define VREG_VENDOR_ID      0x00c
#define VREG_DEVICE_FEAT    0x010
#define VREG_DEVICE_FEAT_SEL 0x014
#define VREG_DRIVER_FEAT    0x020
#define VREG_DRIVER_FEAT_SEL 0x024
#define VREG_QUEUE_SEL      0x030
#define VREG_QUEUE_NUM_MAX  0x034
#define VREG_QUEUE_NUM      0x038
#define VREG_QUEUE_READY    0x044
#define VREG_QUEUE_NOTIFY   0x050
#define VREG_INT_STATUS     0x060
#define VREG_INT_ACK        0x064
#define VREG_STATUS         0x070
#define VREG_QUEUE_DESC_LO  0x080
#define VREG_QUEUE_DESC_HI  0x084
#define VREG_QUEUE_AVAIL_LO 0x090
#define VREG_QUEUE_AVAIL_HI 0x094
#define VREG_QUEUE_USED_LO  0x0a0
#define VREG_QUEUE_USED_HI  0x0a4
#define VREG_SHM_SEL        0x0ac
#define VREG_SHM_LEN_LOW    0x0b0
#define VREG_SHM_LEN_HIGH   0x0b4
#define VREG_SHM_BASE_LOW   0x0b8
#define VREG_SHM_BASE_HIGH  0x0bc
#define VREG_CONFIG_GEN     0x0fc
#define VREG_CONFIG         0x100

#define VIRTIO_MAGIC        0x74726976u
#define VIRTIO_VERSION      2u
#define VIRTIO_VENDOR       0x554d4551u /* "QEMU" */

#define VSTATUS_FEATURES_OK 8u
#define VSTATUS_DRIVER_OK   4u

static uint32_t virtio_mmio_read(void* ctx, uint64_t off, unsigned size) {
	ewvm_virtio_dev_t* d = (ewvm_virtio_dev_t*)ctx;
	(void)size;
	switch(off) {
		case VREG_MAGIC: return VIRTIO_MAGIC;
		case VREG_VERSION: return VIRTIO_VERSION;
		case VREG_DEVICE_ID: return d->device_id;
		case VREG_VENDOR_ID: return VIRTIO_VENDOR;
		case VREG_DEVICE_FEAT:
			if(d->features_sel == 0)
				return (uint32_t)d->features;
			if(d->features_sel == 1)
				return (uint32_t)(d->features >> 32);
			return 0;
		case VREG_QUEUE_NUM_MAX:
			if(d->queue_sel < d->num_queues) {
				if(d->queue_max != NULL)
					return d->queue_max(d->priv, d->queue_sel);
				return 256;
			}
			return 0;
		case VREG_QUEUE_READY:
			if(d->queue_sel < d->num_queues)
				return d->queues[d->queue_sel].ready;
			return 0;
		case VREG_INT_STATUS: return d->interrupt_status;
		case VREG_STATUS: return d->status;
		case VREG_SHM_SEL: return 0;
		/* No shared memory regions: report length -1 so the
		   virtio-mmio transport's get_shm_region returns false
		   (otherwise recent virtio-gpu drivers treat [0,0) as a
		   host-visible window, fail to reserve it and abort probe). */
		case VREG_SHM_LEN_LOW:
		case VREG_SHM_LEN_HIGH:
			return 0xffffffffu;
		case VREG_SHM_BASE_LOW:
		case VREG_SHM_BASE_HIGH:
			return 0;
		case VREG_CONFIG_GEN: return d->config_generation;
	}
	if(off >= VREG_CONFIG) {
		if(d->read_config != NULL)
			return d->read_config(d->priv, off - VREG_CONFIG, size);
		return 0;
	}
	return 0;
}

static void set_addr_half(uint64_t* addr, uint64_t val, int hi) {
	if(hi)
		*addr = (*addr & 0xffffffffULL) | ((uint64_t)(uint32_t)val << 32);
	else
		*addr = (*addr & ~0xffffffffULL) | (uint32_t)val;
}

static void virtio_mmio_reset(ewvm_virtio_dev_t* d) {
	for(uint32_t i = 0; i < 4; i++)
		memset(&d->queues[i], 0, sizeof(d->queues[i]));
	d->driver_features = 0;
	d->features_sel = 0;
	d->driver_features_sel = 0;
	d->queue_sel = 0;
	d->interrupt_status = 0;
	d->status = 0;
	if(d->reset != NULL)
		d->reset(d->priv);
}

static void virtio_mmio_write(void* ctx, uint64_t off, uint64_t val,
		unsigned size) {
	ewvm_virtio_dev_t* d = (ewvm_virtio_dev_t*)ctx;
	uint32_t v = (uint32_t)val;
	switch(off) {
		case VREG_DEVICE_FEAT_SEL: d->features_sel = v; return;
		case VREG_DRIVER_FEAT_SEL: d->driver_features_sel = v; return;
		case VREG_DRIVER_FEAT: {
			if(d->driver_features_sel == 0)
				d->driver_features = (d->driver_features &
					~0xffffffffULL) | (uint32_t)v;
			else if(d->driver_features_sel == 1)
				d->driver_features = (d->driver_features &
					0xffffffffULL) | ((uint64_t)(uint32_t)v << 32);
			return;
		}
		case VREG_QUEUE_SEL: d->queue_sel = v; return;
		case VREG_SHM_SEL: return;
		case VREG_QUEUE_NUM:
			if(d->queue_sel < d->num_queues) {
				ewvm_vq_t* q = &d->queues[d->queue_sel];
				uint32_t max = d->queue_max != NULL ?
					d->queue_max(d->priv, d->queue_sel) : 256;
				if(v > max)
					v = max;
				q->num = v;
			}
			return;
		case VREG_QUEUE_READY:
			if(d->queue_sel < d->num_queues) {
				ewvm_vq_t* q = &d->queues[d->queue_sel];
				q->ready = (uint16_t)(v & 1u);
				if(!q->ready)
					q->last_avail = 0;
			}
			return;
		case VREG_QUEUE_NOTIFY:
			if(v < d->num_queues && d->notify != NULL)
				d->notify(d->priv, v);
			return;
		case VREG_INT_ACK:
			d->interrupt_status &= ~v;
			if(d->interrupt_status == 0)
				vm_lower_irq(d->vm, d->irq);
			return;
		case VREG_STATUS:
			if(v == 0) {
				virtio_mmio_reset(d);
				return;
			}
			if((v & VSTATUS_FEATURES_OK) != 0 &&
					(d->driver_features & ~d->features) != 0) {
				v &= ~VSTATUS_FEATURES_OK;
				d->interrupt_status |= 2;
				vm_raise_irq(d->vm, d->irq);
			}
			d->status = v;
			if(d->set_status != NULL)
				d->set_status(d->priv, v);
			return;
	}
	if(d->queue_sel < d->num_queues) {
		ewvm_vq_t* q = &d->queues[d->queue_sel];
		switch(off) {
			case VREG_QUEUE_DESC_LO:
				set_addr_half(&q->desc_addr, val, 0);
				return;
			case VREG_QUEUE_DESC_HI:
				set_addr_half(&q->desc_addr, val, 1);
				return;
			case VREG_QUEUE_AVAIL_LO:
				set_addr_half(&q->avail_addr, val, 0);
				return;
			case VREG_QUEUE_AVAIL_HI:
				set_addr_half(&q->avail_addr, val, 1);
				return;
			case VREG_QUEUE_USED_LO:
				set_addr_half(&q->used_addr, val, 0);
				return;
			case VREG_QUEUE_USED_HI:
				set_addr_half(&q->used_addr, val, 1);
				return;
		}
	}
	if(off >= VREG_CONFIG) {
		if(d->write_config != NULL)
			d->write_config(d->priv, off - VREG_CONFIG, val, size);
	}
}

static const ewvm_mmio_ops_t virtio_mmio_ops = {
	virtio_mmio_read, virtio_mmio_write
};

ewvm_virtio_dev_t* virtio_mmio_add(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, uint32_t device_id, uint64_t features,
		uint32_t num_queues, void* priv) {
	if(vm == NULL || vm->nvirtio >= EWVM_VIRTIO_MAX)
		return NULL;
	ewvm_virtio_dev_t* d = (ewvm_virtio_dev_t*)calloc(1, sizeof(*d));
	if(d == NULL)
		return NULL;
	d->vm = vm;
	d->base = base;
	d->irq = irq;
	d->device_id = device_id;
	d->features = features | (1ULL << VIRTIO_F_VERSION_1);
	d->num_queues = num_queues > 4 ? 4 : num_queues;
	d->priv = priv;
	if(mem_add_mmio(vm, "virtio", base, EWVM_VIRTIO_STRIDE, &virtio_mmio_ops, d) != 0) {
		free(d);
		return NULL;
	}
	vm->virtio_devs[vm->nvirtio++] = d;
	return d;
}

void virtio_mmio_destroy_all(ewvm_vm_t* vm) {
	for(int i = vm->nvirtio - 1; i >= 0; i--) {
		ewvm_virtio_dev_t* d = vm->virtio_devs[i];
		if(d == NULL)
			continue;
		if(d->destroy != NULL)
			d->destroy(d->priv);
		free(d);
		vm->virtio_devs[i] = NULL;
	}
	vm->nvirtio = 0;
}

/* ---- virtqueue ----------------------------------------------------- */

int vq_pop(ewvm_virtio_dev_t* dev, uint32_t q, uint16_t* head) {
	if(dev == NULL || q >= dev->num_queues)
		return 0;
	ewvm_vq_t* vq = &dev->queues[q];
	if(!vq->ready || vq->num == 0)
		return 0;
	uint16_t avail_idx = 0;
	mem_read_buf(dev->vm, vq->avail_addr + 2, &avail_idx, 2);
	if(avail_idx == vq->last_avail)
		return 0;
	uint16_t idx = (uint16_t)(vq->last_avail % vq->num);
	uint16_t desc = 0;
	mem_read_buf(dev->vm, vq->avail_addr + 4 + (uint64_t)idx * 2,
			&desc, 2);
	vq->last_avail++;
	*head = desc;
	return 1;
}

void vq_push_used(ewvm_virtio_dev_t* dev, uint32_t q, uint16_t head,
		uint32_t len) {
	if(dev == NULL || q >= dev->num_queues)
		return;
	ewvm_vq_t* vq = &dev->queues[q];
	if(!vq->ready || vq->num == 0)
		return;
	uint16_t used_idx = 0;
	mem_read_buf(dev->vm, vq->used_addr + 2, &used_idx, 2);
	uint16_t slot = (uint16_t)(used_idx % vq->num);
	uint8_t entry[8];
	memcpy(entry, &head, 2);
	memcpy(entry + 2, &len, 2);
	/* struct vring_used_elem { u32 id; u32 len; } */
	uint32_t id = head;
	uint32_t ulen = len;
	memcpy(entry, &id, 4);
	memcpy(entry + 4, &ulen, 4);
	mem_write_buf(dev->vm, vq->used_addr + 4 + (uint64_t)slot * 8,
			entry, 8);
	used_idx++;
	mem_write_buf(dev->vm, vq->used_addr + 2, &used_idx, 2);
}

void vq_notify_used(ewvm_virtio_dev_t* dev) {
	if(dev == NULL)
		return;
	if((dev->status & VSTATUS_DRIVER_OK) == 0)
		return;
	dev->interrupt_status |= 1;
	vm_raise_irq(dev->vm, dev->irq);
}

void virtio_config_changed(ewvm_virtio_dev_t* dev) {
	if(dev == NULL)
		return;
	dev->config_generation++;
	if((dev->status & VSTATUS_DRIVER_OK) == 0)
		return;
	dev->interrupt_status |= 2;
	vm_raise_irq(dev->vm, dev->irq);
}

uint8_t* vq_gpa_host(ewvm_virtio_dev_t* dev, uint64_t gpa, uint32_t len) {
	if(dev == NULL)
		return NULL;
	ewvm_vm_t* vm = dev->vm;
	if(vm->ram == NULL || gpa < vm->ram_base)
		return NULL;
	uint64_t off = gpa - vm->ram_base;
	if(off > vm->ram_size || (uint64_t)len > vm->ram_size - off)
		return NULL;
	return vm->ram + off;
}

void vq_desc_get(ewvm_virtio_dev_t* dev, uint32_t q, uint16_t idx,
		vq_desc_t* out) {
	ewvm_vq_t* vq = &dev->queues[q];
	mem_read_buf(dev->vm, vq->desc_addr + (uint64_t)idx * sizeof(vq_desc_t),
			out, sizeof(*out));
}

int vq_chain(ewvm_virtio_dev_t* dev, uint32_t q, uint16_t head,
		vq_desc_t* out, int max, int* count) {
	ewvm_vq_t* vq = &dev->queues[q];
	int n = 0;
	uint16_t idx = head;
	uint32_t guard = 0;
	do {
		if(n >= max || guard++ > 1024)
			return -1;
		vq_desc_t* d = &out[n];
		vq_desc_get(dev, q, idx, d);
		n++;
		if((d->flags & VIRTQ_DESC_F_NEXT) != 0) {
			idx = d->next;
			if(idx >= vq->num)
				return -1;
			continue;
		}
		break;
	} while(1);
	*count = n;
	return 0;
}
