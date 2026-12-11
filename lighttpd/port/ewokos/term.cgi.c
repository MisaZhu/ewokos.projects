/*
 * term.cgi -- request/response backend for the web terminal (www/term.html).
 *
 * Actions (POST, application/x-www-form-urlencoded):
 *   login  user=&pass=          -> "OK <token>\n<user>\n<home>\n<uid>\n"
 *   exec   token=&cmd=          -> raw command output; new cwd in X-Term-Cwd
 *   ping   token=               -> "OK\n" + X-Term-Cwd (session resume)
 *   logout token=               -> "OK\n"
 *
 * Credentials go through sessiond (session_check), exactly like sshd.
 * Each exec forks /bin/shell -c with the session uid/gid and login env
 * (CONSOLE_ID/HOME/USER), so commands behave like a console one-shot.
 * The shell line is prefixed with "cd <cwd>" (the builtin, which works
 * in the exec'd shell even where the CGI child's chdir IPC fails) and
 * suffixed with "; echo <marker>; pwd"; the trailing marker line carries
 * the post-command cwd back into the session file, which gives
 * persistent `cd` across requests without a resident daemon.
 * Session files live in /tmp/webterm (fallback /home/root/.webterm).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <ewoksys/session.h>
#include <ewoksys/core.h>
#include <setenv.h>

#define TOKEN_LEN      32
#define CMD_MAX        4096
#define OUT_CAP        (256*1024)
#define CWD_MARKER     "__EWOK_TERM_CWD__"
#define SESS_DIR_TMP   "/tmp/webterm"
#define SESS_DIR_HOME  "/home/root/.webterm"

static char g_body[CMD_MAX + 512];
static char g_cwd[512], g_home[512], g_user[64];
static int g_uid, g_gid;

/* ---- form helpers ---- */

static int hexval(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char* dst, size_t dstsz, const char* src) {
    size_t o = 0;
    for(; *src != 0 && o + 1 < dstsz; src++) {
        if(*src == '%' && hexval(src[1]) >= 0 && hexval(src[2]) >= 0) {
            dst[o++] = (char)(hexval(src[1])*16 + hexval(src[2]));
            src += 2;
        }
        else if(*src == '+')
            dst[o++] = ' ';
        else
            dst[o++] = *src;
    }
    dst[o] = 0;
}

/* fetch one form field (decoded) into dst; returns 1 when present */
static int form_get(const char* body, const char* key, char* dst, size_t dstsz) {
    size_t klen = strlen(key);
    const char* p = body;
    dst[0] = 0;
    while(p != NULL && *p != 0) {
        const char* eq = strchr(p, '=');
        const char* amp = strchr(p, '&');
        if(eq != NULL && (amp == NULL || eq < amp) &&
                (size_t)(eq - p) == klen && strncmp(p, key, klen) == 0) {
            char raw[CMD_MAX + 64];
            size_t n = amp != NULL ? (size_t)(amp - eq - 1) : strlen(eq + 1);
            if(n >= sizeof(raw)) n = sizeof(raw) - 1;
            memcpy(raw, eq + 1, n);
            raw[n] = 0;
            url_decode(dst, dstsz, raw);
            return 1;
        }
        p = amp != NULL ? amp + 1 : NULL;
    }
    return 0;
}

/* ---- session store ---- */

static int token_valid(const char* t) {
    if(strlen(t) != TOKEN_LEN) return 0;
    for(int i = 0; i < TOKEN_LEN; i++)
        if(hexval(t[i]) < 0) return 0;
    return 1;
}

static void session_path(char* buf, size_t sz, const char* dir, const char* tok) {
    snprintf(buf, sz, "%s/%s", dir, tok);
}

static int session_read(const char* tok) {
    char path[256];
    const char* dirs[] = { SESS_DIR_TMP, SESS_DIR_HOME };
    for(int i = 0; i < 2; i++) {
        session_path(path, sizeof(path), dirs[i], tok);
        FILE* f = fopen(path, "r");
        if(f == NULL) continue;
        int ok = fscanf(f, "%511s %511s %63s %d %d",
                g_cwd, g_home, g_user, &g_uid, &g_gid) == 5;
        fclose(f);
        if(ok) return 1;
    }
    return 0;
}

static void session_write(const char* tok) {
    char path[256];
    const char* dirs[] = { SESS_DIR_TMP, SESS_DIR_HOME };
    for(int i = 0; i < 2; i++) {
        mkdir(dirs[i], 0700); /* EEXIST is fine */
        session_path(path, sizeof(path), dirs[i], tok);
        FILE* f = fopen(path, "w");
        if(f == NULL) continue;
        fprintf(f, "%s %s %s %d %d\n", g_cwd, g_home, g_user, g_uid, g_gid);
        fclose(f);
        return;
    }
}

static void session_drop(const char* tok) {
    char path[256];
    session_path(path, sizeof(path), SESS_DIR_TMP, tok);
    unlink(path);
    session_path(path, sizeof(path), SESS_DIR_HOME, tok);
    unlink(path);
}

/* ---- responses ---- */

static void reply_text(const char* fmt, const char* a, const char* b,
        const char* c, const char* d) {
    printf("Content-Type: text/plain; charset=utf-8\r\n"
           "Cache-Control: no-store\r\n\r\n");
    printf(fmt, a, b, c, d);
    fflush(stdout);
}

static void reply_err(const char* msg) {
    printf("Content-Type: text/plain; charset=utf-8\r\n"
           "Cache-Control: no-store\r\n\r\n"
           "ERR %s\n", msg);
    fflush(stdout);
}

/* ---- exec ---- */

static void run_command(const char* tok, const char* cmd) {
    /* cd is done by the shell builtin: chdir() from the CGI fork child
     * needs a vfsd IPC that does not survive there, while the builtin
     * inside the exec'd shell is proven to work.  No quoting: the shell
     * cd takes the raw argument. */
    char wrapper[CMD_MAX + 640];
    snprintf(wrapper, sizeof(wrapper), "cd %s; %s; echo %s; pwd",
            g_cwd, cmd, CWD_MARKER);

    int fds[2];
    if(pipe(fds) != 0) {
        reply_err("pipe failed");
        return;
    }
    fflush(stdout); /* drain CGI headers/buffer before fork */
    int pid = fork();
    if(pid == 0) {
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        close(fds[0]);
        close(fds[1]);
        setenv("CONSOLE_ID", "web", 1);
        setenv("HOME", g_home, 1);
        setenv("USER", g_user, 1);
        setenv("EWOK_SHELL_CMD", wrapper, 1);
        core_set_env("CONSOLE_ID", "web");
        core_set_env("HOME", g_home);
        core_set_env("USER", g_user);
        core_set_env("EWOK_SHELL_CMD", wrapper);
        setgid(g_gid);
        setuid(g_uid);
        char* argv[] = { "shell", "-c", NULL };
        execv("/bin/shell", argv);
        printf("execv /bin/shell failed\n");
        _exit(1);
    }
    if(pid < 0) {
        close(fds[0]);
        close(fds[1]);
        reply_err("fork failed");
        return;
    }
    close(fds[1]);

    char* out = malloc(OUT_CAP + 512);
    size_t used = 0;
    if(out != NULL) {
        char buf[4096];
        ssize_t n;
        while((n = read(fds[0], buf, sizeof(buf))) > 0) {
            if(used < OUT_CAP) {
                size_t keep = (size_t)n;
                if(used + keep > OUT_CAP) keep = OUT_CAP - used;
                memcpy(out + used, buf, keep);
                used += keep;
            }
            /* beyond the cap: keep draining so the child never blocks */
        }
        out[used] = 0;
    }
    close(fds[0]);
    int status;
    waitpid(pid, &status, 0);

    /* split trailing "<marker><cwd>\n" off the output.  /bin/echo emits no
     * trailing newline, so the marker glues to the pwd line (and possibly
     * to an unterminated last output line); the last bare marker wins. */
    const char* newcwd = g_cwd;
    char cwdbuf[512];
    if(out != NULL) {
        char* m = NULL;
        for(char* p = out; (p = strstr(p, CWD_MARKER)) != NULL; p++)
            m = p; /* last occurrence wins */
        if(m != NULL) {
            *m = 0;
            used = (size_t)(m - out);
            snprintf(cwdbuf, sizeof(cwdbuf), "%s", m + strlen(CWD_MARKER));
            size_t l = strlen(cwdbuf);
            while(l > 0 && (cwdbuf[l-1] == '\n' || cwdbuf[l-1] == '\r'))
                cwdbuf[--l] = 0;
            if(l > 0) newcwd = cwdbuf;
        }
    }
    snprintf(g_cwd, sizeof(g_cwd), "%s", newcwd);
    session_write(tok);

    printf("Content-Type: text/plain; charset=utf-8\r\n"
           "Cache-Control: no-store\r\n"
           "X-Term-Cwd: %s\r\n\r\n", g_cwd);
    if(out != NULL) {
        fwrite(out, 1, used, stdout);
        free(out);
    }
    fflush(stdout);
}

int main(void) {
    char action[16], tok[64], user[64], pass[96], cmd[CMD_MAX + 1];
    long clen = 0;
    const char* cl = getenv("CONTENT_LENGTH");
    if(cl != NULL) clen = strtol(cl, NULL, 10);
    if(clen < 0 || clen >= (long)sizeof(g_body)) clen = 0;
    size_t got = fread(g_body, 1, (size_t)clen, stdin);
    g_body[got] = 0;

    form_get(g_body, "action", action, sizeof(action));
    form_get(g_body, "token", tok, sizeof(tok));

    if(strcmp(action, "login") == 0) {
        form_get(g_body, "user", user, sizeof(user));
        form_get(g_body, "pass", pass, sizeof(pass));
        session_info_t info;
        memset(&info, 0, sizeof(info));
        if(user[0] == 0 || session_check(user, pass, &info) != 0) {
            reply_err("invalid username or password");
            return 0;
        }
        char token[TOKEN_LEN + 1];
        srand((unsigned)time(NULL) ^ (unsigned)getpid());
        for(int i = 0; i < TOKEN_LEN; i++)
            token[i] = "0123456789abcdef"[rand() % 16];
        token[TOKEN_LEN] = 0;
        snprintf(g_cwd, sizeof(g_cwd), "%s", info.home[0] != 0 ? info.home : "/");
        snprintf(g_home, sizeof(g_home), "%s", g_cwd);
        snprintf(g_user, sizeof(g_user), "%s", info.user);
        g_uid = info.uid;
        g_gid = info.gid;
        session_write(token);
        char uidstr[16];
        snprintf(uidstr, sizeof(uidstr), "%d", info.uid);
        reply_text("OK %s\n%s\n%s\n%s\n", token, info.user, g_home, uidstr);
        return 0;
    }

    if(!token_valid(tok) || !session_read(tok)) {
        reply_err("session expired, login again");
        return 0;
    }

    if(strcmp(action, "exec") == 0) {
        form_get(g_body, "cmd", cmd, sizeof(cmd));
        run_command(tok, cmd);
        return 0;
    }
    if(strcmp(action, "ping") == 0) {
        printf("Content-Type: text/plain; charset=utf-8\r\n"
               "Cache-Control: no-store\r\n"
               "X-Term-Cwd: %s\r\n\r\nOK\n", g_cwd);
        fflush(stdout);
        return 0;
    }
    if(strcmp(action, "logout") == 0) {
        session_drop(tok);
        reply_text("OK\n", "", "", "", "");
        return 0;
    }
    reply_err("unknown action");
    return 0;
}