/* virtio-blk: file/image backed block device (queue 0). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"

#define VIRTIO_BLK_F_SEG_MAX   2
#define VIRTIO_BLK_F_BLK_SIZE  6
#define VIRTIO_BLK_F_FLUSH     9

#define VIRTIO_BLK_T_IN        0
#define VIRTIO_BLK_T_OUT       1
#define VIRTIO_BLK_T_FLUSH     4
#define VIRTIO_BLK_T_GET_ID    8

#define VIRTIO_BLK_S_OK        0
#define VIRTIO_BLK_S_IOERR     1
#define VIRTIO_BLK_S_UNSUPP    2

#define BLK_QUEUE_MAX 128

uint64_t ewvm_dbg_blk_req; /* TEMP diag */

struct virtio_blk_state {
	ewvm_virtio_dev_t* dev;
	ewvm_disk_t* disk;
	uint8_t id[20];
};

/* Little-endian config space: capacity(0..7), size_max(8..11), seg_max(12..15),
 * geometry(16..19), blk_size(20..23), ... */
static uint32_t blk_config_read(void* priv, uint64_t off, unsigned size) {
	struct virtio_blk_state* s = (struct virtio_blk_state*)priv;
	uint64_t capacity = disk_size(s->disk) / 512;
	uint8_t cfg[32];
	memset(cfg, 0, sizeof(cfg));
	for(int i = 0; i < 8; i++)
		cfg[i] = (uint8_t)(capacity >> (8 * i));
	uint32_t size_max = 0x400000;
	uint32_t seg_max = BLK_QUEUE_MAX - 2;
	uint32_t blk_size = 512;
	for(int i = 0; i < 4; i++) {
		cfg[8 + i] = (uint8_t)(size_max >> (8 * i));
		cfg[12 + i] = (uint8_t)(seg_max >> (8 * i));
		cfg[20 + i] = (uint8_t)(blk_size >> (8 * i));
	}
	uint32_t v = 0;
	if(off < sizeof(cfg)) {
		for(unsigned i = 0; i < size && off + i < sizeof(cfg); i++)
			v |= (uint32_t)cfg[off + i] << (8 * i);
	}
	return v;
}

static uint32_t blk_queue_max(void* priv, uint32_t queue) {
	(void)priv;
	(void)queue;
	return BLK_QUEUE_MAX;
}

static void blk_req(ewvm_virtio_dev_t* dev, struct virtio_blk_state* s,
		uint16_t head) {
	ewvm_dbg_blk_req++; /* TEMP diag */
	vq_desc_t chain[BLK_QUEUE_MAX];
	int n = 0;
	if(vq_chain(dev, 0, head, chain, BLK_QUEUE_MAX, &n) != 0 || n < 2) {
		uint8_t st = VIRTIO_BLK_S_IOERR;
		if(n >= 1) {
			uint8_t* hp = vq_gpa_host(dev, chain[n - 1].addr, 1);
			if(hp != NULL)
				*hp = st;
			else
				mem_write_buf(dev->vm, chain[n - 1].addr, &st, 1);
		}
		vq_push_used(dev, 0, head, 0);
		return;
	}

	uint8_t hdr[16];
	uint8_t* hh = vq_gpa_host(dev, chain[0].addr, chain[0].len);
	if(hh != NULL && chain[0].len >= 16)
		memcpy(hdr, hh, 16);
	else
		mem_read_buf(dev->vm, chain[0].addr, hdr, 16);
	uint32_t type = 0, reserved = 0;
	uint64_t sector = 0;
	memcpy(&type, hdr, 4);
	memcpy(&reserved, hdr + 4, 4);
	memcpy(&sector, hdr + 8, 8);
	(void)reserved;

	uint8_t status = VIRTIO_BLK_S_OK;
	uint32_t written = 0; /* device-written data bytes (excl. status) */
	uint64_t off = sector * 512ULL;
	uint64_t dsize = disk_size(s->disk);

	if(type == VIRTIO_BLK_T_IN || type == VIRTIO_BLK_T_OUT) {
		for(int i = 1; i < n - 1; i++) {
			uint32_t len = chain[i].len;
			if(len == 0)
				continue;
			if(off >= dsize || off + len > dsize) {
				status = VIRTIO_BLK_S_IOERR;
				break;
			}
			uint8_t* hp = vq_gpa_host(dev, chain[i].addr, len);
			if(type == VIRTIO_BLK_T_IN) {
				if(hp != NULL) {
					if(disk_pread(s->disk, off, hp, len) != 0)
						status = VIRTIO_BLK_S_IOERR;
					else {
						written += len;
					}
				} else {
					uint32_t chunk = len > 65536 ? 65536 : len;
					uint8_t* tmp = (uint8_t*)malloc(chunk);
					if(tmp == NULL) {
						status = VIRTIO_BLK_S_IOERR;
						break;
					}
					uint32_t done = 0;
					while(done < len) {
						uint32_t c = len - done;
						if(c > chunk)
							c = chunk;
						if(disk_pread(s->disk, off + done,
									tmp, c) != 0) {
							status = VIRTIO_BLK_S_IOERR;
							break;
						}
						mem_write_buf(dev->vm,
							chain[i].addr + done,
							tmp, c);
						done += c;
					}
					written += done;
					free(tmp);
				}
			} else {
				if(disk_is_read_only(s->disk)) {
					status = VIRTIO_BLK_S_IOERR;
					break;
				}
				if(hp != NULL) {
					if(disk_pwrite(s->disk, off, hp, len) != 0)
						status = VIRTIO_BLK_S_IOERR;
				} else {
					uint32_t chunk = len > 65536 ? 65536 : len;
					uint8_t* tmp = (uint8_t*)malloc(chunk);
					if(tmp == NULL) {
						status = VIRTIO_BLK_S_IOERR;
						break;
					}
					uint32_t done = 0;
					while(done < len) {
						uint32_t c = len - done;
						if(c > chunk)
							c = chunk;
						mem_read_buf(dev->vm,
							chain[i].addr + done,
							tmp, c);
						if(disk_pwrite(s->disk, off + done,
									tmp, c) != 0) {
							status = VIRTIO_BLK_S_IOERR;
							break;
						}
						done += c;
					}
					free(tmp);
				}
			}
			off += len;
		}
	} else if(type == VIRTIO_BLK_T_FLUSH) {
		disk_flush(s->disk);
	} else if(type == VIRTIO_BLK_T_GET_ID) {
		/* last data descriptor receives 20 bytes */
		if(n >= 3 && chain[1].len >= 20) {
			uint8_t* hp = vq_gpa_host(dev, chain[1].addr, 20);
			if(hp != NULL)
				memcpy(hp, s->id, 20);
			else
				mem_write_buf(dev->vm, chain[1].addr, s->id, 20);
		}
	} else {
		status = VIRTIO_BLK_S_UNSUPP;
	}

	uint8_t* sp = vq_gpa_host(dev, chain[n - 1].addr, 1);
	if(sp != NULL)
		*sp = status;
	else
		mem_write_buf(dev->vm, chain[n - 1].addr, &status, 1);
	/* Used length = bytes the device wrote: data + status for reads,
	 * status only otherwise. Reporting just 1 makes the driver see a
	 * short transfer and drop multi-page (readahead) bios. */
	uint32_t used_len = written + (chain[n - 1].len > 0 ? 1u : 0u);
	vq_push_used(dev, 0, head, used_len);
}

static void blk_notify(void* priv, uint32_t queue) {
	struct virtio_blk_state* s = (struct virtio_blk_state*)priv;
	if(queue != 0 || s->dev == NULL)
		return;
	uint16_t head = 0;
	int processed = 0;
	while(vq_pop(s->dev, 0, &head)) {
		blk_req(s->dev, s, head);
		processed++;
	}
	if(processed > 0)
		vq_notify_used(s->dev);
}

static void blk_destroy(void* priv) {
	free(priv);
}

ewvm_virtio_dev_t* virtio_blk_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, void* disk) {
	if(vm == NULL || disk == NULL)
		return NULL;
	struct virtio_blk_state* s =
		(struct virtio_blk_state*)calloc(1, sizeof(*s));
	if(s == NULL)
		return NULL;
	s->disk = (ewvm_disk_t*)disk;
	snprintf((char*)s->id, sizeof(s->id), "EWVM-DISK");
	uint64_t features = (1ULL << VIRTIO_BLK_F_SEG_MAX) |
		(1ULL << VIRTIO_BLK_F_BLK_SIZE) |
		(1ULL << VIRTIO_BLK_F_FLUSH);
	ewvm_virtio_dev_t* dev = virtio_mmio_add(vm, base, irq,
			VIRTIO_ID_BLK, features, 1, s);
	if(dev == NULL) {
		free(s);
		return NULL;
	}
	dev->read_config = blk_config_read;
	dev->notify = blk_notify;
	dev->queue_max = blk_queue_max;
	dev->destroy = blk_destroy;
	s->dev = dev;
	return dev;
}
