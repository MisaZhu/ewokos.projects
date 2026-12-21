/*
 * vk_kuda_image.h - Portable Vulkan 1.1 SPIR-V kernel container ("KVK1")
 * emitted by kudacc-vk for any Vulkan 1.1 compute device.
 *
 * Layout (little-endian, SPIR-V payloads 4-byte aligned):
 *   struct vk_kuda_header
 *   struct vk_kuda_kernel[kernel_count]
 *   SPIR-V payload bytes (spv_offset relative to payload base)
 */
#ifndef KUDACC_VK_KUDA_IMAGE_H
#define KUDACC_VK_KUDA_IMAGE_H

#include <stdint.h>
#include "kmeta.h"

#define VK_KUDA_MAGIC       0x314B564Bu /* "KVK1" little-endian */
#define VK_KUDA_SPV_MAGIC   0x07230203u /* SPIR-V magic word */
#define VK_KUDA_VERSION     1u
#define VK_KUDA_MAX_PC      32u         /* max 4-byte push-constant slots (128B) */

/* Push-constant slot kinds */
#define VK_KUDA_PC_SCALAR    0u /* scalar CUDA param at param_ordinal */
#define VK_KUDA_PC_GDIM_X    1u
#define VK_KUDA_PC_GDIM_Y    2u
#define VK_KUDA_PC_GDIM_Z    3u
#define VK_KUDA_PC_BDIM_X    4u
#define VK_KUDA_PC_BDIM_Y    5u
#define VK_KUDA_PC_BDIM_Z    6u
#define VK_KUDA_PC_NULL_MASK 7u

struct vk_kuda_pc_field {
    uint16_t kind;          /* VK_KUDA_PC_* */
    uint16_t param_ordinal; /* valid when kind == VK_KUDA_PC_SCALAR */
    uint16_t offset;        /* byte offset in push-constant block */
    uint16_t size;          /* byte size (always 4) */
};

struct vk_kuda_kernel {
    char     name[KMETA_NAME_MAX];
    uint32_t local_size[3];
    uint32_t shared_size;
    uint32_t spv_offset;    /* byte offset from payload start */
    uint32_t spv_bytes;     /* SPIR-V byte length (multiple of 4) */
    uint16_t nparams;
    uint16_t pointer_count;
    uint16_t scalar_count;
    uint16_t pc_count;      /* number of active pc_fields */
    uint32_t pc_bytes;      /* push-constant block size in bytes */
    uint16_t uses_shuffle;
    uint16_t reserved;
    uint16_t pointer_ordinals[KMETA_MAX_SSBO];
    struct kmeta_param      params[KMETA_MAX_PARAMS];
    struct vk_kuda_pc_field pc_fields[VK_KUDA_MAX_PC];
};

struct vk_kuda_header {
    uint32_t magic;
    uint32_t version;
    uint32_t header_bytes;
    uint32_t kernel_count;
    uint32_t total_bytes;
    uint32_t reserved[3];
};

#endif /* KUDACC_VK_KUDA_IMAGE_H */
