/*
 * llm - CLI for the generic libllm engine.
 *   llm <model.gguf> [options]           interactive chat (default mode)
 *   llm <model.gguf> -s [--port N]       OpenAI-compatible HTTP server
 *   llm --selftest <cubin-dir|file>
 *       synthetic tiny GGUF per architecture family (llama+freqs, mistral,
 *       qwen2+bias+untied head, qwen3 QK-norm, gemma, gemma2 softcaps+post
 *       norms, phi3 fused projections), F32 and Q4_K/Q6_K mixes: logits vs
 *       double reference + incremental KV vs batch recompute.
 *   llm --gen <model.gguf> [options]     one-shot chat-template generation
 *   llm --raw <model.gguf> --prompt ...  raw completion (BOS per policy)
 * options: --cubin path --prompt text --system text --turn --tokens N
 *          --ctx N --prof --temp F --top-p F --top-k N --seed N --stop S
 *          --port N (with -s)
 */
#include <llm.h>
#include "fp16.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <inttypes.h>
#include <unistd.h>
#include <errno.h>
#include <ewoksys/vfs.h>
#include <ewoksys/vfsc.h>

/* EwokOS consoles neither echo nor guarantee blocking reads: read(2) can
 * return 0 transiently and -1 with errno 0, so fgets() would take both as EOF
 * and the typed characters would never appear.  Read one byte at a time, echo
 * it, and treat only a device close/error as end of input - the same rule
 * shell/gets.c and login use. */
static int console_getline(char *buf, size_t cap)
{
    size_t n = 0;
    while (n + 1 < cap) {
        char c;
        errno = 0;
        int i = read(0, &c, 1);
        if (i == 0) {
            uint32_t ev = vfs_get_poll_events(0);
            if (ev == 0 || (ev & (VFS_EVT_CLOSE | VFS_EVT_NVAL | VFS_EVT_ERR)) != 0)
                return -1;
            usleep(10000);
            continue;
        }
        if (i < 0) {
            if (errno == EAGAIN || errno == EINTR || errno == 0) {
                usleep(10000);
                continue;
            }
            return -1;
        }
        if (c == '\r' || c == '\n') {
            (void)!write(1, "\n", 1);
            buf[n] = 0;
            return (int)n;
        }
        if (c == 8 || c == 127) {
            if (n > 0) {
                n--;
                (void)!write(1, "\b \b", 3);
            }
            continue;
        }
        if ((unsigned char)c < 32)
            continue;
        buf[n++] = c;
        (void)!write(1, &c, 1);
    }
    buf[n] = 0;
    return (int)n;
}

static int n_pass, n_fail;

static void report(const char *label, double diff, double tol)
{
    int ok = diff <= tol;
    printf("  [%s] %-34s max_diff=%.3e (tol %.1e)\n",
           ok ? "PASS" : "FAIL", label, diff, tol);
    if (ok) n_pass++; else n_fail++;
}

static void ocheck(const char *label, int ok)
{
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", label);
    if (ok) n_pass++; else n_fail++;
}

/* ---------------- synthetic tiny GGUF per arch family ---------------- */

static uint32_t lcg = 777;
static float frand(void)
{
    lcg = lcg * 1664525u + 1013904223u;
    return (float)(lcg >> 8) / 16777216.0f - 0.5f;
}

static void wr_u32(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }
static void wr_u64(FILE *f, uint64_t v) { fwrite(&v, 8, 1, f); }
static void wr_str(FILE *f, const char *s)
{
    uint64_t len = strlen(s);
    wr_u64(f, len);
    fwrite(s, 1, (size_t)len, f);
}

enum { T_SEQ = 8, T_PROMPT = 3, T_LONG = 100 };
/* synthetic model shape; --synth overrides these from the environment so a
 * mid-size model can be generated for end-to-end runs */
static int T_E = 256, T_L = 2, T_KV = 2, T_HD = 64, T_FF = 512, T_V = 256;
/* query heads and context of the model being written (the long-sequence
 * check widens both) */
static int T_H = 4, T_CTX = T_SEQ;
#define T_QD (T_H * T_HD)
#define T_KD (T_KV * T_HD)
#define T_MAXNT (4 + 64 * 16)   /* fixed bound: up to 64 layers */

typedef struct {
    const char *arch;
    int freqs;      /* rope_freqs.weight tensor (interleaved scaling) */
    int qk_norm;
    int bias;
    int fused;      /* fused attn_qkv + ffn gate_up */
    int gemma;      /* (1+w) norms + embd*sqrt(E) */
    int post;       /* post-attention / post-ffn norms */
    int softcap;    /* 1: final only, 2: final + attention */
    int window;     /* sliding window KV (0: absent) */
    int untied;     /* separate output.weight */
} fam_def;

static const fam_def fams[] = {
    { "llama",   1, 0, 0, 0, 0, 0, 0, 0, 0 },
    { "mistral", 0, 0, 0, 0, 0, 0, 0, 8, 0 },
    { "qwen2",   0, 0, 1, 0, 0, 0, 0, 0, 1 },
    { "qwen3",   0, 1, 0, 0, 0, 0, 0, 0, 0 },
    { "gemma",   0, 0, 0, 0, 1, 0, 1, 0, 0 },
    { "gemma2",  0, 0, 0, 0, 1, 1, 2, 0, 0 },
    { "phi3",    0, 0, 0, 1, 0, 0, 0, 0, 0 },
};
#define N_FAM ((int)(sizeof(fams) / sizeof(fams[0])))

typedef struct {
    const char *name;
    uint32_t type;
    uint64_t d0, d1;
    int nd;
} tsyn;

static int syn_tensors(const fam_def *fd, tsyn *out, int quantized)
{
    int n = 0;
    static char names[64][16][48];   /* fixed bound: up to 64 layers */
#define ADD(nm, t, ndims, a, b) do { out[n].name = nm; out[n].type = t; \
    out[n].nd = ndims; out[n].d0 = a; out[n].d1 = b; n++; } while (0)
    ADD("token_embd.weight", quantized ? GGML_TYPE_Q6_K : GGML_TYPE_F32,
        2, T_E, T_V);
    ADD("output_norm.weight", GGML_TYPE_F32, 1, T_E, 0);
    if (fd->untied)
        ADD("output.weight", quantized ? GGML_TYPE_Q4_K : GGML_TYPE_F32,
            2, T_E, T_V);
    if (fd->freqs)
        ADD("rope_freqs.weight", GGML_TYPE_F32, 1, T_HD / 2, 0);
    uint32_t qt = quantized ? GGML_TYPE_Q4_K : GGML_TYPE_F32;
    uint32_t qt2 = quantized ? GGML_TYPE_Q6_K : GGML_TYPE_F32;
    for (int l = 0; l < T_L; l++) {
        int k = 0;
#define NM(suf) (snprintf(names[l][k], sizeof(names[l][k]), \
                          "blk.%d.%s", l, suf), names[l][k])
        ADD(NM("attn_norm.weight"), GGML_TYPE_F32, 1, T_E, 0); k++;
        if (fd->fused) {
            ADD(NM("attn_qkv.weight"), qt, 2, T_E, T_QD + 2 * T_KD); k++;
        } else {
            ADD(NM("attn_q.weight"), qt, 2, T_E, T_QD); k++;
            ADD(NM("attn_k.weight"), (fd->freqs || fd->window) ? qt : qt2,
                2, T_E, T_KD); k++;
            ADD(NM("attn_v.weight"), fd->freqs ? qt2 : qt, 2, T_E, T_KD); k++;
        }
        ADD(NM("attn_output.weight"), qt, 2, T_QD, T_E); k++;
        if (fd->bias) {
            ADD(NM("attn_q.bias"), GGML_TYPE_F32, 1, T_QD, 0); k++;
            ADD(NM("attn_k.bias"), GGML_TYPE_F32, 1, T_KD, 0); k++;
            ADD(NM("attn_v.bias"), GGML_TYPE_F32, 1, T_KD, 0); k++;
        }
        if (fd->qk_norm) {
            ADD(NM("attn_q_norm.weight"), GGML_TYPE_F32, 1, T_HD, 0); k++;
            ADD(NM("attn_k_norm.weight"), GGML_TYPE_F32, 1, T_HD, 0); k++;
        }
        ADD(NM("ffn_norm.weight"), GGML_TYPE_F32, 1, T_E, 0); k++;
        if (fd->fused) {
            ADD(NM("ffn_up.weight"), qt2, 2, T_E, 2 * T_FF); k++;
        } else {
            ADD(NM("ffn_gate.weight"), qt, 2, T_E, T_FF); k++;
            ADD(NM("ffn_up.weight"), qt2, 2, T_E, T_FF); k++;
        }
        ADD(NM("ffn_down.weight"), qt, 2, T_FF, T_E); k++;
        if (fd->post) {
            ADD(NM("attn_post_norm.weight"), GGML_TYPE_F32, 1, T_E, 0); k++;
            ADD(NM("ffn_post_norm.weight"), GGML_TYPE_F32, 1, T_E, 0); k++;
        }
#undef NM
    }
#undef ADD
    return n;
}

typedef struct { const char *k; int type; uint32_t u; float f; const char *s; } kv_ent;

static int syn_write(const fam_def *fd, const char *path, int quantized)
{
    tsyn ts[T_MAXNT];
    int nt = syn_tensors(fd, ts, quantized);
    kv_ent kvs[24];
    int nk = 0;
#define KVS(kk, ss) do { kvs[nk].k = kk; kvs[nk].type = GGUF_TYPE_STRING; \
    kvs[nk].s = ss; nk++; } while (0)
#define KVU(kk, uu) do { kvs[nk].k = kk; kvs[nk].type = GGUF_TYPE_UINT32; \
    kvs[nk].u = uu; nk++; } while (0)
#define KVF(kk, ff) do { kvs[nk].k = kk; kvs[nk].type = GGUF_TYPE_FLOAT32; \
    kvs[nk].f = ff; nk++; } while (0)
    KVS("general.architecture", fd->arch);
    KVS("general.name", "synthetic");
    static char kbuf[16][96];
    int kb = 0;
#define KVU_A(suf, uu) do { snprintf(kbuf[kb], 96, "%s.%s", fd->arch, suf); \
    KVU(kbuf[kb], uu); kb++; } while (0)
#define KVF_A(suf, ff) do { snprintf(kbuf[kb], 96, "%s.%s", fd->arch, suf); \
    KVF(kbuf[kb], ff); kb++; } while (0)
    KVU_A("block_count", T_L);
    KVU_A("context_length", (uint32_t)T_CTX);
    KVU_A("embedding_length", T_E);
    KVU_A("feed_forward_length", T_FF);
    KVU_A("attention.head_count", (uint32_t)T_H);
    KVU_A("attention.head_count_kv", T_KV);
    KVU_A("attention.key_length", T_HD);
    KVF_A("rope.freq_base", 10000.0f);
    KVF_A("attention.layer_norm_rms_epsilon", 1e-5f);
    if (fd->window)
        KVU_A("attention.sliding_window", (uint32_t)fd->window);
    if (fd->softcap == 2) {
        KVF_A("attention.query_pre_attn_scalar", 128.0f);
        KVF_A("attn_logit_softcapping", 50.0f);
    }
    if (fd->softcap)
        KVF_A("final_logit_softcapping", 30.0f);
#undef AK
    FILE *f = fopen(path, "wb");
    if (!f)
        return 0;
    wr_u32(f, GGUF_MAGIC);
    wr_u32(f, 3);
    wr_u64(f, (uint64_t)nt);
    wr_u64(f, (uint64_t)nk);
    for (int i = 0; i < nk; i++) {
        wr_str(f, kvs[i].k);
        wr_u32(f, (uint32_t)kvs[i].type);
        if (kvs[i].type == GGUF_TYPE_STRING)
            wr_str(f, kvs[i].s);
        else if (kvs[i].type == GGUF_TYPE_UINT32)
            wr_u32(f, kvs[i].u);
        else
            fwrite(&kvs[i].f, 4, 1, f);
    }
    uint64_t off = 0;
    uint64_t offs[T_MAXNT];
    for (int i = 0; i < nt; i++) {
        offs[i] = off;
        uint64_t ne = ts[i].d0 * (ts[i].nd > 1 ? ts[i].d1 : 1);
        uint64_t nb = ne / ggml_block_size(ts[i].type) *
                      ggml_type_size(ts[i].type);
        off += (nb + 31) & ~(uint64_t)31;
    }
    for (int i = 0; i < nt; i++) {
        wr_str(f, ts[i].name);
        wr_u32(f, (uint32_t)ts[i].nd);
        wr_u64(f, ts[i].d0);
        if (ts[i].nd > 1)
            wr_u64(f, ts[i].d1);
        wr_u32(f, ts[i].type);
        wr_u64(f, offs[i]);
    }
    long pos = ftell(f);
    while (pos % 32) { fputc(0, f); pos++; }
    for (int i = 0; i < nt; i++) {
        uint64_t ne = ts[i].d0 * (ts[i].nd > 1 ? ts[i].d1 : 1);
        uint32_t bs = ggml_block_size(ts[i].type);
        uint32_t tsz = ggml_type_size(ts[i].type);
        uint64_t nb = ne / bs * tsz;
        uint8_t *buf = calloc(1, (size_t)nb);
        if (ts[i].type == GGML_TYPE_F32) {
            float *fp = (float *)buf;
            int is_norm = strstr(ts[i].name, "_norm.weight") != NULL;
            int is_freqs = strstr(ts[i].name, "rope_freqs") != NULL;
            int is_bias = strstr(ts[i].name, ".bias") != NULL;
            for (uint64_t k = 0; k < ne; k++) {
                if (is_freqs)
                    fp[k] = 1.0f + (float)(k % 8) * 0.5f;
                else if (is_norm)
                    /* gemma stores (gamma - 1); the engine folds +1 */
                    fp[k] = (fd->gemma ? 0.0f : 1.0f) + frand() * 0.2f;
                else if (is_bias)
                    fp[k] = frand() * 0.05f;
                else
                    fp[k] = frand() * 0.1f;
            }
        } else {
            for (uint64_t b = 0; b < ne / bs; b++) {
                uint8_t *blk = buf + b * tsz;
                if (ts[i].type == GGML_TYPE_Q4_K) {
                    uint16_t d = f2h(0.002f + frand() * 0.006f);
                    uint16_t dm = f2h(0.001f + frand() * 0.003f);
                    memcpy(blk, &d, 2);
                    memcpy(blk + 2, &dm, 2);
                    for (int j = 4; j < 144; j++)
                        blk[j] = (uint8_t)(lcg >> 16);
                } else {
                    for (int j = 0; j < 192; j++)
                        blk[j] = (uint8_t)(lcg >> 16);
                    for (int j = 0; j < 16; j++)
                        blk[192 + j] = (uint8_t)(int8_t)((lcg >> 16) % 15 - 7);
                    uint16_t d = f2h(0.001f + frand() * 0.004f);
                    memcpy(blk + 208, &d, 2);
                }
            }
        }
        fwrite(buf, 1, (size_t)nb, f);
        free(buf);
        uint64_t pad = ((nb + 31) & ~(uint64_t)31) - nb;
        for (uint64_t k = 0; k < pad; k++)
            fputc(0, f);
    }
    fclose(f);
    return 1;
}

static void k4_u(FILE *f, const char *key, uint32_t v)
{
    wr_str(f, key); wr_u32(f, GGUF_TYPE_UINT32); wr_u32(f, v);
}
static void k4_f(FILE *f, const char *key, float v)
{
    wr_str(f, key); wr_u32(f, GGUF_TYPE_FLOAT32); fwrite(&v, 4, 1, f);
}
static void k4_s(FILE *f, const char *key, const char *v)
{
    wr_str(f, key); wr_u32(f, GGUF_TYPE_STRING); wr_str(f, v);
}

static int syn4_write(const char *path, int quantized)
{
    enum { L = 8, E = 256, P = 64, LP = L * P, FF = 512,
           NH = 2, NKV = 2, GHD = 256, SHD = 128, PROD = 4 };
    int V = 256;
    const char *vs = getenv("SYN4_V");
    if (vs)
        V = atoi(vs);
    if (V <= 106)
        return 0;
    tsyn ts[4 + L * 17];
    int nt = 0;
    static char names[L][17][48];
#define ADD(nm, t, ndims, a, b) do { ts[nt].name = nm; ts[nt].type = t; \
    ts[nt].nd = ndims; ts[nt].d0 = a; ts[nt].d1 = b; nt++; } while (0)
    ADD("token_embd.weight", quantized ? GGML_TYPE_Q4_K : GGML_TYPE_F32, 2, E, V);
    ADD("output_norm.weight", GGML_TYPE_F32, 1, E, 0);
    ADD("per_layer_token_embd.weight", GGML_TYPE_Q5_K, 2, LP, V);
    ADD("per_layer_model_proj.weight", GGML_TYPE_BF16, 2, E, LP);
    ADD("per_layer_proj_norm.weight", GGML_TYPE_F32, 1, P, 0);
    ADD("rope_freqs.weight", GGML_TYPE_F32, 1, GHD / 2, 0);
    for (int l = 0; l < L; l++) {
        int global = l == 3 || l == 7;
        int hd = global ? GHD : SHD, qd = NH * hd, kd = NKV * hd;
        int k = 0;
#define NM(suf) (snprintf(names[l][k], sizeof(names[l][k]), \
                          "blk.%d.%s", l, suf), names[l][k])
        uint32_t qt = quantized ? GGML_TYPE_Q4_K : GGML_TYPE_F32;
        uint32_t qt2 = quantized ? GGML_TYPE_Q6_K : GGML_TYPE_F32;
        ADD(NM("attn_norm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
        ADD(NM("attn_q.weight"), qt, 2, E, qd); k++;
        ADD(NM("attn_q_norm.weight"), GGML_TYPE_F32, 1, hd, 0); k++;
        ADD(NM("attn_output.weight"), qt, 2, qd, E); k++;
        if (l < PROD) {
            ADD(NM("attn_k.weight"), qt, 2, E, kd); k++;
            ADD(NM("attn_k_norm.weight"), GGML_TYPE_F32, 1, hd, 0); k++;
            ADD(NM("attn_v.weight"), qt2, 2, E, kd); k++;
        }
        ADD(NM("post_attention_norm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
        ADD(NM("ffn_norm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
        ADD(NM("ffn_gate.weight"), qt, 2, E, FF); k++;
        ADD(NM("ffn_up.weight"), qt2, 2, E, FF); k++;
        ADD(NM("ffn_down.weight"), qt, 2, FF, E); k++;
        ADD(NM("post_ffw_norm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
        ADD(NM("inp_gate.weight"), GGML_TYPE_F32, 2, E, P); k++;
        ADD(NM("proj.weight"), GGML_TYPE_F32, 2, P, E); k++;
        ADD(NM("post_norm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
        ADD(NM("layer_output_scale.weight"), GGML_TYPE_F32, 1, 1, 0); k++;
#undef NM
    }
#undef ADD
    FILE *f = fopen(path, "wb");
    if (!f)
        return 0;
    wr_u32(f, GGUF_MAGIC); wr_u32(f, 3);
    wr_u64(f, (uint64_t)nt); wr_u64(f, 30);
    k4_s(f, "general.architecture", "gemma4");
    k4_s(f, "general.name", "synthetic gemma4");
    k4_s(f, "tokenizer.ggml.model", "gemma4");
    wr_str(f, "tokenizer.ggml.tokens"); wr_u32(f, GGUF_TYPE_ARRAY);
    wr_u32(f, GGUF_TYPE_STRING); wr_u64(f, V);
    for (int i = 0; i < V; i++) {
        char tok[24];
        if (i == 1) snprintf(tok, sizeof(tok), "<eos>");
        else if (i == 2) snprintf(tok, sizeof(tok), "<bos>");
        else if (i == 50) snprintf(tok, sizeof(tok), "<|tool_response>");
        else if (i == 105) snprintf(tok, sizeof(tok), "<|turn>");
        else if (i == 106) snprintf(tok, sizeof(tok), "<turn|>");
        else snprintf(tok, sizeof(tok), "token%d", i);
        wr_str(f, tok);
    }
    wr_str(f, "tokenizer.ggml.scores"); wr_u32(f, GGUF_TYPE_ARRAY);
    wr_u32(f, GGUF_TYPE_FLOAT32); wr_u64(f, V);
    float *scores = calloc((size_t)V, sizeof(*scores));
    if (!scores) { fclose(f); return 0; }
    fwrite(scores, 4, V, f);
    free(scores);
    wr_str(f, "tokenizer.ggml.token_type"); wr_u32(f, GGUF_TYPE_ARRAY);
    wr_u32(f, GGUF_TYPE_INT32); wr_u64(f, V);
    for (int i = 0; i < V; i++) {
        int32_t t = i == 1 || i == 2 || i == 50 || i == 105 || i == 106 ? 3 : 1;
        fwrite(&t, 4, 1, f);
    }
    wr_str(f, "tokenizer.ggml.merges"); wr_u32(f, GGUF_TYPE_ARRAY);
    wr_u32(f, GGUF_TYPE_STRING); wr_u64(f, 0);
    k4_u(f, "tokenizer.ggml.bos_token_id", 2);
    k4_u(f, "tokenizer.ggml.eos_token_id", 106);
    wr_str(f, "tokenizer.ggml.add_bos_token"); wr_u32(f, GGUF_TYPE_BOOL);
    fputc(1, f);
    k4_u(f, "gemma4.block_count", L);
    k4_u(f, "gemma4.context_length", 8);
    k4_u(f, "gemma4.embedding_length", E);
    k4_u(f, "gemma4.embedding_length_per_layer_input", P);
    k4_u(f, "gemma4.feed_forward_length", FF);
    k4_u(f, "gemma4.attention.head_count", NH);
    k4_u(f, "gemma4.attention.head_count_kv", NKV);
    k4_u(f, "gemma4.attention.key_length", GHD);
    k4_u(f, "gemma4.attention.key_length_swa", SHD);
    k4_u(f, "gemma4.attention.value_length", GHD);
    k4_u(f, "gemma4.attention.value_length_swa", SHD);
    k4_u(f, "gemma4.attention.shared_kv_layers", 4);
    k4_u(f, "gemma4.attention.sliding_window", 4);
    wr_str(f, "gemma4.attention.sliding_window_pattern");
    wr_u32(f, GGUF_TYPE_ARRAY); wr_u32(f, GGUF_TYPE_BOOL); wr_u64(f, L);
    const uint8_t pattern[L] = { 1, 1, 1, 0, 1, 1, 1, 0 };
    fwrite(pattern, 1, L, f);
    k4_f(f, "gemma4.attention.layer_norm_rms_epsilon", 1e-5f);
    k4_f(f, "gemma4.final_logit_softcapping", 30.0f);
    k4_f(f, "gemma4.rope.freq_base", 1000000.0f);
    k4_f(f, "gemma4.rope.freq_base_swa", 10000.0f);
    k4_u(f, "gemma4.rope.dimension_count", GHD);
    k4_u(f, "gemma4.rope.dimension_count_swa", SHD);
    uint64_t off = 0, offs[4 + L * 17];
    for (int i = 0; i < nt; i++) {
        offs[i] = off;
        uint64_t ne = ts[i].d0 * (ts[i].nd > 1 ? ts[i].d1 : 1);
        uint64_t nb = ne / ggml_block_size(ts[i].type) * ggml_type_size(ts[i].type);
        off += (nb + 31) & ~(uint64_t)31;
    }
    for (int i = 0; i < nt; i++) {
        wr_str(f, ts[i].name); wr_u32(f, (uint32_t)ts[i].nd);
        wr_u64(f, ts[i].d0);
        if (ts[i].nd > 1) wr_u64(f, ts[i].d1);
        wr_u32(f, ts[i].type); wr_u64(f, offs[i]);
    }
    long pos = ftell(f);
    while (pos % 32) { fputc(0, f); pos++; }
    for (int i = 0; i < nt; i++) {
        uint64_t ne = ts[i].d0 * (ts[i].nd > 1 ? ts[i].d1 : 1);
        uint32_t bs = ggml_block_size(ts[i].type), tsz = ggml_type_size(ts[i].type);
        uint64_t nb = ne / bs * tsz;
        uint8_t *buf = calloc(1, (size_t)nb);
        if (!buf) { fclose(f); return 0; }
        if (ts[i].type == GGML_TYPE_F32) {
            float *fp = (float *)buf;
            int is_norm = strstr(ts[i].name, "_norm.weight") != NULL;
            int is_freqs = strstr(ts[i].name, "rope_freqs") != NULL;
            int is_scale = strstr(ts[i].name, "layer_output_scale") != NULL;
            for (uint64_t j = 0; j < ne; j++) {
                if (is_freqs)
                    fp[j] = j < GHD / 8 ? 1.0f : 1e30f;
                else if (is_norm)
                    fp[j] = 1.0f + frand() * 0.2f;
                else if (is_scale)
                    fp[j] = 0.9f + frand() * 0.2f;
                else
                    fp[j] = frand() * 0.1f;
            }
        } else if (ts[i].type == GGML_TYPE_BF16) {
            uint16_t *bp = (uint16_t *)buf;
            for (uint64_t j = 0; j < ne; j++) {
                float v = frand() * 0.1f;
                uint32_t u;
                memcpy(&u, &v, 4);
                bp[j] = (uint16_t)(u >> 16);
            }
        } else {
            for (uint64_t b = 0; b < ne / bs; b++) {
                uint8_t *blk = buf + b * tsz;
                if (ts[i].type == GGML_TYPE_Q6_K) {
                    for (int j = 0; j < 192; j++) blk[j] = (uint8_t)(lcg >> 16);
                    for (int j = 0; j < 16; j++)
                        blk[192 + j] = (uint8_t)(int8_t)((lcg >> 16) % 15 - 7);
                    uint16_t d = f2h(0.001f + frand() * 0.004f);
                    memcpy(blk + 208, &d, 2);
                } else {
                    uint16_t d = f2h(0.002f + frand() * 0.006f);
                    uint16_t dm = f2h(0.001f + frand() * 0.003f);
                    memcpy(blk, &d, 2); memcpy(blk + 2, &dm, 2);
                    for (uint32_t j = 4; j < tsz; j++) blk[j] = (uint8_t)(lcg >> 16);
                }
            }
        }
        fwrite(buf, 1, (size_t)nb, f);
        free(buf);
        uint64_t pad = ((nb + 31) & ~(uint64_t)31) - nb;
        for (uint64_t j = 0; j < pad; j++) fputc(0, f);
    }
    fclose(f);
    return 1;
}

/* Synthetic Qwen3.5: 8 layers, gated delta net except the full attention
 * layers 3 and 7; 2 key heads / 4 value heads (value heads tile the key
 * heads), 2/1 query/KV heads of 128 dims with 32 rotary dims.  The quantized
 * file mixes Q4_K, Q6_K, Q5_K and Q8_0 (the last two go to F32 on upload).
 * mtp 1 adds the MTP block (blk.8); mtp 2 also a trimmed draft head of 64
 * rows copied from token_embd, as Tandem's make_draft_head.py builds it. */
static uint8_t rbyte(void)
{
    lcg = lcg * 1664525u + 1013904223u;
    return (uint8_t)(lcg >> 24);
}

static int syn35_write(const char *path, int quantized, int ctx, int mtp)
{
    enum { L = 8, E = 256, FF = 512, NH = 2, NKV = 1, HD = 128, ROT = 32,
           HK = 2, HV = 4, S = 64, CK = 4, V = 256, ND = 64,
           C = (2 * HK + HV) * S, VD = HV * S, QD = NH * HD, KD = NKV * HD,
           MAXT = 2 + (L + 1) * 14 + 8 };
    tsyn ts[MAXT];
    int nt = 0;
    static char names[L + 1][20][48];
#define ADD(nm, t, ndims, a, b) do { ts[nt].name = nm; ts[nt].type = t; \
    ts[nt].nd = ndims; ts[nt].d0 = a; ts[nt].d1 = b; nt++; } while (0)
    uint32_t q4 = quantized ? GGML_TYPE_Q4_K : GGML_TYPE_F32;
    uint32_t q6 = quantized ? GGML_TYPE_Q6_K : GGML_TYPE_F32;
    uint32_t q5 = quantized ? GGML_TYPE_Q5_K : GGML_TYPE_F32;
    uint32_t q8 = quantized ? GGML_TYPE_Q8_0 : GGML_TYPE_F32;
    ADD("token_embd.weight", q6, 2, E, V);
    ADD("output_norm.weight", GGML_TYPE_F32, 1, E, 0);
    for (int l = 0; l < L + (mtp ? 1 : 0); l++) {
        int k = 0;
#define NM(suf) (snprintf(names[l][k], sizeof(names[l][k]), \
                          "blk.%d.%s", l, suf), names[l][k])
        ADD(NM("attn_norm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
        if (l % 4 != 3 && l < L) {
            ADD(NM("attn_qkv.weight"), q6, 2, E, C); k++;
            ADD(NM("attn_gate.weight"), q4, 2, E, VD); k++;
            ADD(NM("ssm_conv1d.weight"), GGML_TYPE_F32, 2, CK, C); k++;
            ADD(NM("ssm_dt.bias"), GGML_TYPE_F32, 1, HV, 0); k++;
            ADD(NM("ssm_a"), GGML_TYPE_F32, 1, HV, 0); k++;
            ADD(NM("ssm_alpha.weight"), GGML_TYPE_F32, 2, E, HV); k++;
            ADD(NM("ssm_beta.weight"), GGML_TYPE_F32, 2, E, HV); k++;
            ADD(NM("ssm_norm.weight"), GGML_TYPE_F32, 1, S, 0); k++;
            ADD(NM("ssm_out.weight"), q5, 2, VD, E); k++;
        } else {
            ADD(NM("attn_q.weight"), q4, 2, E, 2 * QD); k++;
            ADD(NM("attn_k.weight"), q4, 2, E, KD); k++;
            ADD(NM("attn_v.weight"), q6, 2, E, KD); k++;
            ADD(NM("attn_output.weight"), q4, 2, QD, E); k++;
            ADD(NM("attn_q_norm.weight"), GGML_TYPE_F32, 1, HD, 0); k++;
            ADD(NM("attn_k_norm.weight"), GGML_TYPE_F32, 1, HD, 0); k++;
        }
        ADD(NM("post_attention_norm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
        ADD(NM("ffn_gate.weight"), l == 1 ? q8 : q4, 2, E, FF); k++;
        ADD(NM("ffn_up.weight"), q4, 2, E, FF); k++;
        ADD(NM("ffn_down.weight"), q6, 2, FF, E); k++;
        if (l == L) {   /* the MTP block */
            ADD(NM("nextn.eh_proj.weight"), q8, 2, 2 * E, E); k++;
            ADD(NM("nextn.enorm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
            ADD(NM("nextn.hnorm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
            ADD(NM("nextn.shared_head_norm.weight"), GGML_TYPE_F32, 1, E, 0); k++;
            if (mtp == 2) {
                ADD(NM("nextn.draft_head.weight"), q6, 2, E, ND); k++;
                ADD(NM("nextn.draft_ids.weight"), GGML_TYPE_I32, 1, ND, 0); k++;
            }
        }
#undef NM
    }
#undef ADD
    FILE *f = fopen(path, "wb");
    if (!f)
        return 0;
    wr_u32(f, GGUF_MAGIC); wr_u32(f, 3);
    wr_u64(f, (uint64_t)nt); wr_u64(f, 21);
    k4_s(f, "general.architecture", "qwen35");
    k4_s(f, "general.name", "synthetic qwen35");
    k4_u(f, "qwen35.block_count", L + (mtp ? 1 : 0));
    k4_u(f, "qwen35.nextn_predict_layers", mtp ? 1 : 0);
    k4_u(f, "qwen35.context_length", (uint32_t)ctx);
    k4_u(f, "qwen35.embedding_length", E);
    k4_u(f, "qwen35.feed_forward_length", FF);
    k4_u(f, "qwen35.attention.head_count", NH);
    k4_u(f, "qwen35.attention.head_count_kv", NKV);
    k4_u(f, "qwen35.attention.key_length", HD);
    k4_u(f, "qwen35.attention.value_length", HD);
    k4_f(f, "qwen35.attention.layer_norm_rms_epsilon", 1e-6f);
    k4_f(f, "qwen35.rope.freq_base", 10000000.0f);
    k4_u(f, "qwen35.rope.dimension_count", ROT);
    wr_str(f, "qwen35.rope.dimension_sections"); wr_u32(f, GGUF_TYPE_ARRAY);
    wr_u32(f, GGUF_TYPE_INT32); wr_u64(f, 4);
    const int32_t sections[4] = { 11, 11, 10, 0 };
    fwrite(sections, 4, 4, f);
    k4_u(f, "qwen35.ssm.conv_kernel", CK);
    k4_u(f, "qwen35.ssm.state_size", S);
    k4_u(f, "qwen35.ssm.group_count", HK);
    k4_u(f, "qwen35.ssm.time_step_rank", HV);
    k4_u(f, "qwen35.ssm.inner_size", VD);
    k4_u(f, "qwen35.full_attention_interval", 4);
    uint64_t off = 0, offs[MAXT];
    for (int i = 0; i < nt; i++) {
        offs[i] = off;
        uint64_t ne = ts[i].d0 * (ts[i].nd > 1 ? ts[i].d1 : 1);
        uint64_t nb = ne / ggml_block_size(ts[i].type) * ggml_type_size(ts[i].type);
        off += (nb + 31) & ~(uint64_t)31;
    }
    for (int i = 0; i < nt; i++) {
        wr_str(f, ts[i].name); wr_u32(f, (uint32_t)ts[i].nd);
        wr_u64(f, ts[i].d0);
        if (ts[i].nd > 1) wr_u64(f, ts[i].d1);
        wr_u32(f, ts[i].type); wr_u64(f, offs[i]);
    }
    long pos = ftell(f);
    while (pos % 32) { fputc(0, f); pos++; }
    uint8_t *emb = NULL;   /* token_embd bytes, for the draft head rows */
    size_t emb_row = (size_t)E / ggml_block_size(q6) * ggml_type_size(q6);
    for (int i = 0; i < nt; i++) {
        uint64_t ne = ts[i].d0 * (ts[i].nd > 1 ? ts[i].d1 : 1);
        uint32_t bs = ggml_block_size(ts[i].type), tsz = ggml_type_size(ts[i].type);
        uint64_t nb = ne / bs * tsz;
        uint8_t *buf = calloc(1, (size_t)nb);
        if (!buf) { fclose(f); free(emb); return 0; }
        const char *nm = ts[i].name;
        size_t nl = strlen(nm);
        int is_a = nl > 6 && strcmp(nm + nl - 6, ".ssm_a") == 0;
        if (strstr(nm, "nextn.draft_ids")) {
            int32_t *ids = (int32_t *)buf;
            for (int j = 0; j < ND; j++)
                ids[j] = (j * 5 + 3) % V;
        } else if (strstr(nm, "nextn.draft_head")) {
            for (int j = 0; j < ND; j++)
                memcpy(buf + (size_t)j * emb_row,
                       emb + (size_t)((j * 5 + 3) % V) * emb_row, emb_row);
        } else if (ts[i].type == GGML_TYPE_F32) {
            float *fp = (float *)buf;
            for (uint64_t j = 0; j < ne; j++) {
                if (strstr(nm, "norm.weight"))
                    fp[j] = 1.0f + frand() * 0.2f;
                else if (is_a)
                    fp[j] = -(0.5f + frand() + 0.5f);   /* -exp(A_log) < 0 */
                else if (strstr(nm, "ssm_dt"))
                    fp[j] = frand() * 0.5f;
                else if (strstr(nm, "ssm_conv1d"))
                    fp[j] = frand() * 0.6f;
                else
                    fp[j] = frand() * 0.1f;
            }
        } else {
            for (uint64_t b = 0; b < ne / bs; b++) {
                uint8_t *blk = buf + b * tsz;
                for (uint32_t j = 0; j < tsz; j++)
                    blk[j] = rbyte();
                if (ts[i].type == GGML_TYPE_Q6_K) {
                    for (int j = 0; j < 16; j++)
                        blk[192 + j] = (uint8_t)(int8_t)(rbyte() % 15 - 7);
                    uint16_t d = f2h(0.001f + (frand() + 0.5f) * 0.004f);
                    memcpy(blk + 208, &d, 2);
                } else if (ts[i].type == GGML_TYPE_Q8_0) {
                    uint16_t d = f2h(0.0005f + (frand() + 0.5f) * 0.001f);
                    memcpy(blk, &d, 2);
                } else {   /* Q4_K / Q5_K: d, dmin, then scales and quants */
                    uint16_t d = f2h(0.002f + (frand() + 0.5f) * 0.006f);
                    uint16_t dm = f2h(0.001f + (frand() + 0.5f) * 0.003f);
                    memcpy(blk, &d, 2); memcpy(blk + 2, &dm, 2);
                }
            }
        }
        if (i == 0) {
            emb = malloc((size_t)nb);
            if (!emb) { fclose(f); free(buf); return 0; }
            memcpy(emb, buf, (size_t)nb);
        }
        fwrite(buf, 1, (size_t)nb, f);
        free(buf);
        uint64_t pad = ((nb + 31) & ~(uint64_t)31) - nb;
        for (uint64_t j = 0; j < pad; j++) fputc(0, f);
    }
    free(emb);
    fclose(f);
    return 1;
}

/* ---------------- check driver ---------------- */

static int argmaxf(const float *x, int n)
{
    int best = 0;
    for (int i = 1; i < n; i++)
        if (x[i] > x[best])
            best = i;
    return best;
}

static double max_diff(const float *a, const double *b, int n)
{
    double m = 0;
    for (int i = 0; i < n; i++) {
        double d = fabs((double)a[i] - b[i]);
        if (d > m)
            m = d;
    }
    return m;
}

/* steps positions 0..p-1 again, leaving a stateful model's recurrent state
 * where a step at p expects it */
static void replay_prefix(llm_engine *e, const int *tokens, int p)
{
    for (int i = 0; i < p; i++)
        llm_step(e, tokens[i], i, NULL);
}

static int run_checks(llm_engine *e, const char *label)
{
    const llm_cfg *c = llm_config(e);
    printf("== %s: %s embd=%d L=%d heads=%d/%d hd=%d ff=%d vocab=%d ctx=%d ==\n",
           label, llm_arch(e), c->n_embd, c->n_layers, c->n_head, c->n_head_kv,
           c->head_dim, c->n_ff, c->n_vocab, llm_ctx(e));
    int T = T_SEQ;
    int tokens[T_SEQ];
    tokens[0] = 1; tokens[1] = 5; tokens[2] = 9;
    float *li = malloc((size_t)T * c->n_vocab * 4);
    double *lr = malloc((size_t)c->n_vocab * 8);
    float *lb = malloc((size_t)c->n_vocab * 4);
    for (int p = 0; p < T; p++) {
        if (p >= T_PROMPT)
            tokens[p] = argmaxf(li + (size_t)(p - 1) * c->n_vocab, c->n_vocab);
        llm_step(e, tokens[p], p, li + (size_t)p * c->n_vocab);
        llm_ref_forward(e, tokens, p + 1, lr);
        char lbl[64];
        snprintf(lbl, sizeof(lbl), "logits pos %d vs double ref", p);
        report(lbl, max_diff(li + (size_t)p * c->n_vocab, lr, c->n_vocab),
               2e-3);
        if (p >= T_PROMPT) {
            /* tokens[p] came from float logits at p-1; the double ref for
             * p-1 is the last row of a p-token forward */
            llm_ref_forward(e, tokens, p, lr);
            int rr = 0;
            for (int i = 1; i < c->n_vocab; i++)
                if (lr[i] > lr[rr])
                    rr = i;
            snprintf(lbl, sizeof(lbl), "token pos %d vs ref argmax", p);
            ocheck(lbl, tokens[p] == rr);
        }
    }
    printf("sequence:");
    for (int p = 0; p < T; p++)
        printf(" %d", tokens[p]);
    printf("\n");
    for (int p = 0; p < T; p++) {
        llm_batch(e, tokens, p + 1, lb);
        char lbl[64];
        snprintf(lbl, sizeof(lbl), "batch==incr pos %d", p);
        double m = 0;
        for (int i = 0; i < c->n_vocab; i++) {
            double d = fabs((double)lb[i] - li[(size_t)p * c->n_vocab + i]);
            if (d > m)
                m = d;
        }
        report(lbl, m, 1e-5);
    }
    /* the two-token speculative step must match two incremental steps */
    float *lp = malloc((size_t)2 * c->n_vocab * 4);
    /* a stateful model (qwen35) continues from the recurrent state the steps
     * before left, so positions 0..p-1 are replayed ahead of a step at p */
    int stateful = strcmp(llm_arch(e), "qwen35") == 0;
    int multi = 1;
    for (int p = 0; p + 1 < T; p++) {
        if (stateful)
            replay_prefix(e, tokens, p);
        if (llm_pair(e, tokens[p], tokens[p + 1], p, lp) != 0) {
            printf("  (multi-token steps unsupported: pair/triple skipped)\n");
            multi = 0;
            break;
        }
        char lbl[64];
        double m = 0;
        for (int col = 0; col < 2; col++) {
            snprintf(lbl, sizeof(lbl), "pair==incr pos %d col %d", p, col);
            m = 0;
            for (int i = 0; i < c->n_vocab; i++) {
                double d = fabs((double)lp[(size_t)col * c->n_vocab + i] -
                                li[(size_t)(p + col) * c->n_vocab + i]);
                if (d > m)
                    m = d;
            }
            report(lbl, m, 1e-5);
        }
    }
    free(lp);
    /* the three-token speculative step must match three incremental steps
     * (always checked on stateful models: their rollback builds on it) */
    if (multi && (stateful ||
                  (getenv("LLM_SPEC_K") && atoi(getenv("LLM_SPEC_K")) >= 2))) {
        float *lt = malloc((size_t)3 * c->n_vocab * 4);
        for (int p = 0; p + 2 < T; p++) {
            if (stateful)
                replay_prefix(e, tokens, p);
            llm_triple(e, tokens[p], tokens[p + 1], tokens[p + 2], p, lt);
            for (int col = 0; col < 3; col++) {
                char lbl[64];
                snprintf(lbl, sizeof(lbl), "triple==incr pos %d col %d", p, col);
                double m = 0;
                for (int i = 0; i < c->n_vocab; i++) {
                    double d = fabs((double)lt[(size_t)col * c->n_vocab + i] -
                                    li[(size_t)(p + col) * c->n_vocab + i]);
                    if (d > m) m = d;
                }
                report(lbl, m, 1e-5);
            }
        }
        free(lt);
    }
    /* rollback: after a three-token step at p, keep its first n tokens and
     * step on; the step at p+n must see the state of n tokens, not three */
    if (multi && stateful) {
        float *lt = malloc((size_t)3 * c->n_vocab * 4);
        for (int p = 0; p + 2 < T; p++)
            for (int n = 1; n <= 3 && p + n < T; n++) {
                replay_prefix(e, tokens, p);
                llm_triple(e, tokens[p], tokens[p + 1], tokens[p + 2], p, lt);
                int rc = llm_keep(e, n);
                llm_step(e, tokens[p + n], p + n, lb);
                char lbl[64];
                snprintf(lbl, sizeof(lbl), "keep %d of 3 at pos %d, step on", n, p);
                double m = rc == 0 ? 0 : 1e9;
                for (int i = 0; i < c->n_vocab; i++) {
                    double d = fabs((double)lb[i] -
                                    li[(size_t)(p + n) * c->n_vocab + i]);
                    if (d > m) m = d;
                }
                report(lbl, m, 1e-5);
            }
        ocheck("keep refused without a multi-token step",
               llm_keep(e, 1) == -1);
        free(lt);
    }
    int want = argmaxf(li + (size_t)(T_PROMPT - 1) * c->n_vocab, c->n_vocab);
    int got = -1, ngot = 0;
    llm_params gp = { 0 };
    gp.max_tokens = 1;
    gp.out_ids = &got;
    gp.n_out_ids = &ngot;
    gp.out_ids_cap = 1;
    llm_stats gs;
    int grc = llm_generate_ids(e, tokens, T_PROMPT, &gp, &gs);
    const float *gl = li + (size_t)(T_PROMPT - 1) * c->n_vocab;
    ocheck("greedy generate~=logits argmax", grc == 0 && ngot == 1 &&
           got >= 0 && got < c->n_vocab && gl[got] >= gl[want] - 2e-3f);
    free(li); free(lr); free(lb);
    return 1;
}

/* Attention over many positions: with 4 query heads per KV head and plen
 * well past the kernel's stream count, every position stream runs several
 * rounds and the checked lengths straddle the points where the two halves of
 * a warp end unevenly. */
static void run_long_checks(llm_engine *e, const char *label)
{
    const llm_cfg *c = llm_config(e);
    printf("== %s: long sequence heads=%d/%d ctx=%d ==\n", label, c->n_head,
           c->n_head_kv, llm_ctx(e));
    static const int at[] = { 30, 31, 32, 33, 62, 63, 64, 65, T_LONG - 1 };
    int tokens[T_LONG];
    float *li = malloc((size_t)c->n_vocab * 4);
    double *lr = malloc((size_t)c->n_vocab * 8);
    unsigned k = 0;
    for (int p = 0; p < T_LONG; p++) {
        tokens[p] = (p * 37 + 11) % c->n_vocab;
        int want = k < sizeof(at) / sizeof(at[0]) && at[k] == p;
        llm_step(e, tokens[p], p, want ? li : NULL);
        if (!want)
            continue;
        llm_ref_forward(e, tokens, p + 1, lr);
        char lbl[64];
        snprintf(lbl, sizeof(lbl), "long logits pos %d vs double ref", p);
        report(lbl, max_diff(li, lr, c->n_vocab), 2e-3);
        k++;
    }
    free(li); free(lr);
}

/* Prompt KV reuse: every request must emit the ids of a fresh prefill
 * (LLM_KV_REUSE=0) while keeping exactly the expected prefix: the common
 * prefix with the previous prompt and output, short of the last prompt token
 * and of positions written by speculative steps. */
enum { R_A = 20, R_GEN = 12, R_KEEP = 6 };

typedef struct {
    const int *ids;
    int n, n_prompt;
    int bad;     /* > 0: the second draft of every bad-th proposal is wrong */
    int calls;
} ref_feed;

/* drafts the reference continuation, so every draft is accepted (unless
 * bad makes some of them wrong) */
static int ref_draft(void *user, const int *hist, int n, int *toks, int max_toks)
{
    ref_feed *r = user;
    (void)hist;
    int i = n - r->n_prompt, m = 0;
    int wrong = r->bad > 0 && r->calls++ % r->bad == 0;
    while (m < max_toks && i + m < r->n) {
        toks[m] = r->ids[i + m];
        if (wrong && m == (max_toks > 1 ? 1 : 0))
            toks[m] ^= 1;
        m++;
    }
    return m;
}

static int reuse_gen(llm_engine *e, const int *ids, int n, int *out,
                     llm_stats *st, ref_feed *draft)
{
    int n_out = 0;
    llm_params p = { 0 };
    p.max_tokens = R_GEN;
    p.out_ids = out;
    p.n_out_ids = &n_out;
    p.out_ids_cap = R_GEN;
    p.draft = draft ? ref_draft : NULL;
    p.draft_user = draft;
    if (llm_generate_ids(e, ids, n, &p, st))
        return -1;
    return n_out;
}

static void reuse_check(const char *what, int n_out, const int *out,
                        const int *ref, const llm_stats *st, int want)
{
    char lbl[96];
    snprintf(lbl, sizeof(lbl), "reuse %s: ids same as fresh", what);
    ocheck(lbl, n_out == R_GEN && !memcmp(out, ref, sizeof(int) * R_GEN));
    snprintf(lbl, sizeof(lbl), "reuse %s: %d cached (want %d)", what,
             st->prompt_cached, want);
    ocheck(lbl, st->prompt_cached == want);
}

static void run_reuse_checks(llm_engine *e, const char *label)
{
    int V = llm_config(e)->n_vocab;
    printf("== %s: prompt KV reuse ==\n", label);
    /* The expected prefix lengths below assume a single-column prefill, the
     * only case where a decode step writes what a fresh prefill would.  With
     * a multi-column prefill the kept prefix stops at the prompt's full
     * chunks, so pin LLM_PB=1 for these and check the default below. */
    const char *pb0 = getenv("LLM_PB");
    char pb_save[16] = "";
    if (pb0)
        snprintf(pb_save, sizeof(pb_save), "%s", pb0);
    setenv("LLM_PB", "1", 1);
    /* a: a prompt; c: a changed at position 7; b: an agent's next step, a
     * with the first R_KEEP ids of its output and R_KEEP new ids; d: b with
     * the first 4 ids of its output */
    enum { NB = R_A + 2 * R_KEEP, ND = NB + 4 };
    int a[R_A], c[R_A], b[NB], d[ND];
    int ra[R_GEN], rb[R_GEN], rc[R_GEN], rd[R_GEN], o[R_GEN];
    llm_stats st;
    for (int i = 0; i < R_A; i++)
        a[i] = c[i] = (i * 53 + 7) % V;
    c[7] = (c[7] + 1) % V;
    setenv("LLM_KV_REUSE", "0", 1);
    int ok = reuse_gen(e, a, R_A, ra, &st, NULL) == R_GEN;
    ocheck("reuse off: nothing cached", ok && st.prompt_cached == 0);
    memcpy(b, a, sizeof(a));
    memcpy(b + R_A, ra, R_KEEP * sizeof(int));
    for (int i = 0; i < R_KEEP; i++)
        b[R_A + R_KEEP + i] = (i * 29 + 3) % V;
    /* the new turn must break the match right after the kept output */
    b[R_A + R_KEEP] = (ra[R_KEEP] + 1) % V;
    ok &= reuse_gen(e, b, NB, rb, &st, NULL) == R_GEN;
    memcpy(d, b, sizeof(b));
    memcpy(d + NB, rb, 4 * sizeof(int));
    ok &= reuse_gen(e, d, ND, rd, &st, NULL) == R_GEN;
    ok &= reuse_gen(e, c, R_A, rc, &st, NULL) == R_GEN;
    ocheck("reuse off: fresh references", ok);
    unsetenv("LLM_KV_REUSE");

    int n = reuse_gen(e, a, R_A, o, &st, NULL);
    reuse_check("diverging prompt", n, o, ra, &st, 7);
    n = reuse_gen(e, a, R_A, o, &st, NULL);
    reuse_check("same prompt", n, o, ra, &st, R_A - 1);
    n = reuse_gen(e, b, NB, o, &st, NULL);
    reuse_check("prompt+output+turn", n, o, rb, &st, R_A + R_KEEP);
    llm_step(e, b[0], 0, NULL);
    n = reuse_gen(e, b, NB, o, &st, NULL);
    reuse_check("after llm_step", n, o, rb, &st, 0);
    /* with drafts of b's own output every multi-token step is accepted;
     * none of its positions may be kept (a machine without the multi-column
     * kernels decodes plainly, and then the whole output is kept) */
    ref_feed f = { rb, R_GEN, NB, 0, 0 };
    setenv("LLM_SPEC_FORCE", "1", 1);   /* also without multi-column kernels */
    n = reuse_gen(e, b, NB, o, &st, &f);
    unsetenv("LLM_SPEC_FORCE");
    reuse_check("speculative", n, o, rb, &st, NB - 1);
    int spec = st.spec_drafts > 0;
    printf("  (speculative decode %s)\n", spec ? "ran" : "unavailable");
    n = reuse_gen(e, d, ND, o, &st, NULL);
    reuse_check("after speculative", n, o, rd, &st, spec ? NB : ND - 1);

    /* default column count: a multi-column prefill rounds differently from a
     * single-column step, so the kept prefix must stop inside the prompt */
    if (pb0)
        setenv("LLM_PB", pb_save, 1);
    else
        unsetenv("LLM_PB");
    int rb_mc[R_GEN];
    /* the prefix above was written single-column: a column change drops it */
    n = reuse_gen(e, b, NB, o, &st, NULL);
    ocheck("reuse multi-col: column change drops the prefix",
           st.prompt_cached == 0);
    setenv("LLM_KV_REUSE", "0", 1);
    int ok_mc = reuse_gen(e, b, NB, rb_mc, &st, NULL) == R_GEN;
    unsetenv("LLM_KV_REUSE");
    n = reuse_gen(e, b, NB, o, &st, NULL);
    ocheck("reuse multi-col: ids same as fresh",
           ok_mc && n == R_GEN && !memcmp(o, rb_mc, sizeof(int) * R_GEN));
    ocheck("reuse multi-col: prefix stays in the prompt",
           st.prompt_cached > 0 && st.prompt_cached < NB);
}

/* MTP block (qwen35): its logits at each position must match the double
 * reference, the trunk having run through pos-1 with catch-up on */
static void run_mtp_checks(llm_engine *e, const char *label)
{
    const llm_cfg *c = llm_config(e);
    printf("== %s: MTP block ==\n", label);
    int tokens[T_SEQ];
    for (int p = 0; p < T_SEQ; p++)
        tokens[p] = (p * 37 + 11) % c->n_vocab;
    float *lm = malloc((size_t)c->n_vocab * 4);
    double *lr = malloc((size_t)c->n_vocab * 8);
    ocheck("MTP block loaded", llm_has_mtp(e) > 0 && llm_mtp(e, 1) == 0);
    for (int p = 0; p < T_SEQ; p++) {
        replay_prefix(e, tokens, p);
        int rc = llm_mtp_logits(e, tokens[p], p, lm);
        llm_ref_mtp(e, tokens, p + 1, lr);
        char lbl[64];
        snprintf(lbl, sizeof(lbl), "mtp logits pos %d vs double ref", p);
        report(lbl, rc == 0 ? max_diff(lm, lr, c->n_vocab) : 1e9, 2e-3);
    }
    /* position 0 again, the hidden row of a whole sequence still held:
     * nothing precedes position 0, so the block must read zeros */
    {
        int rc = llm_mtp_logits(e, tokens[0], 0, lm);
        llm_ref_mtp(e, tokens, 1, lr);
        report("mtp logits pos 0 after a sequence",
               rc == 0 ? max_diff(lm, lr, c->n_vocab) : 1e9, 2e-3);
    }
    /* after a three-token step that keeps n tokens, the block must read the
     * hidden row of the last kept one, its KV covering just the kept ones */
    float *lt = malloc((size_t)3 * c->n_vocab * 4);
    for (int p = 0; p + 2 < T_SEQ; p++)
        for (int n = 1; n <= 3 && p + n < T_SEQ; n++) {
            replay_prefix(e, tokens, p);
            llm_triple(e, tokens[p], tokens[p + 1], tokens[p + 2], p, lt);
            int rc = llm_keep(e, n);
            rc |= llm_mtp_logits(e, tokens[p + n], p + n, lm);
            llm_ref_mtp(e, tokens, p + n + 1, lr);
            char lbl[64];
            snprintf(lbl, sizeof(lbl), "mtp after keep %d of 3 at pos %d", n, p);
            report(lbl, rc == 0 ? max_diff(lm, lr, c->n_vocab) : 1e9, 2e-3);
        }
    free(lt);
    llm_mtp(e, 0);
    free(lm); free(lr);
}

static int mtp_gen(llm_engine *e, const int *ids, int n, int *out, int cap,
                   int (*draft)(void *, const int *, int, int *, int),
                   llm_stats *st)
{
    int n_out = 0;
    llm_params p = { 0 };
    p.max_tokens = cap;
    p.out_ids = out;
    p.n_out_ids = &n_out;
    p.out_ids_cap = cap;
    p.draft = draft;
    return llm_generate_ids(e, ids, n, &p, st) ? -1 : n_out;
}

/* drafting by the MTP block (with rollback of rejected drafts) must leave
 * the greedy output as it is; LLM_SPEC_FORCE runs the verify path without
 * the multi-column kernels the host sim lacks */
static void run_mtp_gen_checks(llm_engine *e, const char *label)
{
    printf("== %s: MTP drafting ==\n", label);
    int V = llm_config(e)->n_vocab;
    enum { NP = 10, NG = 24 };
    int prompt[NP], ref[NG], o[NG];
    for (int i = 0; i < NP; i++)
        prompt[i] = (i * 41 + 7) % V;
    llm_stats st;
    int nref = mtp_gen(e, prompt, NP, ref, NG, NULL, &st);
    setenv("LLM_SPEC_FORCE", "1", 1);
    for (int k = 1; k <= 2; k++) {
        setenv("LLM_SPEC_K", k == 1 ? "1" : "2", 1);
        int n = mtp_gen(e, prompt, NP, o, NG, llm_draft_mtp, &st);
        char lbl[96];
        snprintf(lbl, sizeof(lbl), "mtp drafts k=%d: ids same as plain greedy", k);
        ocheck(lbl, nref == NG && n == nref &&
               !memcmp(o, ref, sizeof(int) * (size_t)NG));
        snprintf(lbl, sizeof(lbl), "mtp drafts k=%d: verified (%d drafted, "
                 "%d accepted)", k, st.spec_drafts, st.spec_accepted);
        ocheck(lbl, st.spec_drafts > 0);
    }
    /* the synthetic MTP head guesses at random, so its drafts fail; drafts
     * replaying the reference (every third proposal partly wrong) take the
     * accept paths, with the MTP catch-up running alongside */
    llm_mtp(e, 1);
    for (int k = 1; k <= 2; k++) {
        setenv("LLM_SPEC_K", k == 1 ? "1" : "2", 1);
        ref_feed f = { ref, NG, NP, 3, 0 };
        int n_out = 0;
        llm_params p = { 0 };
        p.max_tokens = NG;
        p.out_ids = o;
        p.n_out_ids = &n_out;
        p.out_ids_cap = NG;
        p.draft = ref_draft;
        p.draft_user = &f;
        int rc = llm_generate_ids(e, prompt, NP, &p, &st);
        char lbl[96];
        snprintf(lbl, sizeof(lbl), "replayed drafts k=%d, catch-up on: ids "
                 "same (%d/%d accepted)", k, st.spec_accepted, st.spec_drafts);
        ocheck(lbl, rc == 0 && n_out == NG && st.spec_accepted > 0 &&
               st.spec_accepted < st.spec_drafts &&
               !memcmp(o, ref, sizeof(int) * (size_t)NG));
    }
    llm_mtp(e, 0);
    unsetenv("LLM_SPEC_K");
    unsetenv("LLM_SPEC_FORCE");
}

/* qwen35 prompt reuse (Tandem's agent checkpoints).  Agent step k resends
 * the whole prompt: the rules S, the actions A1..A(k-1), then this step's
 * observation O_k.  Every request must emit the ids of a fresh prefill and
 * resume where the policy says: one action behind the divergence point, at
 * the checkpoint before the last token of a re-sent prompt, at the live
 * state for a full continuation; never at a checkpoint left past a
 * divergence; with MTP drafting only where the MTP block's KV is covered. */
enum { CK_S = 20, CK_A = 4, CK_O = 8, CK_GEN = 8, CK_MAX = 64 };

typedef struct {
    int ids[CK_MAX];
    int n;
    int ref[CK_GEN];   /* the ids of a fresh prefill */
} ck_prompt;

static void ck_agent(ck_prompt *p, int k, int V)
{
    p->n = 0;
    for (int i = 0; i < CK_S; i++)
        p->ids[p->n++] = (i * 7 + 3) % V;
    for (int a = 1; a < k; a++)
        for (int j = 0; j < CK_A; j++)
            p->ids[p->n++] = (a * 31 + j * 11 + 5) % V;
    for (int j = 0; j < CK_O; j++)
        p->ids[p->n++] = (k * 17 + j * 13 + 101) % V;
}

static void ck_step(llm_engine *e, const char *what, const ck_prompt *p,
                    int want, int mtp)
{
    int o[CK_GEN];
    llm_stats st;
    int n = mtp_gen(e, p->ids, p->n, o, CK_GEN, mtp ? llm_draft_mtp : NULL, &st);
    char lbl[96];
    snprintf(lbl, sizeof(lbl), "ckpt %s: ids same as fresh", what);
    ocheck(lbl, n == CK_GEN && !memcmp(o, p->ref, sizeof(o)));
    snprintf(lbl, sizeof(lbl), "ckpt %s: %d cached (want %d)", what,
             st.prompt_cached, want);
    ocheck(lbl, st.prompt_cached == want);
}

static void run_ckpt_checks(llm_engine *e, const char *label)
{
    int V = llm_config(e)->n_vocab;
    printf("== %s: prompt reuse by checkpoints ==\n", label);
    /* A checkpoint holds what a fresh prefill computes only under a
     * single-column prefill, so pin LLM_PB=1 for these checks. */
    const char *pb0 = getenv("LLM_PB");
    char pb_save[16] = "";
    if (pb0)
        snprintf(pb_save, sizeof(pb_save), "%s", pb0);
    setenv("LLM_PB", "1", 1);
    ck_prompt ag[5], c, x, y, z;
    for (int k = 1; k <= 4; k++)
        ck_agent(&ag[k], k, V);
    /* x, then y diverging from it at 30, then z sharing 36 tokens with y */
    x.n = 34;
    for (int i = 0; i < x.n; i++)
        x.ids[i] = (i * 13 + 7) % V;
    y.n = 40;
    memcpy(y.ids, x.ids, 30 * sizeof(int));
    for (int i = 30; i < y.n; i++)
        y.ids[i] = (i * 19 + 200) % V;
    z.n = 40;
    memcpy(z.ids, y.ids, 36 * sizeof(int));
    for (int i = 36; i < z.n; i++)
        z.ids[i] = (i * 23 + 50) % V;
    /* fresh references; c continues ag[4] with all it ran (its output but
     * the last token) and three more tokens */
    llm_stats st;
    setenv("LLM_KV_REUSE", "0", 1);
    for (int k = 1; k <= 4; k++)
        mtp_gen(e, ag[k].ids, ag[k].n, ag[k].ref, CK_GEN, NULL, &st);
    c = ag[4];
    for (int i = 0; i < CK_GEN - 1; i++)
        c.ids[c.n++] = ag[4].ref[i];
    for (int i = 0; i < 3; i++)
        c.ids[c.n++] = (i * 29 + 77) % V;
    ck_prompt *fresh[] = { &c, &x, &y, &z };
    for (int i = 0; i < 4; i++)
        mtp_gen(e, fresh[i]->ids, fresh[i]->n, fresh[i]->ref, CK_GEN, NULL, &st);
    unsetenv("LLM_KV_REUSE");
    setenv("LLM_CKPT_MIN", "4", 1);

    llm_step(e, 0, 0, NULL);   /* start without anything kept */
    ck_step(e, "agent step 1", &ag[1], 0, 0);
    ck_step(e, "agent step 2", &ag[2], 0, 0);
    ck_step(e, "agent step 3", &ag[3], CK_S, 0);
    ck_step(e, "agent step 4", &ag[4], CK_S + CK_A, 0);
    ck_step(e, "step 4 re-sent", &ag[4], ag[4].n - 1, 0);
    ck_step(e, "full continuation", &c, ag[4].n + CK_GEN - 1, 0);
    llm_step(e, 0, 0, NULL);
    ck_step(e, "after llm_step", &ag[4], 0, 0);

    llm_step(e, 0, 0, NULL);
    ck_step(e, "x", &x, 0, 0);
    ck_step(e, "y diverging at 30", &y, 0, 0);
    ck_step(e, "z, x's checkpoint at 33 stale", &z, 30, 0);

    /* MTP drafting resumes only where its block's KV is covered */
    setenv("LLM_SPEC_FORCE", "1", 1);
    llm_step(e, 0, 0, NULL);
    ck_step(e, "plain step 1", &ag[1], 0, 0);
    ck_step(e, "plain step 2", &ag[2], 0, 0);
    ck_step(e, "mtp step 3, no MTP KV kept", &ag[3], 0, 1);
    ck_step(e, "mtp step 4", &ag[4], CK_S + CK_A, 1);
    ck_step(e, "plain step 4 re-sent", &ag[4], ag[4].n - 1, 0);
    unsetenv("LLM_SPEC_FORCE");
    unsetenv("LLM_CKPT_MIN");
    if (pb0)
        setenv("LLM_PB", pb_save, 1);
    else
        unsetenv("LLM_PB");
}

static void resolve_cubin(const char *arg, char *path, size_t cap)
{
    size_t alen = strlen(arg);
    if ((alen > 6 && strcmp(arg + alen - 6, ".cubin") == 0) ||
        (alen > 7 && strcmp(arg + alen - 7, ".fatbin") == 0) ||
        (alen > 5 && strcmp(arg + alen - 5, ".a100") == 0) ||
        (alen > 4 && strcmp(arg + alen - 4, ".q8b") == 0))
        snprintf(path, cap, "%s", arg);
    else
        snprintf(path, cap, "%s/ops.cubin", arg);
}

static int selftest(const char *cubin_arg)
{
    char cubin[512];
    resolve_cubin(cubin_arg, cubin, sizeof(cubin));
    for (int fi = 0; fi < N_FAM; fi++) {
        for (int q = 0; q < 2; q++) {
            char path[128];
            snprintf(path, sizeof(path), "llm_selftest_%s_%s.gguf",
                     fams[fi].arch, q ? "quant" : "f32");
            lcg = 777;
            if (!syn_write(&fams[fi], path, q)) {
                printf("cannot write %s\n", path);
                return 1;
            }
            llm_engine *e = llm_load(path, cubin, T_SEQ);
            if (!e) {
                printf("load failed: %s\n", path);
                return 1;
            }
            char label[96];
            snprintf(label, sizeof(label), "%s %s", fams[fi].arch,
                     q ? "quantized (Q4_K/Q6_K/F32)" : "F32");
            run_checks(e, label);
            llm_free(e);
            remove(path);
        }
    }
    for (int q = 0; q < 2; q++) {
        const char *path = "llm_selftest_gemma4.gguf";
        lcg = 777;
        if (!syn4_write(path, q)) {
            printf("cannot write %s\n", path);
            return 1;
        }
        llm_engine *e = llm_load(path, cubin, T_SEQ);
        if (!e) {
            printf("load failed: %s\n", path);
            return 1;
        }
        run_checks(e, q ? "gemma4 quantized" : "gemma4 F32");
        llm_free(e);
        remove(path);
    }
    for (int q = 0; q < 2; q++) {
        const char *path = "llm_selftest_qwen35.gguf";
        lcg = 777;
        if (!syn35_write(path, q, T_SEQ, 1)) {
            printf("cannot write %s\n", path);
            return 1;
        }
        llm_engine *e = llm_load(path, cubin, T_SEQ);
        if (!e) {
            printf("load failed: %s\n", path);
            return 1;
        }
        const char *lbl = q ? "qwen35 quantized (Q4_K/Q5_K/Q6_K/Q8_0/F32)" :
                              "qwen35 F32";
        run_checks(e, lbl);
        run_mtp_checks(e, lbl);
        llm_free(e);
        remove(path);
    }
    T_H = 4 * T_KV;
    T_CTX = T_LONG;
    for (int q = 0; q < 2; q++) {
        const char *path = "llm_selftest_long.gguf";
        lcg = 777;
        if (!syn_write(&fams[0], path, q)) {
            printf("cannot write %s\n", path);
            return 1;
        }
        llm_engine *e = llm_load(path, cubin, T_LONG);
        if (!e) {
            printf("load failed: %s\n", path);
            return 1;
        }
        run_long_checks(e, q ? "llama quantized" : "llama F32");
        run_reuse_checks(e, q ? "llama quantized" : "llama F32");
        llm_free(e);
        remove(path);
    }
    /* the recurrent state over a long sequence */
    for (int q = 0; q < 2; q++) {
        const char *path = "llm_selftest_qwen35_long.gguf";
        lcg = 777;
        /* the quantized model also carries a trimmed draft head */
        if (!syn35_write(path, q, T_LONG, q ? 2 : 1)) {
            printf("cannot write %s\n", path);
            return 1;
        }
        llm_engine *e = llm_load(path, cubin, T_LONG);
        if (!e) {
            printf("load failed: %s\n", path);
            return 1;
        }
        run_long_checks(e, q ? "qwen35 quantized" : "qwen35 F32");
        run_mtp_gen_checks(e, q ? "qwen35 quantized, draft head" : "qwen35 F32");
        run_ckpt_checks(e, q ? "qwen35 quantized" : "qwen35 F32");
        llm_free(e);
        remove(path);
    }
    T_H = 4;
    T_CTX = T_SEQ;
    printf("selftest: %d passed, %d failed\n", n_pass, n_fail);
    return n_fail ? 1 : 0;
}

/* ---------------- generation ---------------- */

static char reply[65536];
static size_t reply_len;

static int print_cb(const char *piece, int32_t id, void *user)
{
    (void)id; (void)user;
    size_t l = strlen(piece);
    fwrite(piece, 1, l, stdout);
    fflush(stdout);
    if (reply_len + l < sizeof(reply)) {
        memcpy(reply + reply_len, piece, l);
        reply_len += l;
        reply[reply_len] = 0;
    }
    return 0;
}

/* Tokens the rendered chat prompt takes, plus one for a template BOS. */
static int chat_prompt_len(llm_engine *e, const tok_msg *msgs, int n)
{
    static char text[65536];
    static int32_t ids[65536];
    tok *t = llm_tokenizer(e);
    int n_ids;

    if (!t || tok_chat(t, llm_chat_style(e), msgs, n, 1, text,
                       sizeof(text)) < 0)
        return -1;
    n_ids = tok_encode(t, text, ids, 65536);
    if (n_ids < 0)
        return -1;
    return n_ids + 1;
}

static void print_stats(const llm_stats *st)
{
    const char *fin = st->finish == LLM_FINISH_STOP ? "stop" :
                      st->finish == LLM_FINISH_ABORT ? "abort" : "length";
    char cached[32] = "";
    if (st->prompt_cached)
        snprintf(cached, sizeof(cached), " (%d cached)", st->prompt_cached);
    printf("\n[%d prompt tok%s, %d gen tok, prefill %.0f ms, decode %.0f ms"
           " (%.2f tok/s), finish=%s]\n",
           st->prompt_tokens, cached, st->gen_tokens, st->prefill_ms,
           st->decode_ms,
           st->decode_ms > 0 ? st->decode_steps * 1000.0 / st->decode_ms : 0.0,
           fin);
    if (st->spec_drafts)
        printf("llm: spec draft %d, accepted %d (%.1f%%)\n", st->spec_drafts,
               st->spec_accepted,
               100.0 * st->spec_accepted / st->spec_drafts);
}

/* ---------------- long-context multi-turn dialogue ---------------- */

static char dlg_reply[65536];
static size_t dlg_len;
static int dlg_capture(const char *piece, int32_t id, void *user)
{
    (void)id; (void)user;
    size_t l = strlen(piece);
    if (dlg_len + l < sizeof(dlg_reply)) {
        memcpy(dlg_reply + dlg_len, piece, l);
        dlg_len += l;
        dlg_reply[dlg_len] = 0;
    }
    return 0;
}

/* --dialog "turn1||turn2||...": a growing conversation, each turn's prompt is
 * the whole history (long context); prefill resumes after the KV prefix kept
 * from the turn before unless LLM_KV_REUSE=0.  Two passes - spec off then on - must
 * produce identical assistant text; the on pass reports the per-turn draft
 * hit rate.  LLM_SPEC_K selects 1 (two-token) or 2 (three-token) verification. */
static int run_dialog(llm_engine *e, const char *turns, const char *system,
                      llm_params *p)
{
    char *buf = NULL;
    if (turns[0] == '@') {
        FILE *f = fopen(turns + 1, "rb");
        if (!f) { printf("dialog: cannot open %s\n", turns + 1); return 1; }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        buf = malloc((size_t)sz + 1);
        sz = (long)fread(buf, 1, (size_t)sz, f);
        buf[sz] = 0;
        fclose(f);
        while (sz > 0 && (buf[sz-1] == '\n' || buf[sz-1] == '\r')) buf[--sz] = 0;
    } else {
        buf = strdup(turns);
    }
    const char *turn[32];
    int nt = 0;
    for (char *q = buf; *q && nt < 32; ) {
        turn[nt++] = q;
        char *sep = strstr(q, "||");
        if (!sep) break;
        *sep = 0;
        q = sep + 2;
    }
    char *ref[32] = { 0 };
    int bad = 0;
    long tot_draft = 0, tot_acc = 0;
    for (int pass = 0; pass < 2; pass++) {
        llm_lookup look;
        memset(&look, 0, sizeof(look));
        p->draft = pass ? llm_draft_lookup : NULL;
        p->draft_user = &look;
        p->temperature = 0;
        tok_msg msgs[64];
        int n_msg = 0;
        char *sysbuf = NULL;
        const char *sys = system;
        if (system && system[0] == '@') {
            FILE *f = fopen(system + 1, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                fseek(f, 0, SEEK_SET);
                sysbuf = malloc((size_t)sz + 1);
                sz = (long)fread(sysbuf, 1, (size_t)sz, f);
                sysbuf[sz] = 0;
                fclose(f);
                while (sz > 0 && (sysbuf[sz-1] == '\n' || sysbuf[sz-1] == '\r'))
                    sysbuf[--sz] = 0;
                sys = sysbuf;
            }
        }
        if (sys && *sys) {
            msgs[n_msg].role = "system";
            msgs[n_msg].content = sys;
            n_msg++;
        }
        long pd = 0, pa = 0;
        for (int t = 0; t < nt; t++) {
            msgs[n_msg].role = "user";
            msgs[n_msg].content = turn[t];
            n_msg++;
            dlg_len = 0;
            dlg_reply[0] = 0;
            llm_stats st;
            if (llm_chat(e, msgs, n_msg, p, dlg_capture, NULL, &st)) {
                free(buf);
                return 1;
            }
            msgs[n_msg].role = "assistant";
            msgs[n_msg].content = strdup(dlg_reply);
            n_msg++;
            double rate = st.spec_drafts ?
                          100.0 * st.spec_accepted / st.spec_drafts : 0.0;
            printf("dialog pass %d turn %d ctx %d decode %.0f ms %.2f tok/s "
                   "draft %d accepted %d (%.1f%%) prefill %.0f ms cached %d\n",
                   pass, t, st.prompt_tokens, st.decode_ms,
                   st.decode_ms > 0 ? st.decode_steps * 1000.0 / st.decode_ms : 0.0,
                   st.spec_drafts, st.spec_accepted, rate, st.prefill_ms,
                   st.prompt_cached);
            if (pass) {
                pd += st.spec_drafts;
                pa += st.spec_accepted;
                if (!ref[t] || strcmp(ref[t], dlg_reply))
                    bad++;
            } else {
                ref[t] = strdup(dlg_reply);
            }
        }
        if (pass) {
            tot_draft = pd;
            tot_acc = pa;
        }
        for (int i = 0; i < n_msg; i++)
            if (msgs[i].role && !strcmp(msgs[i].role, "assistant"))
                free((void *)msgs[i].content);
        free(sysbuf);
    }
    printf("dialog: %d turns, spec draft %ld accepted %ld (%.1f%%), text %s\n",
           nt, tot_draft, tot_acc,
           tot_draft ? 100.0 * tot_acc / tot_draft : 0.0,
           bad ? "DIFFER" : "same");
    for (int t = 0; t < nt; t++)
        free(ref[t]);
    free(buf);
    return bad != 0;
}

/* ---------------- speculative decode A/B ---------------- */

/* test draft source: replays the ids of an earlier greedy pass, with every
 * bad-th proposal made wrong so the reject path runs too */
typedef struct {
    const int *ids;
    int n, n_prompt, bad;
    long calls;
} replay;

static int replay_draft(void *user, const int *hist, int n, int *toks, int max_toks)
{
    replay *r = user;
    (void)hist;
    int i = n - r->n_prompt, m = 0;
    while (m < max_toks && i + m < r->n) {
        int d = r->ids[i + m];
        if (m == 0 && r->bad > 0 && r->calls++ % r->bad == 0)
            d = d > 0 ? d - 1 : 1;
        toks[m++] = d;
    }
    return m;
}

/* LLM_SPEC_AB="off,0,2,lk,off": greedy passes over the one loaded model,
 * timed side by side.  "off" is the plain decode, "lk" drafts by prompt
 * lookup; a number N replays the first pass's ids as drafts with every Nth
 * one wrong (0: none wrong).  A trailing 'p' profiles the pass.  The first pass must be "off" (it records the ids)
 * and every later pass must emit the same ids.  The prompt is msgs (chat
 * template) when n_msg > 0, else the raw ids. */
static int spec_ab(llm_engine *e, const char *spec, const tok_msg *msgs,
                   int n_msg, const int *ids, int n_ids, llm_params *p)
{
    int cap = p->max_tokens, n_ref = 0, n_out = 0, n_prompt = 0, bad_ids = 0;
    int *ref = malloc((size_t)cap * sizeof(int));
    int *out = malloc((size_t)cap * sizeof(int));
    if (!ref || !out)
        return 1;
    p->temperature = 0;
    p->out_ids_cap = cap;
    const char *q = spec;
    for (int pass = 0; *q; pass++) {
        int off = !strncmp(q, "off", 3), lk = !strncmp(q, "lk", 2);
        long bad = 0;
        if (off) {
            q += 3;
        } else if (lk && pass) {
            q += 2;
            /* optional column count: lk2 = two-token, lk3 = three-token */
            if (*q == '2') { setenv("LLM_SPEC_K", "1", 1); q++; }
            else if (*q == '3') { setenv("LLM_SPEC_K", "2", 1); q++; }
        } else {
            char *end;
            bad = strtol(q, &end, 10);
            if (end == q || bad < 0 || pass == 0) {
                printf("spec_ab: bad pass list '%s'\n", spec);
                return 1;
            }
            q = end;
        }
        int prof = *q == 'p';
        q += prof;
        if (*q == ',')
            q++;
        else if (*q) {
            printf("spec_ab: bad pass list '%s'\n", spec);
            return 1;
        }
        replay r = { ref, n_ref, n_prompt, (int)bad, 0 };
        llm_lookup look;
        memset(&look, 0, sizeof(look));
        p->draft = off ? NULL : lk ? llm_draft_lookup : replay_draft;
        p->draft_user = lk ? (void *)&look : (void *)&r;
        p->out_ids = pass ? out : ref;
        p->n_out_ids = pass ? &n_out : &n_ref;
        *p->n_out_ids = 0;
        llm_set_prof(prof);
        llm_stats st;
        int rc = n_msg > 0 ?
                 llm_chat(e, msgs, n_msg, p, pass ? NULL : print_cb, NULL, &st) :
                 llm_generate_ids(e, ids, n_ids, p, &st);
        if (rc)
            return 1;
        if (!pass) {
            n_prompt = st.prompt_tokens;
            printf("\n");
        }
        int same = !pass || (n_out == n_ref &&
                             !memcmp(out, ref, (size_t)n_ref * sizeof(int)));
        bad_ids += !same;
        char label[32];
        if (off)
            snprintf(label, sizeof(label), "off");
        else if (lk)
            snprintf(label, sizeof(label), "lookup k%s",
                     getenv("LLM_SPEC_K") && atoi(getenv("LLM_SPEC_K")) >= 2 ? "3" : "2");
        else
            snprintf(label, sizeof(label), "replay/%ld", bad);
        printf("spec_ab %d %-10s prefill %.0f ms decode %.1f ms %.2f tok/s "
               "draft %d accepted %d ids %s\n", pass, label, st.prefill_ms,
               st.decode_ms,
               st.decode_ms > 0 ? st.decode_steps * 1000.0 / st.decode_ms : 0.0,
               st.spec_drafts, st.spec_accepted, same ? "same" : "DIFFER");
    }
    llm_set_prof(0);
    free(ref);
    free(out);
    return bad_ids != 0;
}

int llm_server_main(int argc, char **argv);

int main(int argc, char **argv)
{
    const char *mode = NULL, *model = NULL, *cubin = "ops.cubin";
    const char *gid_spec = NULL;
    const char *dialog_turns = NULL;
    int gid_max = 0;
    const char *prompt = "Give me a short introduction to large language models.";
    const char *system = NULL;
    int tokens = 64, ctx = 0, prof = 0, turn = 0, server = 0, port = 8080;
    int tokens_set = 0;
    llm_params p;
    memset(&p, 0, sizeof(p));
    p.max_tokens = 64;
    const char *stops[8];
    int n_stop = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--synth") && i + 1 < argc) {
            const char *ev;
            if ((ev = getenv("SYN_E"))) T_E = atoi(ev);
            if ((ev = getenv("SYN_L"))) T_L = atoi(ev);
            if ((ev = getenv("SYN_KV"))) T_KV = atoi(ev);
            if ((ev = getenv("SYN_HD"))) T_HD = atoi(ev);
            if ((ev = getenv("SYN_FF"))) T_FF = atoi(ev);
            if ((ev = getenv("SYN_V"))) T_V = atoi(ev);
            T_H = 4 * T_KV;
            T_CTX = T_SEQ;
            if ((ev = getenv("SYN_CTX"))) T_CTX = atoi(ev);
            if (T_L > 64 || T_E <= 0 || T_V <= 0) {
                printf("synth: bad shape\n");
                return 1;
            }
            int ok = syn_write(&fams[0], argv[i + 1], 1);
            printf("synth: %s E=%d L=%d FF=%d V=%d ctx=%d ok=%d\n",
                   argv[i + 1], T_E, T_L, T_FF, T_V, T_CTX, ok);
            return ok ? 0 : 1;
        }
        if (!strcmp(argv[i], "--synth4") && i + 1 < argc) {
            lcg = 777;
            int ok = syn4_write(argv[i + 1], 1);
            printf("synth4: %s ok=%d\n", argv[i + 1], ok);
            return ok ? 0 : 1;
        }
        if (!strcmp(argv[i], "--selftest") && i + 1 < argc) {
            mode = "selftest"; cubin = argv[++i];
        } else if (!strcmp(argv[i], "--gen") && i + 1 < argc) {
            mode = "gen"; model = argv[++i];
        } else if (!strcmp(argv[i], "--gen-ids") && i + 3 < argc) {
            mode = "genids";
            model = argv[++i];
            gid_spec = argv[++i];
            gid_max = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--raw") && i + 1 < argc) {
            mode = "raw"; model = argv[++i];
        } else if (!strcmp(argv[i], "--dialog") && i + 1 < argc) {
            mode = "dialog"; model = argv[i + 1];
            dialog_turns = argv[i + 2 < argc ? i + 2 : i + 1];
            i += 2;
        } else if (!strcmp(argv[i], "-s"))
            server = 1;
        else if (!strcmp(argv[i], "--port") && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cubin") && i + 1 < argc)
            cubin = argv[++i];
        else if (!strcmp(argv[i], "--prompt") && i + 1 < argc)
            prompt = argv[++i];
        else if (!strcmp(argv[i], "--system") && i + 1 < argc)
            system = argv[++i];
        else if (!strcmp(argv[i], "--tokens") && i + 1 < argc) {
            tokens = atoi(argv[++i]);
            tokens_set = 1;
        } else if (!strcmp(argv[i], "--ctx") && i + 1 < argc)
            ctx = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--temp") && i + 1 < argc)
            p.temperature = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--top-p") && i + 1 < argc)
            p.top_p = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--top-k") && i + 1 < argc)
            p.top_k = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            p.seed = (uint64_t)strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--stop") && i + 1 < argc && n_stop < 8)
            stops[n_stop++] = argv[++i];
        else if (!strcmp(argv[i], "--prof"))
            prof = 1;
        else if (!strcmp(argv[i], "--ignore-eos"))
            llm_set_ignore_eos(1);
        else if (!strcmp(argv[i], "--turn"))
            turn = 1;
        else if (!model && argv[i][0] != '-')
            model = argv[i];
        else {
            printf("unknown arg: %s\n", argv[i]);
            return 1;
        }
    }
    if (!mode && !model) {
        printf("usage: llm <model.gguf> [options]          interactive chat\n"
               "       llm <model.gguf> -s [--port N]      OpenAI HTTP server\n"
               "       llm --selftest <cubin-dir|file>\n"
               "       llm --gen <model.gguf> [--cubin path] [--prompt text]\n"
               "           [--system text] [--turn] [--tokens N] [--ctx N]\n"
               "           [--temp F] [--top-p F] [--top-k N] [--seed N]\n"
               "           [--stop S] [--prof] [--ignore-eos]\n"
               "       llm --raw <model.gguf> --prompt text [options]\n");
        return 1;
    }
    if (mode && !strcmp(mode, "genids")) {
        int ids[512], nid = 0;
        const char *q = gid_spec;
        while (*q && nid < 512) {
            ids[nid++] = (int)strtol(q, (char **)&q, 10);
            if (*q == ',') q++;
        }
        llm_engine *e = llm_load(model, cubin, ctx);
        if (!e) { printf("genids: load failed\n"); return 1; }
        llm_set_ignore_eos(1);
        p.max_tokens = gid_max;
        const char *ab = getenv("LLM_SPEC_AB");
        if (ab && *ab) {
            int rc = spec_ab(e, ab, NULL, 0, ids, nid, &p);
            llm_free(e);
            return rc;
        }
        int *out = malloc((size_t)gid_max * sizeof(int));
        int nout = 0;
        p.out_ids = out;
        p.n_out_ids = &nout;
        p.out_ids_cap = gid_max;
        llm_stats st;
        int rc = llm_generate_ids(e, ids, nid, &p, &st);
        printf("genids: rc=%d prompt=%d out=%d decode %.1f ms (%.2f tok/s)\n",
               rc, nid, nout, st.decode_ms,
               st.decode_ms > 0 ? nout * 1000.0 / st.decode_ms : 0.0);
        printf("ids:");
        for (int i = 0; i < nout; i++) printf(" %d", out[i]);
        printf("\n");
        if (st.spec_drafts)
            printf("llm: spec draft %d, accepted %d\n", st.spec_drafts,
                   st.spec_accepted);
        free(out);
        llm_free(e);
        return rc;
    }
    if (mode && !strcmp(mode, "dialog")) {
        char cp[512];
        resolve_cubin(cubin, cp, sizeof(cp));
        llm_set_ignore_eos(1);
        p.max_tokens = tokens;
        llm_engine *e = llm_load(model, cp, ctx);
        if (!e) return 1;
        int rc = run_dialog(e, dialog_turns, system, &p);
        llm_free(e);
        return rc;
    }
    if (mode && !strcmp(mode, "selftest"))
        return selftest(cubin);
    if (server) {
        char portstr[16], ctxstr[16];
        snprintf(portstr, sizeof(portstr), "%d", port);
        snprintf(ctxstr, sizeof(ctxstr), "%d", ctx);
        char *sargv[8];
        int sn = 0;
        sargv[sn++] = (char *)"llm_server";
        sargv[sn++] = (char *)model;
        sargv[sn++] = (char *)"--cubin";
        sargv[sn++] = (char *)cubin;
        sargv[sn++] = (char *)"--port";
        sargv[sn++] = portstr;
        sargv[sn++] = (char *)"--ctx";
        sargv[sn++] = ctxstr;
        return llm_server_main(sn, sargv);
    }
    char cubin_path[512];
    resolve_cubin(cubin, cubin_path, sizeof(cubin_path));
    llm_set_prof(prof);
    if (!mode && !tokens_set)
        tokens = 512;   /* interactive default */
    p.max_tokens = tokens;
    p.stop = stops;
    p.n_stop = n_stop;
    /* LLM_SPEC=1: greedy decode drafts by prompt lookup; LLM_SPEC=mtp: by
     * the model's MTP block (qwen35) */
    llm_lookup look;
    memset(&look, 0, sizeof(look));
    const char *spec = getenv("LLM_SPEC");
    if (spec && spec[0] == '1') {
        p.draft = llm_draft_lookup;
        p.draft_user = &look;
    }
    llm_engine *e = llm_load(model, cubin_path, ctx);
    if (!e)
        return 1;
    if (spec && !strcmp(spec, "mtp")) {
        if (llm_has_mtp(e))
            p.draft = llm_draft_mtp;
        else
            printf("llm: LLM_SPEC=mtp: the model has no MTP block\n");
    }
    llm_stats st;
    if (mode && !strcmp(mode, "raw")) {
        if (llm_complete(e, prompt, 1, &p, print_cb, NULL, &st))
            return 1;
        print_stats(&st);
        llm_free(e);
        return 0;
    }
    tok_msg msgs[64];
    int n_msg = 0;
    if (system) {
        msgs[n_msg].role = "system";
        msgs[n_msg].content = system;
        n_msg++;
    }
    if (mode && !turn) {
        msgs[n_msg].role = "user";
        msgs[n_msg].content = prompt;
        n_msg++;
        const char *ab = getenv("LLM_SPEC_AB");
        if (ab && *ab) {
            int rc = spec_ab(e, ab, msgs, n_msg, NULL, 0, &p);
            llm_free(e);
            return rc;
        }
        if (llm_chat(e, msgs, n_msg, &p, print_cb, NULL, &st))
            return 1;
        print_stats(&st);
        llm_free(e);
        return 0;
    }
    /* interactive multi-turn: read user lines, keep as much history as
     * the context holds (oldest exchanges are dropped first) */
    int ctx_n = llm_ctx(e);
    int first = n_msg;   /* index of the oldest non-system message */
    if (!tokens_set && tokens > ctx_n / 2)
        tokens = ctx_n / 2;
    printf("%s (%s, ctx %d) — type exit/quit to leave\n",
           llm_name(e), llm_arch(e), llm_ctx(e));
    static char replies[32][8192];
    static char lines[32][4096];
    char line[4096];
    int n_turn = 0;
    for (;;) {
        printf("user> ");
        fflush(stdout);
        if (console_getline(line, sizeof(line)) < 0)
            break;
        size_t l = strlen(line);
        if (!strcmp(line, "exit") || !strcmp(line, "quit"))
            break;
        if (!l)
            continue;
        while (n_msg + 2 > 64) {
            memmove(&msgs[first], &msgs[first + 2],
                    (size_t)(n_msg - first - 2) * sizeof(msgs[0]));
            n_msg -= 2;
        }
        int slot = n_turn % 32;
        snprintf(lines[slot], sizeof(lines[slot]), "%s", line);
        msgs[n_msg].role = "user";
        msgs[n_msg].content = lines[slot];
        n_msg++;
        int need = chat_prompt_len(e, msgs, n_msg);
        while (need > 0 && need + tokens > ctx_n && n_msg - first >= 3) {
            memmove(&msgs[first], &msgs[first + 2],
                    (size_t)(n_msg - first - 2) * sizeof(msgs[0]));
            n_msg -= 2;
            need = chat_prompt_len(e, msgs, n_msg);
        }
        if (need < 0 || need >= ctx_n) {
            printf("llm: message does not fit ctx %d\n", ctx_n);
            n_msg--;
            continue;
        }
        p.max_tokens = tokens < ctx_n - need ? tokens : ctx_n - need;
        reply_len = 0;
        reply[0] = 0;
        memset(&look, 0, sizeof(look));
        if (llm_chat(e, msgs, n_msg, &p, print_cb, NULL, &st))
            break;
        print_stats(&st);
        snprintf(replies[slot], sizeof(replies[slot]), "%s", reply);
        msgs[n_msg].role = "assistant";
        msgs[n_msg].content = replies[slot];
        n_msg++;
        n_turn++;
    }
    llm_free(e);
    return 0;
}