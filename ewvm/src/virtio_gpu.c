/* virtio-gpu 2D model backed by host display_present(). */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

#define GPU_CMD_GET_DISPLAY_INFO       0x0100
#define GPU_CMD_RESOURCE_CREATE_2D     0x0101
#define GPU_CMD_RESOURCE_UNREF         0x0102
#define GPU_CMD_SET_SCANOUT            0x0103
#define GPU_CMD_RESOURCE_FLUSH         0x0104
#define GPU_CMD_TRANSFER_TO_HOST_2D    0x0105
#define GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define GPU_CMD_RESOURCE_DETACH_BACKING 0x0107
#define GPU_CMD_GET_CAPSET_INFO        0x0108
#define GPU_CMD_GET_CAPSET             0x0109
#define GPU_CMD_GET_EDID               0x010a
#define GPU_CMD_CURSOR_POS             0x0300
#define GPU_CMD_CURSOR_UPDATE          0x0301

#define GPU_RESP_OK_NODATA             0x1100
#define GPU_RESP_OK_DISPLAY_INFO       0x1101
#define GPU_RESP_ERR_UNSPEC            0x1200

#define GPU_QUEUE_MAX 128
#define GPU_MAX_RES 8
#define GPU_MAX_REQ (1024u * 1024u)

typedef struct {
	uint64_t addr;
	uint32_t len;
} gpu_backing_t;

typedef struct {
	uint32_t id;
	uint32_t format;
	uint32_t width;
	uint32_t height;
	int      backing_count;
	int      backing_cap;
	gpu_backing_t* backing;
} gpu_res_t;

struct virtio_gpu_state {
	ewvm_virtio_dev_t* dev;
	uint32_t width;
	uint32_t height;
	uint32_t events_read;
	gpu_res_t res[GPU_MAX_RES];
	uint32_t scanout_res;
	int      scanout_enabled;
	uint8_t* scratch;
	uint32_t scratch_size;
	uint8_t* reqbuf;
	uint8_t* respbuf;
};

static gpu_res_t* res_find(struct virtio_gpu_state* s, uint32_t id) {
	if(id == 0)
		return NULL;
	for(int i = 0; i < GPU_MAX_RES; i++)
		if(s->res[i].id == id)
			return &s->res[i];
	return NULL;
}

static gpu_res_t* res_alloc(struct virtio_gpu_state* s) {
	for(int i = 0; i < GPU_MAX_RES; i++)
		if(s->res[i].id == 0) {
			memset(&s->res[i], 0, sizeof(s->res[i]));
			return &s->res[i];
		}
	return NULL;
}

static void gpu_free_res(gpu_res_t* r) {
	free(r->backing);
	memset(r, 0, sizeof(*r));
}

static uint32_t rd_le32(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr_le32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* Copy resource pixels into a contiguous buffer (may return a direct
 * pointer into guest RAM when the backing is contiguous). */
static const uint8_t* res_pixels(struct virtio_gpu_state* s, gpu_res_t* r,
		uint32_t* out_len) {
	uint32_t need = r->width * r->height * 4;
	*out_len = need;
	if(r->backing_count == 0)
		return NULL;
	/* try direct host pointer for single backing */
	if(r->backing_count == 1 && r->backing[0].len >= need) {
		ewvm_vm_t* vm = s->dev->vm;
		uint64_t gpa = r->backing[0].addr;
		if(vm->ram != NULL && gpa >= vm->ram_base) {
			uint64_t off = gpa - vm->ram_base;
			if(off + need <= vm->ram_size)
				return vm->ram + off;
		}
	}
	if(need > s->scratch_size) {
		uint8_t* np = (uint8_t*)realloc(s->scratch, need);
		if(np == NULL)
			return NULL;
		s->scratch = np;
		s->scratch_size = need;
	}
	uint32_t done = 0;
	for(int i = 0; i < r->backing_count && done < need; i++) {
		uint32_t take = r->backing[i].len;
		if(take > need - done)
			take = need - done;
		mem_read_buf(s->dev->vm, r->backing[i].addr, s->scratch + done,
				take);
		done += take;
	}
	return done >= need ? s->scratch : NULL;
}

static void gpu_present(struct virtio_gpu_state* s, gpu_res_t* r) {
	ewvm_vm_t* vm = s->dev->vm;
	if(vm->host.display_present == NULL)
		return;
	if(r->width == 0 || r->height == 0)
		return;
	if((uint64_t)r->width * r->height > 4096u * 2160u)
		return;
	uint32_t len = 0;
	const uint8_t* px = res_pixels(s, r, &len);
	if(px == NULL)
		return;
	vm->host.display_present(vm->host.priv, px, r->width, r->height);
}

static uint32_t gpu_ctrl(struct virtio_gpu_state* s, const uint8_t* req,
		uint32_t req_len, uint8_t* resp, uint32_t resp_cap) {
	if(req_len < 24 || resp_cap < 24)
		return 0;
	uint32_t cmd = rd_le32(req);
	uint64_t fence = 0;
	memcpy(&fence, req + 8, 8);
	uint32_t ctx = rd_le32(req + 16);

	memset(resp, 0, 24);
	uint32_t rtype = GPU_RESP_OK_NODATA;
	uint32_t rlen = 24;

	switch(cmd) {
		case GPU_CMD_GET_DISPLAY_INFO: {
			if(resp_cap < 24 + 24) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			rtype = GPU_RESP_OK_DISPLAY_INFO;
			rlen = 24 + 64 * 24;
			if(rlen > resp_cap)
				rlen = resp_cap;
			memset(resp + 24, 0, rlen - 24);
			/* Before the driver creates a scanout, report the emulator's
			   default mode as enabled; otherwise recent virtio-gpu KMS
			   drivers find no crtc/mode and never create fb0. */
			uint32_t w = s->width;
			uint32_t h = s->height;
			int enabled = 1;
			gpu_res_t* r = s->scanout_enabled ?
				res_find(s, s->scanout_res) : NULL;
			if(r != NULL) {
				w = r->width;
				h = r->height;
			}
			uint8_t* pm = resp + 24;
			wr_le32(pm + 0, 0);        /* x */
			wr_le32(pm + 4, 0);        /* y */
			wr_le32(pm + 8, w);        /* width */
			wr_le32(pm + 12, h);
			wr_le32(pm + 16, (uint32_t)enabled);
			wr_le32(pm + 20, 0);
			break;
		}
		case GPU_CMD_RESOURCE_CREATE_2D: {
			if(req_len < 40) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			uint32_t rid = rd_le32(req + 24);
			uint32_t fmt = rd_le32(req + 28);
			uint32_t w = rd_le32(req + 32);
			uint32_t h = rd_le32(req + 36);
			if(rid == 0 || w == 0 || h == 0 ||
					(uint64_t)w * h > 4096u * 2160u) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			gpu_res_t* r = res_find(s, rid);
			if(r != NULL)
				gpu_free_res(r);
			else
				r = res_alloc(s);
			if(r == NULL) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			r->id = rid;
			r->format = fmt;
			r->width = w;
			r->height = h;
			break;
		}
		case GPU_CMD_RESOURCE_UNREF: {
			if(req_len < 28) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			uint32_t rid = rd_le32(req + 24);
			gpu_res_t* r = res_find(s, rid);
			if(r != NULL)
				gpu_free_res(r);
			if(s->scanout_res == rid) {
				s->scanout_res = 0;
				s->scanout_enabled = 0;
			}
			break;
		}
		case GPU_CMD_SET_SCANOUT: {
			if(req_len < 48) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			/* struct virtio_gpu_set_scanout: rect(16) at 24,
			   scanout_id at 40, resource_id at 44 */
			uint32_t sid = rd_le32(req + 40);
			uint32_t rid = rd_le32(req + 44);
			if(sid == 0 && rid != 0 && res_find(s, rid) != NULL) {
				s->scanout_res = rid;
				s->scanout_enabled = 1;
			} else if(rid == 0 && sid == 0) {
				s->scanout_enabled = 0;
				s->scanout_res = 0;
			}
			break;
		}
		case GPU_CMD_RESOURCE_FLUSH: {
			if(req_len < 48) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			uint32_t rid = rd_le32(req + 40);
			if(s->scanout_enabled && rid == s->scanout_res) {
				gpu_res_t* r = res_find(s, rid);
				if(r != NULL)
					gpu_present(s, r);
			}
			break;
		}
		case GPU_CMD_TRANSFER_TO_HOST_2D:
			/* resources are backed directly by guest memory */
			break;
		case GPU_CMD_RESOURCE_ATTACH_BACKING: {
			if(req_len < 32) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			uint32_t rid = rd_le32(req + 24);
			uint32_t entries = rd_le32(req + 28);
			gpu_res_t* r = res_find(s, rid);
			if(r == NULL) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			r->backing_count = 0;
			uint32_t off = 32;
			for(uint32_t i = 0; i < entries; i++) {
				if(off + 16 > req_len)
					break;
				if(r->backing_count >= r->backing_cap) {
					int ncap = r->backing_cap == 0 ?
						128 : r->backing_cap * 2;
					if(ncap > 65536)
						break;
					gpu_backing_t* nb = (gpu_backing_t*)realloc(
						r->backing,
						(size_t)ncap * sizeof(*nb));
					if(nb == NULL)
						break;
					r->backing = nb;
					r->backing_cap = ncap;
				}
				uint64_t addr = 0;
				memcpy(&addr, req + off, 8);
				uint32_t len = rd_le32(req + off + 8);
				r->backing[r->backing_count].addr = addr;
				r->backing[r->backing_count].len = len;
				r->backing_count++;
				off += 16;
			}
			break;
		}
		case GPU_CMD_RESOURCE_DETACH_BACKING: {
			if(req_len < 28) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			uint32_t rid = rd_le32(req + 24);
			gpu_res_t* r = res_find(s, rid);
			if(r != NULL)
				r->backing_count = 0;
			break;
		}
		case GPU_CMD_GET_CAPSET_INFO:
			if(resp_cap < 24 + 12) {
				rtype = GPU_RESP_ERR_UNSPEC;
				break;
			}
			rlen = 24 + 12;
			memset(resp + 24, 0, 12);
			break;
		case GPU_CMD_GET_CAPSET:
		case GPU_CMD_GET_EDID:
			rtype = GPU_RESP_ERR_UNSPEC;
			break;
		default:
			rtype = GPU_RESP_ERR_UNSPEC;
			break;
	}

	wr_le32(resp, rtype);
	wr_le32(resp + 4, 0);
	memcpy(resp + 8, &fence, 8);
	wr_le32(resp + 16, ctx);
	wr_le32(resp + 20, 0);
	return rlen;
}

static void gpu_notify(void* priv, uint32_t queue) {
	struct virtio_gpu_state* s = (struct virtio_gpu_state*)priv;
	ewvm_virtio_dev_t* dev = s->dev;
	if(dev == NULL)
		return;
	if(queue == 1) {
		/* cursor queue: acknowledge and drop */
		uint16_t head = 0;
		int processed = 0;
		while(vq_pop(dev, 1, &head)) {
			vq_push_used(dev, 1, head, 0);
			if(++processed >= 16)
				break;
		}
		if(processed > 0)
			vq_notify_used(dev);
		return;
	}
	if(queue != 0)
		return;
	if(s->reqbuf == NULL)
		s->reqbuf = (uint8_t*)malloc(GPU_MAX_REQ);
	if(s->respbuf == NULL)
		s->respbuf = (uint8_t*)malloc(4096);
	uint16_t head = 0;
	int processed = 0;
	while(vq_pop(dev, 0, &head)) {
		vq_desc_t chain[64];
		int n = 0;
		if(vq_chain(dev, 0, head, chain, 64, &n) == 0 && n >= 1 &&
				s->reqbuf != NULL && s->respbuf != NULL) {
			uint8_t* req = s->reqbuf;
			uint32_t req_cap = GPU_MAX_REQ;
			uint32_t req_len = 0;
			int wi = -1;
			for(int i = 0; i < n; i++) {
				if((chain[i].flags & VIRTQ_DESC_F_WRITE) != 0) {
					if(wi < 0)
						wi = i;
					continue;
				}
				uint32_t len = chain[i].len;
				if(len > req_cap - req_len)
					len = req_cap - req_len;
				if(len > 0) {
					uint8_t* hp = vq_gpa_host(dev,
						chain[i].addr, len);
					if(hp != NULL)
						memcpy(req + req_len, hp, len);
					else
						mem_read_buf(dev->vm,
							chain[i].addr,
							req + req_len, len);
					req_len += len;
				}
			}
			uint32_t written = 0;
			if(wi >= 0) {
				uint32_t rcap = chain[wi].len;
				if(rcap > 4096)
					rcap = 4096;
				uint8_t* resp = s->respbuf;
				written = gpu_ctrl(s, req, req_len, resp, rcap);
				if(written > 0) {
					uint8_t* hp = vq_gpa_host(dev,
						chain[wi].addr, written);
					if(hp != NULL)
						memcpy(hp, resp, written);
					else
						mem_write_buf(dev->vm,
							chain[wi].addr,
							resp, written);
				}
			}
			vq_push_used(dev, 0, head, written);
		} else {
			vq_push_used(dev, 0, head, 0);
		}
		if(++processed >= 16)
			break;
	}
	if(processed > 0)
		vq_notify_used(dev);
}

static uint32_t gpu_read_config(void* priv, uint64_t off, unsigned size) {
	struct virtio_gpu_state* s = (struct virtio_gpu_state*)priv;
	uint8_t cfg[16];
	memset(cfg, 0, sizeof(cfg));
	wr_le32(cfg + 0, s->events_read);
	wr_le32(cfg + 4, 0);      /* events_clear (write-only) */
	wr_le32(cfg + 8, 1);      /* num_scanouts */
	wr_le32(cfg + 12, 0);     /* num_capsets */
	uint32_t v = 0;
	if(off < sizeof(cfg)) {
		for(unsigned i = 0; i < size && off + i < sizeof(cfg); i++)
			v |= (uint32_t)cfg[off + i] << (8 * i);
	}
	return v;
}

static void gpu_write_config(void* priv, uint64_t off, uint64_t val,
		unsigned size) {
	struct virtio_gpu_state* s = (struct virtio_gpu_state*)priv;
	(void)size;
	if(off == 4) {
		s->events_read &= ~(uint32_t)val;
	}
}

static uint32_t gpu_queue_max(void* priv, uint32_t queue) {
	(void)priv;
	(void)queue;
	return GPU_QUEUE_MAX;
}

static void gpu_destroy(void* priv) {
	struct virtio_gpu_state* s = (struct virtio_gpu_state*)priv;
	if(s == NULL)
		return;
	for(int i = 0; i < GPU_MAX_RES; i++)
		gpu_free_res(&s->res[i]);
	free(s->scratch);
	free(s->reqbuf);
	free(s->respbuf);
	free(s);
}

ewvm_virtio_dev_t* virtio_gpu_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, uint32_t width, uint32_t height) {
	if(vm == NULL)
		return NULL;
	struct virtio_gpu_state* s =
		(struct virtio_gpu_state*)calloc(1, sizeof(*s));
	if(s == NULL)
		return NULL;
	s->width = width != 0 ? width : 640;
	s->height = height != 0 ? height : 480;
	ewvm_virtio_dev_t* dev = virtio_mmio_add(vm, base, irq,
			VIRTIO_ID_GPU, 0, 2, s);
	if(dev == NULL) {
		free(s);
		return NULL;
	}
	dev->notify = gpu_notify;
	dev->read_config = gpu_read_config;
	dev->write_config = gpu_write_config;
	dev->queue_max = gpu_queue_max;
	dev->destroy = gpu_destroy;
	s->dev = dev;
	return dev;
}
