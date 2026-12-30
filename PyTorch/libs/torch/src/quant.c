/*
 * quant.c - weights-only Q4_K / Q5_K / Q6_K / Q8_0 / Q4_0 support for the
 * torch subset.
 *
 * Storage is the raw ggml block layout in row-major [N, K]:
 *   - Q4_K: 256 weights / 144 B
 *   - Q5_K: 256 weights / 176 B
 *   - Q6_K: 256 weights / 210 B
 *   - Q8_0:  32 weights /  34 B
 *   - Q4_0:  32 weights /  18 B
 * The dequantize twins below mirror projects/llm/libs/gguf/src/dequant.c so
 * libtorch stays self-contained (no libllmgguf dependency); the KUDA
 * q4k_gemv / q5k_gemv / q6k_gemv / q8_0_gemv / q4_0_gemv kernels read the
 * very same blocks on the accelerated path.
 */
#include "torch.h"
#include <stdlib.h>
#include <string.h>

#define QK_K       256
#define QK_0       32
#define Q4_K_BYTES 144
#define Q5_K_BYTES 176
#define Q6_K_BYTES 210
#define Q8_0_BYTES 34
#define Q4_0_BYTES 18

static void deq_q4_k(const uint8_t *b, float *y);
static void deq_q5_k(const uint8_t *b, float *y);
static void deq_q6_k(const uint8_t *b, float *y);
static void deq_q8_0(const uint8_t *b, float *y);
static void deq_q4_0(const uint8_t *b, float *y);

int torch_dtype_is_quant(torch_dtype dt)
{
    return dt == TORCH_Q4_K || dt == TORCH_Q6_K || dt == TORCH_Q8_0 ||
           dt == TORCH_Q5_K || dt == TORCH_Q4_0;
}

int torch_quant_block_size(torch_dtype dt)
{
    switch (dt) {
    case TORCH_Q4_K:
    case TORCH_Q5_K:
    case TORCH_Q6_K:
        return QK_K;
    case TORCH_Q8_0:
    case TORCH_Q4_0:
        return QK_0;
    default:
        return 0;
    }
}

size_t torch_quant_type_size(torch_dtype dt)
{
    switch (dt) {
    case TORCH_Q4_K: return Q4_K_BYTES;
    case TORCH_Q5_K: return Q5_K_BYTES;
    case TORCH_Q6_K: return Q6_K_BYTES;
    case TORCH_Q8_0: return Q8_0_BYTES;
    case TORCH_Q4_0: return Q4_0_BYTES;
    default:         return 0;
    }
}

size_t torch_quant_nbytes(torch_dtype dt, int64_t n)
{
    int bs = torch_quant_block_size(dt);
    size_t ts = torch_quant_type_size(dt);
    return bs > 0 ? (size_t)(n / bs) * ts : 0;
}

void torch_quant_dequantize_row(torch_dtype dt, const uint8_t *raw,
                                float *out, int64_t cols)
{
    int bs = torch_quant_block_size(dt);
    size_t ts = torch_quant_type_size(dt);
    if (bs <= 0 || cols <= 0)
        return;
    int64_t nb = cols / bs;
    switch (dt) {
    case TORCH_Q4_K:
        for (int64_t i = 0; i < nb; i++)
            deq_q4_k(raw + (size_t)i * ts, out + (size_t)i * bs);
        break;
    case TORCH_Q5_K:
        for (int64_t i = 0; i < nb; i++)
            deq_q5_k(raw + (size_t)i * ts, out + (size_t)i * bs);
        break;
    case TORCH_Q6_K:
        for (int64_t i = 0; i < nb; i++)
            deq_q6_k(raw + (size_t)i * ts, out + (size_t)i * bs);
        break;
    case TORCH_Q8_0:
        for (int64_t i = 0; i < nb; i++)
            deq_q8_0(raw + (size_t)i * ts, out + (size_t)i * bs);
        break;
    case TORCH_Q4_0:
        for (int64_t i = 0; i < nb; i++)
            deq_q4_0(raw + (size_t)i * ts, out + (size_t)i * bs);
        break;
    default:
        break;
    }
}

static float h2f(uint16_t h)
{
    uint32_t sign = (uint32_t)(h >> 15) & 1;
    uint32_t exp = (h >> 10) & 0x1f;
    uint32_t man = h & 0x3ff;
    uint32_t out;
    if (exp == 0) {
        if (man == 0) {
            out = sign << 31;
        } else {
            exp = 127 - 15 + 1;
            while ((man & 0x400) == 0) {
                man <<= 1;
                exp--;
            }
            man &= 0x3ff;
            out = (sign << 31) | (exp << 23) | (man << 13);
        }
    } else if (exp == 31) {
        out = (sign << 31) | 0x7f800000u | (man << 13);
    } else {
        out = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
    }
    float f;
    memcpy(&f, &out, 4);
    return f;
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* Q4_K: f16 d + f16 dmin + 12 packed 6-bit scale/min bytes + 128 nibbles. */
static void deq_q4_k(const uint8_t *b, float *y)
{
    float d = h2f(rd16(b));
    float min = h2f(rd16(b + 2));
    const uint8_t *sc = b + 4;
    const uint8_t *q = b + 16;
    for (int j = 0; j < 8; j++) {
        uint32_t s, m;
        if (j < 4) {
            s = sc[j] & 63;
            m = sc[j + 4] & 63;
        } else {
            s = (sc[j + 4] & 0xF) | ((sc[j - 4] >> 6) << 4);
            m = (sc[j + 4] >> 4) | ((sc[j] >> 6) << 4);
        }
        float ds = d * (float)s;
        float mm = min * (float)m;
        for (int l = 0; l < 32; l++) {
            uint8_t byte = q[(j / 2) * 32 + l];
            uint32_t v = (j & 1) ? (byte >> 4) : (byte & 0xF);
            y[j * 32 + l] = ds * (float)v - mm;
        }
    }
}

/* Q5_K: 176-byte super-block: Q4_K scales/mins, 32 high-bit bytes,
 * then 128 low-nibble bytes. */
static void deq_q5_k(const uint8_t *b, float *y)
{
    float d = h2f(rd16(b));
    float min = h2f(rd16(b + 2));
    const uint8_t *sc = b + 4;
    const uint8_t *qh = b + 16;
    const uint8_t *ql = b + 48;
    for (int j = 0; j < 8; j++) {
        uint32_t s, m;
        if (j < 4) {
            s = sc[j] & 63;
            m = sc[j + 4] & 63;
        } else {
            s = (sc[j + 4] & 0xF) | ((sc[j - 4] >> 6) << 4);
            m = (sc[j + 4] >> 4) | ((sc[j] >> 6) << 4);
        }
        float ds = d * (float)s;
        float mm = min * (float)m;
        for (int l = 0; l < 32; l++) {
            uint8_t byte = ql[(j / 2) * 32 + l];
            uint32_t v = (j & 1) ? (byte >> 4) : (byte & 0xF);
            v |= ((uint32_t)((qh[l] >> j) & 1)) << 4;
            y[j * 32 + l] = ds * (float)v - mm;
        }
    }
}

/* Q6_K: 128 low nibbles + 64 high 2-bit pairs + 16 int8 scales + f16 d. */
static void deq_q6_k(const uint8_t *b, float *y)
{
    const uint8_t *ql = b;
    const uint8_t *qh = b + 128;
    const int8_t *sc = (const int8_t *)(b + 192);
    float d = h2f(rd16(b + 208));
    for (int n = 0; n < 256; n += 128) {
        for (int l = 0; l < 32; l++) {
            int is = l / 16;
            int q1 = (int)((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4)) - 32;
            int q2 = (int)((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4)) - 32;
            int q3 = (int)((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32;
            int q4 = (int)((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32;
            y[l]      = d * (float)sc[is]     * (float)q1;
            y[l + 32] = d * (float)sc[is + 2] * (float)q2;
            y[l + 64] = d * (float)sc[is + 4] * (float)q3;
            y[l + 96] = d * (float)sc[is + 6] * (float)q4;
        }
        y += 128;
        ql += 64;
        qh += 32;
        sc += 8;
    }
}

/* Q8_0: f16 d + 32 int8 quants (34 B). */
static void deq_q8_0(const uint8_t *b, float *y)
{
    float d = h2f(rd16(b));
    const int8_t *q = (const int8_t *)(b + 2);
    for (int l = 0; l < 32; l++)
        y[l] = d * (float)q[l];
}

/* Q4_0: f16 d + 16 nibble-pair bytes, low nibble -> [0..15], high -> [16..31]. */
static void deq_q4_0(const uint8_t *b, float *y)
{
    float d = h2f(rd16(b));
    const uint8_t *q = b + 2;
    for (int l = 0; l < 16; l++) {
        y[l]      = d * (float)((int)(q[l] & 0xF) - 8);
        y[l + 16] = d * (float)((int)(q[l] >> 4) - 8);
    }
}

torch_tensor *torch_dequantize(const torch_tensor *t, torch_device dev)
{
    if (!t || !torch_dtype_is_quant(t->dtype)) {
        torch_set_error("dequantize: expects a quantized weight tensor");
        return NULL;
    }
    if (!torch_tensor_is_contiguous(t) || t->offset != 0) {
        torch_set_error("dequantize: quantized tensor must be contiguous");
        return NULL;
    }
    int bs = torch_quant_block_size(t->dtype);
    int64_t n = torch_tensor_numel(t);
    if (bs <= 0 || n % bs != 0) {
        torch_set_error("dequantize: numel %% %d != 0", bs > 0 ? bs : 256);
        return NULL;
    }
    torch_tensor *out = torch_tensor_new(TORCH_F32, dev, t->ndim, t->shape);
    if (!out)
        return NULL;
    /* device-only weight: pull the raw blocks back to a temporary host
     * buffer first (CPU fallback / sim path; the KUDA path never lands here). */
    uint8_t *tmp = NULL;
    const uint8_t *src = torch_tensor_data(t);
    if (!src) {
        size_t raw_n = torch_quant_nbytes(t->dtype, n);
        tmp = malloc(raw_n ? raw_n : 1);
        if (!tmp) {
            torch_tensor_release(out);
            torch_set_error("out of memory (dequantize device download)");
            return NULL;
        }
        if (torch_kuda_download(tmp, t->storage->dptr, raw_n) != 0) {
            free(tmp);
            torch_tensor_release(out);
            return NULL;
        }
        src = tmp;
    }
    float *dst = torch_tensor_data(out);
    torch_quant_dequantize_row(t->dtype, src, dst, n);
    free(tmp);
    return out;
}