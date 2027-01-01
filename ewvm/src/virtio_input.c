/* virtio-input keyboard + mouse (relative motion). */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

#define GPU_LIKE_UNUSED 0

#define IN_CFG_ID_NAME      0x01
#define IN_CFG_ID_SERIAL    0x02
#define IN_CFG_ID_DEVIDS    0x03
#define IN_CFG_PROP_BITS    0x10
#define IN_CFG_EV_BITS      0x11
#define IN_CFG_ABS_INFO     0x12

#define EV_SYN 0
#define EV_KEY 1
#define EV_REL 2

#define REL_X 0
#define REL_Y 1
#define REL_WHEEL 8

#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111
#define BTN_MIDDLE 0x112

#define IN_QUEUE_MAX 64
#define IN_PENDING_MAX 64

typedef struct {
	uint16_t type;
	uint16_t code;
	uint32_t value;
} in_event_t;

struct virtio_input_state {
	ewvm_virtio_dev_t* dev;
	int is_mouse;
	uint8_t select;
	uint8_t subsel;
	uint8_t size;
	uint8_t cfg[128];
	in_event_t pending[IN_PENDING_MAX];
	uint32_t pend_head, pend_tail, pend_count;
};

static void in_build_config(struct virtio_input_state* s) {
	memset(s->cfg, 0, sizeof(s->cfg));
	s->size = 0;
	const char* name = s->is_mouse ? "ewvm-mouse" : "ewvm-keyboard";
	const char* serial = s->is_mouse ? "EWVM-MOUSE" : "EWVM-KBD";
	if(s->select == IN_CFG_ID_NAME) {
		size_t len = strlen(name) + 1;
		if(len > sizeof(s->cfg))
			len = sizeof(s->cfg);
		memcpy(s->cfg, name, len);
		s->size = (uint8_t)len;
	} else if(s->select == IN_CFG_ID_SERIAL) {
		size_t len = strlen(serial) + 1;
		if(len > sizeof(s->cfg))
			len = sizeof(s->cfg);
		memcpy(s->cfg, serial, len);
		s->size = (uint8_t)len;
	} else if(s->select == IN_CFG_ID_DEVIDS) {
		/* virtio_input_devids: bustype, vendor, product, version */
		s->cfg[0] = 0x03; s->cfg[1] = 0x00; /* BUS_USB */
		s->cfg[2] = 0x44; s->cfg[3] = 0x0e; /* vendor 0x0e44 */
		s->cfg[4] = 0x01; s->cfg[5] = 0x00;
		s->cfg[6] = 0x01; s->cfg[7] = 0x00;
		s->size = 8;
	} else if(s->select == IN_CFG_PROP_BITS) {
		s->cfg[0] = 0;
		s->size = 1;
	} else if(s->select == IN_CFG_EV_BITS) {
		if(s->subsel == EV_KEY) {
			if(s->is_mouse) {
				uint32_t codes[] = { BTN_LEFT, BTN_RIGHT,
					BTN_MIDDLE };
				for(unsigned i = 0; i < 3; i++)
					s->cfg[codes[i] >> 3] |=
						(uint8_t)(1u << (codes[i] & 7));
				s->size = 0x14; /* through BTN_MIDDLE */
			} else {
				memset(s->cfg, 0xff, 96);
				s->size = 96;
			}
		} else if(s->subsel == EV_REL && s->is_mouse) {
			s->cfg[0] = (1u << REL_X) | (1u << REL_Y);
			s->cfg[1] = (uint8_t)(1u << REL_WHEEL);
			s->size = 2;
		} else {
			s->size = 0;
		}
	} else if(s->select == IN_CFG_ABS_INFO) {
		s->size = 0; /* relative pointer only */
	}
}

static uint32_t in_read_config(void* priv, uint64_t off, unsigned size) {
	struct virtio_input_state* s = (struct virtio_input_state*)priv;
	/* struct virtio_input_config: select, subsel, size, reserved[5], then
	   the union (string / bitmap / absinfo / devids) at offset 8. */
	uint8_t hdr[8];
	memset(hdr, 0, sizeof(hdr));
	hdr[0] = s->select;
	hdr[1] = s->subsel;
	hdr[2] = s->size;
	uint32_t v = 0;
	for(unsigned i = 0; i < size; i++) {
		uint64_t o = off + i;
		uint8_t b = 0;
		if(o < 8)
			b = hdr[o];
		else if(o - 8 < sizeof(s->cfg))
			b = s->cfg[o - 8];
		v |= (uint32_t)b << (8 * i);
	}
	return v;
}

static void in_write_config(void* priv, uint64_t off, uint64_t val,
		unsigned size) {
	struct virtio_input_state* s = (struct virtio_input_state*)priv;
	(void)size;
	if(off == 0) {
		s->select = (uint8_t)val;
		in_build_config(s);
	} else if(off == 1) {
		s->subsel = (uint8_t)val;
		in_build_config(s);
	}
}

static void in_queue_event(struct virtio_input_state* s, uint16_t type,
		uint16_t code, uint32_t value) {
	if(s->pend_count >= IN_PENDING_MAX) {
		/* drop oldest */
		s->pend_head = (s->pend_head + 1) % IN_PENDING_MAX;
		s->pend_count--;
	}
	in_event_t* e = &s->pending[s->pend_tail];
	e->type = type;
	e->code = code;
	e->value = value;
	s->pend_tail = (s->pend_tail + 1) % IN_PENDING_MAX;
	s->pend_count++;
}

static void in_flush(struct virtio_input_state* s) {
	ewvm_virtio_dev_t* dev = s->dev;
	if(dev == NULL)
		return;
	int delivered = 0;
	while(s->pend_count > 0) {
		ewvm_vq_t* vq = &dev->queues[0];
		if(!vq->ready || vq->num == 0)
			break;
		uint16_t avail_idx = 0;
		mem_read_buf(dev->vm, vq->avail_addr + 2, &avail_idx, 2);
		if(avail_idx == vq->last_avail)
			break;
		uint16_t head = 0;
		if(!vq_pop(dev, 0, &head))
			break;
		vq_desc_t d;
		vq_desc_get(dev, 0, head, &d);
		in_event_t* e = &s->pending[s->pend_head];
		if(d.len >= 8) {
			uint8_t buf[8];
			memcpy(buf, &e->type, 2);
			memcpy(buf + 2, &e->code, 2);
			memcpy(buf + 4, &e->value, 4);
			uint8_t* hp = vq_gpa_host(dev, d.addr, 8);
			if(hp != NULL)
				memcpy(hp, buf, 8);
			else
				mem_write_buf(dev->vm, d.addr, buf, 8);
			vq_push_used(dev, 0, head, 8);
		} else {
			vq_push_used(dev, 0, head, 0);
		}
		s->pend_head = (s->pend_head + 1) % IN_PENDING_MAX;
		s->pend_count--;
		delivered = 1;
	}
	if(delivered)
		vq_notify_used(dev);
}

static void in_notify(void* priv, uint32_t queue) {
	struct virtio_input_state* s = (struct virtio_input_state*)priv;
	(void)queue;
	in_flush(s);
}

static uint32_t in_queue_max(void* priv, uint32_t queue) {
	(void)priv;
	(void)queue;
	return IN_QUEUE_MAX;
}

static void in_destroy(void* priv) {
	free(priv);
}

ewvm_virtio_dev_t* virtio_input_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, int is_mouse) {
	if(vm == NULL)
		return NULL;
	struct virtio_input_state* s =
		(struct virtio_input_state*)calloc(1, sizeof(*s));
	if(s == NULL)
		return NULL;
	s->is_mouse = is_mouse != 0;
	s->select = 0;
	s->subsel = 0;
	in_build_config(s);
	/* eventq (0) + statusq (1): the Linux driver asks for two queues */
	ewvm_virtio_dev_t* dev = virtio_mmio_add(vm, base, irq,
			VIRTIO_ID_INPUT, 0, 2, s);
	if(dev == NULL) {
		free(s);
		return NULL;
	}
	dev->read_config = in_read_config;
	dev->write_config = in_write_config;
	dev->notify = in_notify;
	dev->queue_max = in_queue_max;
	dev->destroy = in_destroy;
	s->dev = dev;
	return dev;
}

void virtio_input_push_key(ewvm_virtio_dev_t* dev, uint32_t key, int pressed) {
	if(dev == NULL || dev->priv == NULL)
		return;
	struct virtio_input_state* s = (struct virtio_input_state*)dev->priv;
	in_queue_event(s, EV_KEY, (uint16_t)key, pressed ? 1 : 0);
	in_queue_event(s, EV_SYN, 0, 0);
	in_flush(s);
}

void virtio_input_push_rel(ewvm_virtio_dev_t* dev, int32_t dx, int32_t dy) {
	if(dev == NULL || dev->priv == NULL)
		return;
	struct virtio_input_state* s = (struct virtio_input_state*)dev->priv;
	if(dx != 0)
		in_queue_event(s, EV_REL, REL_X, (uint32_t)dx);
	if(dy != 0)
		in_queue_event(s, EV_REL, REL_Y, (uint32_t)dy);
	in_queue_event(s, EV_SYN, 0, 0);
	in_flush(s);
}

void virtio_input_push_abs(ewvm_virtio_dev_t* dev, int32_t x, int32_t y) {
	/* The mouse is advertised as a relative pointer only (no EV_ABS). */
	(void)dev;
	(void)x;
	(void)y;
}

void virtio_input_push_wheel(ewvm_virtio_dev_t* dev, int32_t dz) {
	if(dev == NULL || dev->priv == NULL)
		return;
	struct virtio_input_state* s = (struct virtio_input_state*)dev->priv;
	if(dz != 0)
		in_queue_event(s, EV_REL, REL_WHEEL, (uint32_t)dz);
	in_queue_event(s, EV_SYN, 0, 0);
	in_flush(s);
}

void virtio_input_push_btn(ewvm_virtio_dev_t* dev, uint32_t btn, int pressed) {
	if(dev == NULL || dev->priv == NULL)
		return;
	struct virtio_input_state* s = (struct virtio_input_state*)dev->priv;
	in_queue_event(s, EV_KEY, (uint16_t)btn, pressed ? 1 : 0);
	in_queue_event(s, EV_SYN, 0, 0);
	in_flush(s);
}
