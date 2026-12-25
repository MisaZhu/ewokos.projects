/*
 * backends/vk/main.c - kudacc-vk: portable Vulkan 1.1 SPIR-V backend for kudacc.
 *
 * Consumes the kmeta sidecar emitted by kudacc (GLSL ES 3.10 + parameter/shape
 * metadata), validates it against the kmeta semantic contract (C01..C15),
 * rewrites each compute shader to Vulkan 1.1 GLSL 450 (with specialization-
 * constant local_size and a single layout(push_constant) block), compiles via
 * glslc to SPIR-V, and packs a portable KVK1 image (.kvk) for any Vulkan 1.1
 * compute device.
 *
 * Usage: kudacc-vk <input.kmeta> -o <output.kvk> [--report <file>] [--caps]
 */
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kmeta.h"
#include "kcaps.h"
#include "kmeta_contract.h"
#include "vk_kuda_image.h"

/* Compile-time ABI lock between kmeta.h and the freestanding vk_kuda_image.h */
typedef char vk_kuda_name_abi_ok[(VK_KUDA_NAME_MAX == KMETA_NAME_MAX) ? 1 : -1];
typedef char vk_kuda_params_abi_ok[(VK_KUDA_MAX_PARAMS == KMETA_MAX_PARAMS) ? 1 : -1];
typedef char vk_kuda_ssbo_abi_ok[(VK_KUDA_MAX_SSBO == KMETA_MAX_SSBO) ? 1 : -1];
typedef char vk_kuda_param_size_ok[(sizeof(struct vk_kuda_param) == sizeof(struct kmeta_param)) ? 1 : -1];
typedef char vk_kuda_param_layout_ok[
    (offsetof(struct vk_kuda_param, ordinal) == offsetof(struct kmeta_param, ordinal) &&
     offsetof(struct vk_kuda_param, kind) == offsetof(struct kmeta_param, kind) &&
     offsetof(struct vk_kuda_param, size) == offsetof(struct kmeta_param, size) &&
     offsetof(struct vk_kuda_param, offset) == offsetof(struct kmeta_param, offset) &&
     offsetof(struct vk_kuda_param, elem_size) == offsetof(struct kmeta_param, elem_size) &&
     offsetof(struct vk_kuda_param, elem_base) == offsetof(struct kmeta_param, elem_base) &&
     offsetof(struct vk_kuda_param, flags) == offsetof(struct kmeta_param, flags) &&
     offsetof(struct vk_kuda_param, binding) == offsetof(struct kmeta_param, binding) &&
     offsetof(struct vk_kuda_param, uniform_dword) == offsetof(struct kmeta_param, uniform_dword) &&
     offsetof(struct vk_kuda_param, reserved) == offsetof(struct kmeta_param, reserved)) ? 1 : -1];

struct strbuf {
    char  *data;
    size_t len;
    size_t cap;
};

static void sb_append(struct strbuf *sb, const char *s, size_t n)
{
    if (sb->len + n + 1 > sb->cap) {
        size_t ncap = sb->cap ? sb->cap * 2 : 4096;
        while (ncap < sb->len + n + 1) ncap *= 2;
        char *p = (char *)realloc(sb->data, ncap);
        if (!p) { fprintf(stderr, "kudacc-vk: out of memory\n"); exit(1); }
        sb->data = p;
        sb->cap = ncap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_puts(struct strbuf *sb, const char *s)
{
    sb_append(sb, s, strlen(s));
}

static uint8_t *read_file(const char *path, size_t *out_n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "kudacc-vk: cannot read %s: %s\n", path, strerror(errno)); exit(1); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fprintf(stderr, "kudacc-vk: cannot size %s\n", path); exit(1); }
    uint8_t *buf = (uint8_t *)malloc((size_t)n + 1);
    if (!buf) { fprintf(stderr, "kudacc-vk: out of memory\n"); exit(1); }
    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "kudacc-vk: short read %s\n", path);
        exit(1);
    }
    buf[n] = 0;
    fclose(f);
    *out_n = (size_t)n;
    return buf;
}

static void write_file(const char *path, const void *buf, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "kudacc-vk: cannot write %s: %s\n", path, strerror(errno)); exit(1); }
    if (n > 0 && fwrite(buf, 1, n, f) != n) {
        fprintf(stderr, "kudacc-vk: short write %s\n", path);
        exit(1);
    }
    fclose(f);
}

static int parse_uniform_decl(const char *line, char *type_out, size_t tsz,
                              char *name_out, size_t nsz)
{
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "uniform", 7) != 0 || !isspace((unsigned char)p[7]))
        return 0;
    p += 7;
    while (isspace((unsigned char)*p)) p++;
    const char *ts = p;
    while (*p && (isalnum((unsigned char)*p) || *p == '_')) p++;
    size_t tl = (size_t)(p - ts);
    if (tl == 0 || tl >= tsz) return 0;
    memcpy(type_out, ts, tl);
    type_out[tl] = '\0';

    while (isspace((unsigned char)*p)) p++;
    const char *ns = p;
    while (*p && (isalnum((unsigned char)*p) || *p == '_')) p++;
    size_t nl = (size_t)(p - ns);
    if (nl == 0 || nl >= nsz) return 0;
    memcpy(name_out, ns, nl);
    name_out[nl] = '\0';

    while (isspace((unsigned char)*p)) p++;
    return *p == ';';
}

static int classify_pc_field(const char *name, uint16_t *kind_out, uint16_t *ord_out)
{
    *ord_out = 0;
    if (!strcmp(name, "u_gdimx"))     { *kind_out = VK_KUDA_PC_GDIM_X; return 1; }
    if (!strcmp(name, "u_gdimy"))     { *kind_out = VK_KUDA_PC_GDIM_Y; return 1; }
    if (!strcmp(name, "u_gdimz"))     { *kind_out = VK_KUDA_PC_GDIM_Z; return 1; }
    if (!strcmp(name, "u_bdimx"))     { *kind_out = VK_KUDA_PC_BDIM_X; return 1; }
    if (!strcmp(name, "u_bdimy"))     { *kind_out = VK_KUDA_PC_BDIM_Y; return 1; }
    if (!strcmp(name, "u_bdimz"))     { *kind_out = VK_KUDA_PC_BDIM_Z; return 1; }
    if (!strcmp(name, "u_null_mask")) { *kind_out = VK_KUDA_PC_NULL_MASK; return 1; }
    if (name[0] == 'p' && isdigit((unsigned char)name[1])) {
        char *end = NULL;
        unsigned long v = strtoul(name + 1, &end, 10);
        if (end && *end == '\0' && v < KMETA_MAX_PARAMS) {
            *kind_out = VK_KUDA_PC_SCALAR;
            *ord_out = (uint16_t)v;
            return 1;
        }
    }
    return 0;
}

/*
 * Rewrite standard 5-step warp-32 sum reduction loops:
 *     for (int sX = 16; (sX != 0); (sX >>= 1))   [or (sX > 0)]
 *     {
 *         sY += subgroupShuffleDown(sY, uint(sX));
 *     }
 * into `subgroupAdd(sY)` when `gl_SubgroupSize == 32u`, keeping the original
 * shuffle-down loop for other subgroup widths (e.g. wave64) so two warps are
 * never summed together.  Because `gl_SubgroupSize` is subgroup-uniform, GPU
 * drivers constant-fold the branch to zero overhead on 32-wide hardware.
 */
static int match_shfl_for_hdr(const char *t, char iv[32])
{
    if (strncmp(t, "for (int ", 9) != 0) return 0;
    const char *p = t + 9;
    size_t n = 0;
    while (*p && *p != ' ' && n + 1 < 32) iv[n++] = *p++;
    if (n == 0) return 0;
    iv[n] = '\0';
    char pat1[128], pat2[128];
    snprintf(pat1, sizeof pat1, "for (int %s = 16; (%s != 0); (%s >>= 1))", iv, iv, iv);
    snprintf(pat2, sizeof pat2, "for (int %s = 16; (%s > 0); (%s >>= 1))", iv, iv, iv);
    return (strcmp(t, pat1) == 0 || strcmp(t, pat2) == 0);
}

static int match_shfl_add_stmt(const char *t, const char *iv, char acc[64])
{
    const char *peq = strstr(t, " += subgroupShuffleDown(");
    if (!peq) return 0;
    size_t an = (size_t)(peq - t);
    if (an == 0 || an >= 64) return 0;
    memcpy(acc, t, an);
    acc[an] = '\0';
    char pat[192];
    snprintf(pat, sizeof pat, "%s += subgroupShuffleDown(%s, uint(%s));", acc, acc, iv);
    return strcmp(t, pat) == 0;
}

static char *rewrite_glsl_intrinsics(const char *src)
{
    if (!src) return NULL;
    struct strbuf sb = {NULL, 0, 0};
    const char *p = src;
    while (*p) {
        if (!strncmp(p, "__intrinsic_ffma(", 17)) {
            sb_puts(&sb, "fma(");
            p += 17;
        } else if (!strncmp(p, "__intrinsic_expf(", 17)) {
            sb_puts(&sb, "exp(");
            p += 17;
        } else {
            sb_append(&sb, p, 1);
            p++;
        }
    }
    return sb.data;
}

static char *rewrite_subgroup_add(const char *body, int *out_used)
{
    *out_used = 0;
    if (getenv("KUDACC_VK_NO_SUBGROUP_ADD") || !body) {
        char *cp = (char *)malloc((body ? strlen(body) : 0) + 1);
        if (cp) strcpy(cp, body ? body : "");
        return cp;
    }

    size_t cap = 256, nlines = 0;
    char **lines = (char **)malloc(cap * sizeof(*lines));
    const char *p = body;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (nlines == cap) { cap *= 2; lines = (char **)realloc(lines, cap * sizeof(*lines)); }
        lines[nlines] = (char *)malloc(len + 1);
        memcpy(lines[nlines], p, len);
        lines[nlines][len] = '\0';
        nlines++;
        p = nl ? nl + 1 : p + len;
    }

    struct strbuf sb = {NULL, 0, 0};
    for (size_t i = 0; i < nlines; i++) {
        const char *t0 = lines[i];
        while (*t0 == ' ' || *t0 == '\t') t0++;
        char iv[32], acc[64];
        if (i + 3 < nlines && match_shfl_for_hdr(t0, iv)) {
            const char *t1 = lines[i + 1]; while (*t1 == ' ' || *t1 == '\t') t1++;
            const char *t2 = lines[i + 2]; while (*t2 == ' ' || *t2 == '\t') t2++;
            const char *t3 = lines[i + 3]; while (*t3 == ' ' || *t3 == '\t') t3++;
            if (strcmp(t1, "{") == 0 && strcmp(t3, "}") == 0 &&
                match_shfl_add_stmt(t2, iv, acc)) {
                size_t ind = (size_t)(t0 - lines[i]);
                sb_append(&sb, lines[i], ind);
                sb_puts(&sb, "if (gl_SubgroupSize == 32u) { ");
                sb_puts(&sb, acc);
                sb_puts(&sb, " = subgroupAdd(");
                sb_puts(&sb, acc);
                sb_puts(&sb, "); } else {\n");
                sb_puts(&sb, lines[i]);     sb_puts(&sb, "\n");
                sb_puts(&sb, lines[i + 1]); sb_puts(&sb, "\n");
                sb_puts(&sb, lines[i + 2]); sb_puts(&sb, "\n");
                sb_puts(&sb, lines[i + 3]); sb_puts(&sb, "\n");
                sb_append(&sb, lines[i], ind);
                sb_puts(&sb, "}\n");
                *out_used = 1;
                i += 3;
                continue;
            }
        }
        sb_puts(&sb, lines[i]);
        sb_puts(&sb, "\n");
    }

    for (size_t i = 0; i < nlines; i++) free(lines[i]);
    free(lines);
    return sb.data;
}

/* Transform GLSL ES 3.10 compute shader from kudacc -> Vulkan 1.1 GLSL 450 */
static char *transform_glsl_to_vulkan(const char *glsl, size_t glsl_len,
                                      struct vk_kuda_kernel *rec)
{
    struct strbuf head = {NULL, 0, 0}, pc = {NULL, 0, 0}, body = {NULL, 0, 0};
    const char *p = glsl;
    const char *end = glsl + glsl_len;
    int in_body = 0;

    rec->pc_count = 0;
    rec->pc_bytes = 0;

    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        char *line = (char *)malloc(llen + 1);
        if (!line) exit(1);
        memcpy(line, p, llen);
        line[llen] = '\0';
        p = nl ? nl + 1 : end;

        const char *trim = line;
        while (*trim == ' ' || *trim == '\t') trim++;

        if (!in_body) {
            char utype[64], uname[64];
            if (!strcmp(trim, "#version 310 es") || !strcmp(trim, "#version 320 es")) {
                sb_puts(&head, "#version 450\n");
                free(line);
                continue;
            }
            if (!strncmp(trim, "precision ", 10)) {
                free(line);
                continue;
            }
            if (!strncmp(trim, "layout(local_size_x", 19)) {
                sb_puts(&head,
                        "layout(local_size_x_id = 0, local_size_y_id = 1, "
                        "local_size_z_id = 2) in;\n");
                free(line);
                continue;
            }
            if (!strncmp(trim, "layout(std430, binding =", 24)) {
                sb_puts(&head, "layout(set = 0, std430, binding =");
                sb_puts(&head, trim + 24);
                sb_puts(&head, "\n");
                free(line);
                continue;
            }
            if (parse_uniform_decl(trim, utype, sizeof utype, uname, sizeof uname)) {
                uint16_t kind = 0, ord = 0;
                if (!classify_pc_field(uname, &kind, &ord)) {
                    fprintf(stderr, "kudacc-vk: %s: unknown uniform '%s'\n", rec->name, uname);
                    exit(1);
                }
                if (rec->pc_count >= VK_KUDA_MAX_PC) {
                    fprintf(stderr, "kudacc-vk: %s: too many push-constant fields (>%u)\n",
                            rec->name, VK_KUDA_MAX_PC);
                    exit(1);
                }
                struct vk_kuda_pc_field *f = &rec->pc_fields[rec->pc_count++];
                f->kind = kind;
                f->param_ordinal = ord;
                f->offset = (uint16_t)rec->pc_bytes;
                f->size = 4;
                rec->pc_bytes += 4;
                sb_puts(&pc, "    ");
                sb_puts(&pc, utype);
                sb_puts(&pc, " ");
                sb_puts(&pc, uname);
                sb_puts(&pc, ";\n");
                free(line);
                continue;
            }
            if (!strncmp(trim, "void main(", 10)) {
                in_body = 1;
            } else if (trim[0] == '#' || trim[0] == '\0' || !strncmp(trim, "layout(", 7)) {
                sb_append(&head, line, llen);
                sb_puts(&head, "\n");
                free(line);
                continue;
            }
        }

        sb_append(&body, line, llen);
        sb_puts(&body, "\n");
        free(line);
    }

    int used_arith = 0;
    char *intr_body = rewrite_glsl_intrinsics(body.data);
    char *opt_body = rewrite_subgroup_add(intr_body, &used_arith);
    free(intr_body);

    struct strbuf out = {NULL, 0, 0};
    if (head.len) {
        if (used_arith && !strncmp(head.data, "#version 450\n", 13)) {
            sb_puts(&out, "#version 450\n#extension GL_KHR_shader_subgroup_arithmetic : require\n");
            sb_append(&out, head.data + 13, head.len - 13);
        } else {
            sb_append(&out, head.data, head.len);
        }
    }
    if (pc.len) {
        sb_puts(&out, "layout(push_constant) uniform KudaPC {\n");
        sb_append(&out, pc.data, pc.len);
        sb_puts(&out, "};\n\n");
    }
    if (opt_body) sb_puts(&out, opt_body);

    free(opt_body);
    free(head.data);
    free(pc.data);
    free(body.data);
    return out.data;
}

static int compile_glsl_to_spv(const char *glslc_bin, const char *comp_path,
                               const char *spv_path)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char *const av[] = {
            (char *)glslc_bin,
            "--target-env=vulkan1.1",
            "-O",
            (char *)comp_path,
            "-o",
            (char *)spv_path,
            NULL
        };
        execvp(av[0], av);
        perror("kudacc-vk: exec glslc");
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    if (WIFEXITED(st) && WEXITSTATUS(st) == 127) {
        fprintf(stderr, "kudacc-vk: '%s' not found (install shaderc glslc or set KUDACC_GLSLC)\n",
                glslc_bin);
        return -1;
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

/* The single capability declaration for the portable Vulkan 1.1 SPIR-V target.
 * warp_lanes is the CUDA logical warp (32) the source programs against;
 * subgroup_lanes stays 0 because physical subgroup width varies across Vulkan
 * 1.1 devices and is queried via gl_SubgroupSize at runtime.  Optional Vulkan
 * extensions (shaderInt64/shaderFloat64/shaderFloat16) stay hw=0 because they
 * are not guaranteed by core Vulkan 1.1. */
static void emit_caps(void)
{
    struct kcaps c;
    memset(&c, 0, sizeof c);
    c.target = "vulkan";
    c.arch = "spirv1.3";
    c.backend = "kudacc-vk";
    c.container = "kvk";
    c.glsl_profile = "320 es";
    c.pointer_bytes = 8;
    c.param_base = KMETA_PARAM_BASE;
    c.max_params = VK_KUDA_MAX_PARAMS;
    c.max_ssbo = VK_KUDA_MAX_SSBO;
    c.warp_lanes = 32;
    /* 32-bit integer SSBO atomics, device memory barriers, and subgroup
     * shuffle are lowered to Vulkan 1.1 SPIR-V; runtime/tested stay 0 until a
     * target-device parity suite runs in CI. */
    c.feat[KCAP_ATOMICS].hw = 1;
    c.feat[KCAP_ATOMICS].compiler = 1;
    c.feat[KCAP_THREADFENCE].hw = 1;
    c.feat[KCAP_THREADFENCE].compiler = 1;
    c.feat[KCAP_WARP_SHUFFLE].hw = 1;
    c.feat[KCAP_WARP_SHUFFLE].compiler = 1;
    /* Divergent-flow shuffle lowering is a build-time configuration decision,
     * matching kudacc-nv and kudacc-qc. */
    c.feat[KCAP_DIV_SHFL].hw = 1;
    {
        const char *e = getenv("KUDACC_DIV_SHFL");
        c.feat[KCAP_DIV_SHFL].compiler = (e && e[0] == '1') ? 1 : 0;
    }
    kcaps_emit_json(&c, stdout);
}

int main(int argc, char **argv)
{
    const char *in_path = NULL;
    const char *out_path = NULL;
    const char *report_path = NULL;
    struct kcap_list report;
    const char *glslc_bin = getenv("KUDACC_GLSLC");
    if (!glslc_bin || !glslc_bin[0]) glslc_bin = "glslc";

    memset(&report, 0, sizeof report);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--caps")) {
            emit_caps();
            return 0;
        } else if (!strcmp(argv[i], "-o") && i + 1 < argc) {
            out_path = argv[++i];
        } else if (!strcmp(argv[i], "--report") && i + 1 < argc) {
            report_path = argv[++i];
        } else if (!in_path) {
            in_path = argv[i];
        } else {
            fprintf(stderr, "Usage: kudacc-vk <input.kmeta> -o <output.kvk> "
                    "[--report <file>] [--caps]\n");
            return 1;
        }
    }
    if (!in_path || !out_path) {
        fprintf(stderr, "Usage: kudacc-vk <input.kmeta> -o <output.kvk> "
                "[--report <file>] [--caps]\n");
        return 1;
    }

    size_t sc_n = 0;
    uint8_t *sc = read_file(in_path, &sc_n);
    /* Fail-closed consumer gate: refuse any sidecar violating the kmeta
     * semantic contract (kmeta_contract.h C01..C15) before compiling it. */
    {
        struct kmeta_contract_report rep;
        if (kmeta_contract_check(sc, sc_n, &rep) != 0) {
            char det[256];
            kmeta_contract_format(&rep, det, sizeof det);
            fprintf(stderr, "kudacc-vk: kmeta contract violation: %s\n", det);
            free(sc);
            return 1;
        }
    }
    struct kmeta_header kh;
    memcpy(&kh, sc, sizeof kh);
    const size_t recs_end = sizeof(kh) + (size_t)kh.kernel_count * sizeof(struct kmeta_kernel);
    const char *glsl_base = (const char *)sc + recs_end;

    char tmpdir[] = "/tmp/kudacc-vk.XXXXXX";
    if (!mkdtemp(tmpdir)) {
        fprintf(stderr, "kudacc-vk: mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    struct vk_kuda_kernel *out_recs = (struct vk_kuda_kernel *)calloc(
        kh.kernel_count ? kh.kernel_count : 1, sizeof(*out_recs));
    uint8_t **spvs = (uint8_t **)calloc(kh.kernel_count ? kh.kernel_count : 1, sizeof(uint8_t *));
    size_t *spv_lens = (size_t *)calloc(kh.kernel_count ? kh.kernel_count : 1, sizeof(size_t));
    if (!out_recs || !spvs || !spv_lens) return 1;

    size_t payload_total = 0;
    for (uint32_t i = 0; i < kh.kernel_count; i++) {
        struct kmeta_kernel kr;
        memcpy(&kr, sc + sizeof(kh) + (size_t)i * sizeof(kr), sizeof(kr));
        if (recs_end + kr.glsl_offset + kr.glsl_bytes > sc_n) {
            fprintf(stderr, "kudacc-vk: %s: glsl payload out of range\n", kr.name);
            return 1;
        }

        struct vk_kuda_kernel *vr = &out_recs[i];
        memcpy(vr->name, kr.name, sizeof vr->name);
        memcpy(vr->local_size, kr.local_size, sizeof vr->local_size);
        vr->shared_size   = kr.shared_size;
        vr->nparams       = kr.nparams;
        vr->pointer_count = kr.pointer_count;
        vr->scalar_count  = kr.scalar_count;
        vr->uses_shuffle  = kr.uses_shuffle;
        memcpy(vr->pointer_ordinals, kr.pointer_ordinals, sizeof vr->pointer_ordinals);
        memcpy(vr->params, kr.params, sizeof vr->params);

        char *vk_glsl = transform_glsl_to_vulkan(glsl_base + kr.glsl_offset, kr.glsl_bytes, vr);

        char comp_path[PATH_MAX], spv_path[PATH_MAX];
        snprintf(comp_path, sizeof comp_path, "%s/%u_%s.comp", tmpdir, i, kr.name);
        snprintf(spv_path, sizeof spv_path, "%s/%u_%s.spv", tmpdir, i, kr.name);
        write_file(comp_path, vk_glsl, strlen(vk_glsl));
        free(vk_glsl);

        if (compile_glsl_to_spv(glslc_bin, comp_path, spv_path) != 0) {
            fprintf(stderr, "kudacc-vk: glslc failed for kernel '%s' (saved at %s)\n",
                    kr.name, comp_path);
            return 1;
        }
        spvs[i] = read_file(spv_path, &spv_lens[i]);
        unlink(comp_path);
        unlink(spv_path);

        if ((spv_lens[i] & 3u) != 0 || spv_lens[i] < 20u) {
            fprintf(stderr, "kudacc-vk: invalid SPIR-V size %zu for '%s'\n", spv_lens[i], kr.name);
            return 1;
        }
        {
            uint32_t spv_magic = 0;
            memcpy(&spv_magic, spvs[i], sizeof spv_magic);
            if (spv_magic != VK_KUDA_SPV_MAGIC) {
                fprintf(stderr, "kudacc-vk: invalid SPIR-V magic 0x%08x for '%s'\n",
                        spv_magic, kr.name);
                return 1;
            }
        }
        vr->spv_offset = (uint32_t)payload_total;
        vr->spv_bytes  = (uint32_t)spv_lens[i];
        payload_total += spv_lens[i];
        if (kcap_list_add(&report, kr.name, KCAP_EMIT, -1, NULL) != 0) {
            fprintf(stderr, "kudacc-vk: out of memory recording report\n");
            return 1;
        }
    }
    rmdir(tmpdir);

    size_t hdr_and_recs = sizeof(struct vk_kuda_header) +
                          (size_t)kh.kernel_count * sizeof(struct vk_kuda_kernel);
    size_t total = hdr_and_recs + payload_total;
    uint8_t *img = (uint8_t *)calloc(1, total);
    if (!img) return 1;

    struct vk_kuda_header vh;
    memset(&vh, 0, sizeof vh);
    vh.magic        = VK_KUDA_MAGIC;
    vh.version      = VK_KUDA_VERSION;
    vh.header_bytes = (uint32_t)sizeof(vh);
    vh.kernel_count = kh.kernel_count;
    vh.total_bytes  = (uint32_t)total;

    memcpy(img, &vh, sizeof vh);
    memcpy(img + sizeof(vh), out_recs, (size_t)kh.kernel_count * sizeof(struct vk_kuda_kernel));
    for (uint32_t i = 0; i < kh.kernel_count; i++) {
        memcpy(img + hdr_and_recs + out_recs[i].spv_offset, spvs[i], spv_lens[i]);
        free(spvs[i]);
    }
    write_file(out_path, img, total);

    if (report_path && kcap_report_write(&report, report_path) != 0) {
        fprintf(stderr, "kudacc-vk: cannot write report %s\n", report_path);
        return 1;
    }
    kcap_list_free(&report);

    free(img);
    free(spvs);
    free(spv_lens);
    free(out_recs);
    free(sc);
    return 0;
}
