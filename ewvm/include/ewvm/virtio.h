/* virtio-mmio (modern, version 2) transport + device models. */
#ifndef EWVM_VIRTIO_H
#define EWVM_VIRTIO_H

#include <stdint.h>
#include <ewvm/ewvm.h>

#ifdef __cplusplus
extern "C" {
#endif

/* virtio device IDs */
#define VIRTIO_ID_NET        1
#define VIRTIO_ID_BLK        2
#define VIRTIO_ID_CONSOLE    3
#define VIRTIO_ID_RNG        4
#define VIRTIO_ID_GPU        16
#define VIRTIO_ID_INPUT      18

/* generic feature bits */
#define VIRTIO_F_VERSION_1   32

/* ---- virtqueue ---------------------------------------------------- */
#define VIRTQ_DESC_F_NEXT    1
#define VIRTQ_DESC_F_WRITE   2
#define VIRTQ_DESC_F_INDIRECT 4

typedef struct {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
} __attribute__((packed)) vq_desc_t;

typedef struct {
	uint32_t num;
	uint64_t desc_addr;     /* guest physical addresses */
	uint64_t avail_addr;
	uint64_t used_addr;
	uint16_t last_avail;
	uint16_t ready;
} ewvm_vq_t;

typedef struct ewvm_virtio_dev {
	ewvm_vm_t* vm;
	uint64_t   base;
	uint32_t   irq;
	uint32_t   device_id;
	uint64_t   features;       /* offered feature bits */
	uint64_t   driver_features;
	uint32_t   status;
	uint32_t   features_sel;
	uint32_t   driver_features_sel;
	uint32_t   queue_sel;
	uint32_t   interrupt_status;
	uint32_t   config_generation;
	uint32_t   num_queues;
	ewvm_vq_t  queues[4];

	/* device callbacks */
	uint32_t (*read_config)(void* priv, uint64_t off, unsigned size);
	void     (*write_config)(void* priv, uint64_t off, uint64_t val,
			unsigned size);
	void     (*notify)(void* priv, uint32_t queue);
	void     (*set_status)(void* priv, uint32_t status);
	void     (*reset)(void* priv);
	uint32_t (*queue_max)(void* priv, uint32_t queue);
	void     (*destroy)(void* priv);
	void*    priv;
} ewvm_virtio_dev_t;

/* Registers the transport at base and raises irq on completion. */
ewvm_virtio_dev_t* virtio_mmio_add(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, uint32_t device_id, uint64_t features,
		uint32_t num_queues, void* priv);

/* Queue helpers for device models. */
int      vq_pop(ewvm_virtio_dev_t* dev, uint32_t q, uint16_t* head);
void     vq_push_used(ewvm_virtio_dev_t* dev, uint32_t q, uint16_t head,
		uint32_t len);
void     vq_notify_used(ewvm_virtio_dev_t* dev);
void     virtio_config_changed(ewvm_virtio_dev_t* dev);
uint8_t* vq_gpa_host(ewvm_virtio_dev_t* dev, uint64_t gpa, uint32_t len);
void     vq_desc_get(ewvm_virtio_dev_t* dev, uint32_t q, uint16_t idx,
		vq_desc_t* out);
/* Walks a descriptor chain; returns 0 when the chain fits in max entries
 * of out[] and sets *count. */
int      vq_chain(ewvm_virtio_dev_t* dev, uint32_t q, uint16_t head,
		vq_desc_t* out, int max, int* count);

/* ---- device models ------------------------------------------------ */
typedef struct virtio_blk_state virtio_blk_state_t;
/* Attach a disk (ewvm_disk_t*) and return its transport pointer. */
ewvm_virtio_dev_t* virtio_blk_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, void* disk);

typedef struct virtio_net_state virtio_net_state_t;
ewvm_virtio_dev_t* virtio_net_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, int nat_enabled);
void virtio_net_poll(ewvm_virtio_dev_t* dev);

typedef struct virtio_gpu_state virtio_gpu_state_t;
ewvm_virtio_dev_t* virtio_gpu_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, uint32_t width, uint32_t height);

typedef struct virtio_input_state virtio_input_state_t;
ewvm_virtio_dev_t* virtio_input_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, int is_mouse);
void virtio_input_push_key(ewvm_virtio_dev_t* dev, uint32_t key, int pressed);
void virtio_input_push_rel(ewvm_virtio_dev_t* dev, int32_t dx, int32_t dy);
void virtio_input_push_abs(ewvm_virtio_dev_t* dev, int32_t x, int32_t y);
void virtio_input_push_btn(ewvm_virtio_dev_t* dev, uint32_t btn, int pressed);
void virtio_input_push_wheel(ewvm_virtio_dev_t* dev, int32_t dz);

typedef struct virtio_rng_state virtio_rng_state_t;
ewvm_virtio_dev_t* virtio_rng_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq);

#ifdef __cplusplus
}
#endif

#endif /* EWVM_VIRTIO_H */
