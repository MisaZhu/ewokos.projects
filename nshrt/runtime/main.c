/* Native EwokOS entry point for `/bin/nshrt` — NSH apps on xserverd.
 *
 * Reference: nshdesk nsh/runtime/ewok_abi/main_entry.c, minus the desktop:
 *   - No zygote supervisor, no privileged `--shell`, no capture registration.
 *     Every launch is a direct, isolated app process (`--no-zygote` is always
 *     injected so the Rust runtime never delegates to /tmp/nsh.zygote.d).
 *   - Window management belongs to xserverd + xwm; the desk_* client API is
 *     served by bridge/desk_x.c on top of libx/xwin instead of /dev/desk.
 *   - Bare app names resolve against /apps/nsh/<name> (the nshrt install
 *     root), so `nshrt canyon-guard` runs /apps/nsh/canyon-guard.
 *
 * The 1 MiB guarded main stack + TPIDR_EL0 TLS init are kept identical to
 * nshdesk: deep Rust/QuickJS frames must not overflow into worker thread 0.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern void ewok_tls_init_current_thread(void);
extern void ewok_set_main_stack_bounds(void* base, size_t size);
extern int32_t nsh_ewokos_main(int32_t argc, const char* const* argv);

#define NSHRT_MAIN_STACK_BYTES (1024u * 1024u)
#define NSHRT_APP_ROOT         "/apps/nsh"

#if defined(__aarch64__)
extern int32_t ewok_nsh_call_on_stack(int32_t argc, const char* const* argv,
                                      uintptr_t new_sp,
                                      int32_t (*fn)(int32_t, const char* const*));
__asm__(
    ".text\n"
    ".align 2\n"
    ".global ewok_nsh_call_on_stack\n"
    ".type ewok_nsh_call_on_stack, %function\n"
    "ewok_nsh_call_on_stack:\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    str x19, [sp, #16]\n"
    "    mov x29, sp\n"
    "    mov x19, sp\n"
    "    mov sp, x2\n"
    "    blr x3\n"
    "    mov sp, x19\n"
    "    ldr x19, [sp, #16]\n"
    "    ldp x29, x30, [sp], #32\n"
    "    ret\n"
    ".size ewok_nsh_call_on_stack, .-ewok_nsh_call_on_stack\n"
);

static int32_t nshrt_run_on_large_stack(int32_t argc, const char* const* argv) {
    int pg = getpagesize();
    size_t guard = (pg > 0) ? (size_t)pg : 4096u;
    size_t map_len = guard + NSHRT_MAIN_STACK_BYTES;
    void* mapped = mmap(NULL, map_len, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped != MAP_FAILED && mapped != NULL) {
        (void)mprotect(mapped, guard, PROT_NONE);
        uintptr_t usable_base = (uintptr_t)mapped + guard;
        uintptr_t top = (usable_base + NSHRT_MAIN_STACK_BYTES) & ~(uintptr_t)15u;
        ewok_set_main_stack_bounds((void*)usable_base, NSHRT_MAIN_STACK_BYTES);
        int32_t rc = ewok_nsh_call_on_stack(argc, argv, top, nsh_ewokos_main);
        ewok_set_main_stack_bounds(NULL, 0);
        (void)munmap(mapped, map_len);
        return rc;
    }

    void* heap_stk = malloc(NSHRT_MAIN_STACK_BYTES);
    if (heap_stk != NULL) {
        uintptr_t usable_base = (uintptr_t)heap_stk;
        uintptr_t top = (usable_base + NSHRT_MAIN_STACK_BYTES) & ~(uintptr_t)15u;
        ewok_set_main_stack_bounds((void*)usable_base, NSHRT_MAIN_STACK_BYTES);
        int32_t rc = ewok_nsh_call_on_stack(argc, argv, top, nsh_ewokos_main);
        ewok_set_main_stack_bounds(NULL, 0);
        free(heap_stk);
        return rc;
    }

    return nsh_ewokos_main(argc, argv);
}
#else
static int32_t nshrt_run_on_large_stack(int32_t argc, const char* const* argv) {
    return nsh_ewokos_main(argc, argv);
}
#endif

/* Desktop-session flags have no meaning without deskd; drop them so a stray
 * `nshrt --shell` still runs the plain runtime usage path instead of trying
 * to become a privileged desktop shell. */
static bool is_session_arg(const char* tok) {
    return strcmp(tok, "--zygote") == 0 ||
           strcmp(tok, "--shell") == 0 ||
           strcmp(tok, "--daemon") == 0 ||
           strcmp(tok, "--app-daemon") == 0 ||
           strcmp(tok, "-d") == 0;
}

/* Map an app argument onto the nshrt install root:
 *   "canyon-guard"          -> "/apps/nsh/canyon-guard"
 *   "/apps/canyon-guard"    -> "/apps/nsh/canyon-guard" (only if the direct
 *                              path does not exist and the mapped one does)
 * Absolute paths that already exist are passed through untouched. */
static const char* resolve_app_arg(const char* arg) {
    static char path[256];
    if (arg == NULL || arg[0] == '\0' || strstr(arg, "..") != NULL)
        return arg;
    if (strchr(arg, '/') == NULL) {
        int n = snprintf(path, sizeof(path), "%s/%s", NSHRT_APP_ROOT, arg);
        if (n > 0 && (size_t)n < sizeof(path) && access(path, F_OK) == 0)
            return path;
        return arg;
    }
    if (strncmp(arg, "/apps/", 6) == 0 &&
            strncmp(arg, NSHRT_APP_ROOT "/", strlen(NSHRT_APP_ROOT) + 1) != 0 &&
            access(arg, F_OK) != 0) {
        int n = snprintf(path, sizeof(path), "%s/%s", NSHRT_APP_ROOT, arg + 6);
        if (n > 0 && (size_t)n < sizeof(path) && access(path, F_OK) == 0)
            return path;
    }
    return arg;
}

int main(int argc, char** argv) {
    const char* out_argv[64];
    int out_argc = 0;
    bool no_zygote = false;
    bool app_resolved = false;

    ewok_tls_init_current_thread();

    out_argv[out_argc++] = (argc > 0) ? argv[0] : "nshrt";
    for (int i = 1; i < argc && out_argc < 60; i++) {
        const char* tok = argv[i];
        if (is_session_arg(tok))
            continue;
        if (strcmp(tok, "--no-zygote") == 0 || strcmp(tok, "--standalone") == 0 ||
                strcmp(tok, "-s") == 0)
            no_zygote = true;
        /* First bare token (not an option nor an option's value) is the app. */
        if (!app_resolved) {
            if (strcmp(tok, "--app-id") == 0 || strcmp(tok, "-a") == 0 ||
                    strcmp(tok, "--restore") == 0) {
                out_argv[out_argc++] = tok;
                if (i + 1 < argc)
                    out_argv[out_argc++] = argv[++i];
                continue;
            }
            if (tok[0] != '-') {
                tok = resolve_app_arg(tok);
                app_resolved = true;
            }
        }
        out_argv[out_argc++] = tok;
    }
    if (!no_zygote) {
        /* Keep the app target last: shift the tail one slot right. */
        for (int i = out_argc; i > 1; i--)
            out_argv[i] = out_argv[i - 1];
        out_argv[1] = "--no-zygote";
        out_argc++;
    }
    out_argv[out_argc] = NULL;

    return (int)nshrt_run_on_large_stack((int32_t)out_argc, out_argv);
}