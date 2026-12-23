/*
 * verify_vk.c - Host structural validator for kudacc-vk KVK1 images and
 * kfatbin containers carrying a KFATBIN_KIND_VK payload.
 *
 *   verify_vk <out.kvk | out.kfatbin> [sidecar.kmeta]
 *
 * Validates the KVK1 header, every kernel record (parameters, SSBO pointer
 * ordinals, push-constant layout within the 128-byte Vulkan 1.1 minimum,
 * workgroup dimensions), and every embedded SPIR-V module's bounds, alignment,
 * and magic word (0x07230203).  When a kmeta sidecar is supplied, cross-checks
 * that every sidecar kernel appears in the KVK1 image with matching metadata.
 */
#include "vk_kuda_image.h"
#include "kmeta.h"
#include "kfatbin.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KUDA_MAX_KERNELS 128u
#define CK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); \
} } while (0)

static uint8_t *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(1); }
    fseek(f, 0, SEEK_END);
    long s = ftell(f);
    fseek(f, 0, SEEK_SET);
    CK(s >= 0);
    uint8_t *b = (uint8_t *)malloc((size_t)s + 1);
    CK(b != NULL);
    if (s > 0) CK(fread(b, 1, (size_t)s, f) == (size_t)s);
    b[s] = 0;
    fclose(f);
    *n = (size_t)s;
    return b;
}

static int range_ok(size_t size, uint32_t off, uint32_t bytes)
{
    return off <= size && bytes <= size - off;
}

int main(int argc, char **argv)
{
    CK(argc >= 2);
    size_t raw_n = 0;
    uint8_t *raw = slurp(argv[1], &raw_n);

    const uint8_t *buf = raw;
    size_t n = raw_n;
    if (kfatbin_probe(raw, raw_n) == 1) {
        const uint8_t *sel = NULL;
        size_t sel_n = 0;
        CK(kfatbin_select(raw, raw_n, KFATBIN_ARCH_VK, &sel, &sel_n) == KFATBIN_OK);
        buf = sel;
        n = sel_n;
    }

    struct vk_kuda_header hdr;
    CK(n >= sizeof hdr);
    memcpy(&hdr, buf, sizeof hdr);
    CK(hdr.magic == VK_KUDA_MAGIC && hdr.version == VK_KUDA_VERSION);
    CK(hdr.header_bytes == sizeof hdr);
    CK(hdr.kernel_count > 0 && hdr.kernel_count <= KUDA_MAX_KERNELS);
    CK(hdr.total_bytes >= sizeof hdr && hdr.total_bytes <= n);

    size_t records_bytes = (size_t)hdr.kernel_count * sizeof(struct vk_kuda_kernel);
    CK(records_bytes / sizeof(struct vk_kuda_kernel) == hdr.kernel_count);
    CK(records_bytes <= (size_t)hdr.total_bytes - sizeof hdr);

    size_t payload_base = sizeof hdr + records_bytes;
    size_t payload_size = (size_t)hdr.total_bytes - payload_base;
    const uint8_t *records = buf + sizeof hdr;

    if (argc >= 3) {
        size_t sn = 0;
        uint8_t *sc = slurp(argv[2], &sn);
        struct kmeta_header kh;
        CK(sn >= sizeof kh);
        memcpy(&kh, sc, sizeof kh);
        CK(kh.magic == KMETA_MAGIC && kh.version == KMETA_VERSION);
        CK(hdr.kernel_count == kh.kernel_count);
        for (uint32_t i = 0; i < kh.kernel_count; i++) {
            struct kmeta_kernel kk;
            struct vk_kuda_kernel vr;
            memcpy(&kk, sc + sizeof kh + (size_t)i * sizeof kk, sizeof kk);
            memcpy(&vr, records + (size_t)i * sizeof vr, sizeof vr);
            CK(strcmp(vr.name, kk.name) == 0);
            CK(vr.nparams == kk.nparams);
            CK(vr.pointer_count == kk.pointer_count);
            CK(vr.scalar_count == kk.scalar_count);
            CK(vr.shared_size == kk.shared_size);
            CK(vr.uses_shuffle == kk.uses_shuffle);
            CK(memcmp(vr.local_size, kk.local_size, sizeof vr.local_size) == 0);
        }
        printf("sidecar: %u/%u kernels matched\n", hdr.kernel_count, kh.kernel_count);
        free(sc);
    }

    for (uint32_t i = 0; i < hdr.kernel_count; i++) {
        struct vk_kuda_kernel rec;
        memcpy(&rec, records + (size_t)i * sizeof rec, sizeof rec);
        CK(rec.name[0] != '\0' && rec.name[KMETA_NAME_MAX - 1] == '\0');
        CK(rec.nparams > 0 && rec.nparams <= KMETA_MAX_PARAMS);
        CK(rec.pointer_count <= KMETA_MAX_SSBO);
        CK(rec.scalar_count <= KMETA_MAX_PARAMS);
        CK((uint32_t)rec.pointer_count + rec.scalar_count <= rec.nparams);
        CK(rec.local_size[0] && rec.local_size[1] && rec.local_size[2]);
        CK(rec.pc_count <= VK_KUDA_MAX_PC);
        CK(rec.pc_bytes == (uint32_t)rec.pc_count * 4u);
        CK(rec.pc_bytes <= 128u); /* Vulkan 1.1 guaranteed maxPushConstantsSize */

        for (unsigned p = 0; p < rec.nparams; p++) {
            CK(rec.params[p].ordinal == p);
            CK(rec.params[p].size == 4 || rec.params[p].size == 8);
        }
        for (unsigned p = 0; p < rec.pointer_count; p++) {
            unsigned ord = rec.pointer_ordinals[p];
            CK(ord < rec.nparams && rec.params[ord].size == 8);
        }
        for (unsigned f = 0; f < rec.pc_count; f++) {
            const struct vk_kuda_pc_field *pf = &rec.pc_fields[f];
            CK(pf->kind <= VK_KUDA_PC_NULL_MASK);
            CK(pf->size == 4u);
            CK(pf->offset == f * 4u);
            if (pf->kind == VK_KUDA_PC_SCALAR) {
                CK(pf->param_ordinal < rec.nparams);
                CK(rec.params[pf->param_ordinal].size == 4);
            }
        }

        CK((rec.spv_offset & 3u) == 0u);
        CK((rec.spv_bytes & 3u) == 0u && rec.spv_bytes >= 20u);
        CK(range_ok(payload_size, rec.spv_offset, rec.spv_bytes));

        uint32_t spv_magic = 0;
        memcpy(&spv_magic, buf + payload_base + rec.spv_offset, sizeof spv_magic);
        CK(spv_magic == VK_KUDA_SPV_MAGIC);

        printf("  %-24s ssbo=%u scalars=%2u pc=%3uB local=%ux%ux%u smem=%5uB shfl=%u spv=%5uB\n",
               rec.name, rec.pointer_count, rec.scalar_count, rec.pc_bytes,
               rec.local_size[0], rec.local_size[1], rec.local_size[2],
               rec.shared_size, rec.uses_shuffle, rec.spv_bytes);
    }

    printf("vk OK: arch=%u, %u kernels, %u bytes — ALL VALIDATED\n",
           KFATBIN_ARCH_VK, hdr.kernel_count, hdr.total_bytes);
    free(raw);
    return 0;
}
