/* ewvm host frontends: EwokOS X window + serial/headless runner. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include "internal.h"
#include <ewvm/machine.h>

#ifdef __ewokos__
#include <ewoksys/kernel_tic.h>
#include <ewoksys/keydef.h>
#include <ewoksys/fsinfo.h>
#include <ewoksys/session.h>
#include <mouse/mouse.h>
#include <graph/graph.h>
#include <font/font.h>
#include <x/x.h>
#include <x/xwin.h>
#include <dirent.h>
#include <pwd.h>
#include <sys/stat.h>
#else
#include <time.h>
#include <signal.h>
#endif

typedef struct {
	int            serial_fd;
	uint32_t       rng;
	uint8_t*       fb;
	uint32_t       fb_w;
	uint32_t       fb_h;
	int            fb_dirty;
	uint32_t       serial_bytes;
	uint32_t       serial_limit; /* 0: unlimited */
} host_ctx_t;

/* ---- host service callbacks ----------------------------------------- */

static uint64_t cb_mono_ns(void* priv) {
	(void)priv;
#ifdef __ewokos__
	uint64_t ns = 0;
	if(kernel_tic_nsec(&ns) == 0)
		return ns;
	return kernel_tic_ms(0) * 1000000ULL;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static uint64_t cb_real_ns(void* priv) {
	(void)priv;
#ifdef __ewokos__
	uint32_t sec = 0;
	uint64_t usec = 0;
	if(kernel_tic(&sec, &usec) == 0)
		return (uint64_t)sec * 1000000000ULL + usec * 1000ULL;
	return 0;
#else
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static uint32_t cb_random(void* priv) {
	host_ctx_t* c = (host_ctx_t*)priv;
	uint32_t x = c->rng;
	if(x == 0)
		x = (uint32_t)(cb_real_ns(NULL) ^ 0x9e3779b9u);
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	c->rng = x;
	return x;
}

static void cb_serial_write(void* priv, const char* buf, uint32_t len) {
	host_ctx_t* c = (host_ctx_t*)priv;
	if(c->serial_limit > 0) {
		if(c->serial_bytes >= c->serial_limit)
			return;
		if(len > c->serial_limit - c->serial_bytes)
			len = c->serial_limit - c->serial_bytes;
	}
	int fd = c->serial_fd >= 0 ? c->serial_fd : 1;
	uint32_t done = 0;
	while(done < len) {
		ssize_t n = write(fd, buf + done, len - done);
		if(n < 0) {
			if(errno == EINTR)
				continue;
			break;
		}
		if(n == 0) /* non-blocking / full sink: drop the rest instead of spinning */
			break;
		done += (uint32_t)n;
	}
	c->serial_bytes += done;
}

static void cb_display_present(void* priv, const uint8_t* fb,
		uint32_t w, uint32_t h) {
	host_ctx_t* c = (host_ctx_t*)priv;
	if(w == 0 || h == 0)
		return;
	if(c->fb_w != w || c->fb_h != h || c->fb == NULL) {
		uint8_t* nf = (uint8_t*)realloc(c->fb, (size_t)w * h * 4);
		if(nf == NULL)
			return;
		c->fb = nf;
		c->fb_w = w;
		c->fb_h = h;
	}
	memcpy(c->fb, fb, (size_t)w * h * 4);
	c->fb_dirty = 1;
}

/* ---- serial console input (headless) --------------------------------- */

static void poll_stdin(ewvm_vm_t* vm) {
	if(vm == NULL || vm->uart == NULL)
		return;
	char buf[64];
	for(int i = 0; i < 4; i++) {
		ssize_t n = read(0, buf, sizeof(buf));
		if(n <= 0)
			break;
		for(ssize_t k = 0; k < n; k++)
			uart_receive(vm->uart, (uint8_t)buf[k]);
	}
}

static void set_stdin_nonblock(void) {
	int fl = fcntl(0, F_GETFL, 0);
	if(fl >= 0)
		fcntl(0, F_SETFL, fl | O_NONBLOCK);
}

/* ---- headless / serial runner ---------------------------------------- */

#ifndef __ewokos__
static volatile int g_sig_stop;
static void on_sigint(int sig) {
	(void)sig;
	g_sig_stop = 1;
}
#endif

static int host_run_headless(const ewvm_config_t* cfg, host_ctx_t* ctx) {
	setvbuf(stderr, NULL, _IONBF, 0); /* TEMP diag */
	ewvm_host_t h;
	memset(&h, 0, sizeof(h));
	h.priv = ctx;
	h.mono_ns = cb_mono_ns;
	h.real_ns = cb_real_ns;
	h.random = cb_random;
	h.serial_write = cb_serial_write;
	h.display_present = cb_display_present;

	char err[256];
	ewvm_vm_t* vm = ewvm_create(cfg, &h, err, sizeof(err));
	if(vm == NULL) {
		fprintf(stderr, "ewvm: %s\n", err);
		return 1;
	}
	set_stdin_nonblock();
#ifndef __ewokos__
	g_sig_stop = 0;
	signal(SIGINT, on_sigint);
	signal(SIGTERM, on_sigint);
#endif
	while(ewvm_running(vm)) {
#ifndef __ewokos__
		if(g_sig_stop) {
			ewvm_stop(vm);
			break;
		}
#endif
		poll_stdin(vm);
		int r = ewvm_step(vm, 50000);
		if(r != 0)
			break;
		if(vm->cpu.wfi)
			usleep(1000);
	}
	int code = ewvm_exit_code(vm);
	if(cfg->verbose)
		fprintf(stderr, "ewvm: guest stopped, exit code %d\n", code);
	ewvm_destroy(vm);
	if(ctx->fb != NULL) {
		free(ctx->fb);
		ctx->fb = NULL;
	}
	return code;
}

/* ---- EwokOS X11-style window frontend --------------------------------- */

#ifdef __ewokos__

#define EWVM_MGR_MAX_ISO   32
#define EWVM_MGR_DISK_SIZE  (4ULL * 1024ULL * 1024ULL * 1024ULL)

enum {
	FRONT_STATE_MENU = 0,
	FRONT_STATE_RUNNING = 1
};

typedef struct {
	host_ctx_t* ctx;
	ewvm_vm_t* vm;
	ewvm_host_t host;
	ewvm_config_t base_cfg;
	x_t* x;
	xwin_t* xwin;
	int quit;
	int manager;
	int state;
	uint32_t buttons;
	int last_fb_w, last_fb_h;
	int win_w, win_h;

	/* menu / manager state */
	font_t* font;
	char data_dir[180];
	char disk_path[220];
	char isos[EWVM_MGR_MAX_ISO][FS_NODE_NAME_MAX];
	int nisos;
	int sel_iso;
	int scroll;
	char status[320];
	int status_err;
	int stop_arm;
} x_front_t;

static x_front_t g_front;

static void x_blit(graph_t* g, const uint8_t* fb, int sw, int sh) {
	if(g == NULL || fb == NULL || sw <= 0 || sh <= 0)
		return;
	const uint32_t* src = (const uint32_t*)fb;
	int dw = g->w, dh = g->h;
	for(int y = 0; y < dh; y++) {
		int sy = (int)((int64_t)y * sh / dh);
		const uint32_t* srow = src + (int64_t)sy * sw;
		uint32_t* drow = g->buffer + (int64_t)y * dw;
		for(int x = 0; x < dw; x++) {
			int sx = (int)((int64_t)x * sw / dw);
			drow[x] = 0xff000000u | (srow[sx] & 0x00ffffffu);
		}
	}
}

/* ---- manager helpers ------------------------------------------------- */

static int cfg_has_boot_args(const ewvm_config_t* cfg) {
	if(cfg->kernel[0] != '\0' || cfg->initrd[0] != '\0' ||
			cfg->ndisks > 0 || cfg->boot_order != 0)
		return 1;
	return 0;
}

static int mkdir_p(const char* path) {
	char tmp[512];
	snprintf(tmp, sizeof(tmp), "%s", path);
	size_t len = strlen(tmp);
	if(len == 0)
		return -1;
	if(len > 1 && tmp[len - 1] == '/')
		tmp[--len] = '\0';
	for(char* p = tmp + 1; *p != '\0'; p++) {
		if(*p == '/') {
			*p = '\0';
			if(mkdir(tmp, 0755) != 0) {
				struct stat st;
				if(stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
					*p = '/';
					return -1;
				}
			}
			*p = '/';
		}
	}
	if(mkdir(tmp, 0755) != 0) {
		struct stat st;
		if(stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode))
			return -1;
	}
	return 0;
}

static void resolve_data_dir(char* out, size_t len) {
	char home[256];
	home[0] = '\0';
	const char* user = getenv("USER");
	if(user != NULL && user[0] != '\0') {
		session_info_t info;
		if(session_get_by_name(user, &info) == 0 &&
				info.home[0] != '\0')
			snprintf(home, sizeof(home), "%s", info.home);
		else
			snprintf(home, sizeof(home), "/home/%s", user);
	}
	if(home[0] == '\0') {
		const char* h = getenv("HOME");
		if(h != NULL && h[0] != '\0')
			snprintf(home, sizeof(home), "%s", h);
	}
	if(home[0] == '\0') {
		struct passwd* pw = getpwuid(getuid());
		if(pw != NULL && pw->pw_dir != NULL && pw->pw_dir[0] != '\0')
			snprintf(home, sizeof(home), "%s", pw->pw_dir);
	}
	if(home[0] == '\0')
		snprintf(home, sizeof(home), "/home/%s",
				getuid() == 0 ? "root" : "misa");
	size_t hl = strlen(home);
	while(hl > 1 && home[hl - 1] == '/')
		home[--hl] = '\0';
	snprintf(out, len, "%s/ewvm", home);
}

/* Shared, read-only ISO drop directory. Images placed here are used in
   place; they never need to be copied into the per-user data directory. */
#define EWVM_ISO_SHARED_DIR "/data/ewvm"

static int has_iso_ext(const char* name) {
	size_t n = strlen(name);
	if(n < 5)
		return 0;
	const char* e = name + n - 4;
	return e[0] == '.' &&
		(e[1] == 'i' || e[1] == 'I') &&
		(e[2] == 's' || e[2] == 'S') &&
		(e[3] == 'o' || e[3] == 'O');
}

/* Append regular .iso files from one directory, skipping names already
   listed so the same image present in both dirs appears only once. */
static void scan_iso_dir(const char* dir) {
	DIR* d = opendir(dir);
	if(d == NULL)
		return;
	struct dirent* e;
	while((e = readdir(d)) != NULL &&
			g_front.nisos < EWVM_MGR_MAX_ISO) {
		const char* name = e->d_name;
		if(name[0] == '.' || !has_iso_ext(name))
			continue;
		char full[512];
		snprintf(full, sizeof(full), "%s/%s", dir, name);
		struct stat st;
		if(stat(full, &st) != 0 || !S_ISREG(st.st_mode))
			continue;
		int dup = 0;
		for(int i = 0; i < g_front.nisos; i++) {
			if(strcmp(g_front.isos[i], name) == 0) {
				dup = 1;
				break;
			}
		}
		if(dup)
			continue;
		snprintf(g_front.isos[g_front.nisos],
				sizeof(g_front.isos[0]), "%s", name);
		g_front.nisos++;
	}
	closedir(d);
}

/* Resolve a listed ISO name to a real path: prefer the per-user data dir,
   fall back to the shared /data/ewvm drop directory (used in place). */
static void resolve_iso_path(const char* name, char* out, size_t len) {
	char full[256];
	struct stat st;
	snprintf(full, sizeof(full), "%s/%s", g_front.data_dir, name);
	if(stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
		snprintf(out, len, "%s", full);
		return;
	}
	snprintf(full, sizeof(full), "%s/%s", EWVM_ISO_SHARED_DIR, name);
	if(stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
		snprintf(out, len, "%s", full);
		return;
	}
	snprintf(full, sizeof(full), "%s/%s", g_front.data_dir, name);
	snprintf(out, len, "%s", full);
}

static void refresh_isos(int keep_selection) {
	char keep[FS_NODE_NAME_MAX];
	keep[0] = '\0';
	if(keep_selection && g_front.sel_iso >= 0 &&
			g_front.sel_iso < g_front.nisos)
		snprintf(keep, sizeof(keep), "%s",
				g_front.isos[g_front.sel_iso]);
	g_front.nisos = 0;
	mkdir_p(g_front.data_dir);
	scan_iso_dir(g_front.data_dir);
	scan_iso_dir(EWVM_ISO_SHARED_DIR);
	for(int i = 1; i < g_front.nisos; i++) {
		char key[FS_NODE_NAME_MAX];
		snprintf(key, sizeof(key), "%s", g_front.isos[i]);
		int j = i - 1;
		while(j >= 0 && strcmp(g_front.isos[j], key) > 0) {
			snprintf(g_front.isos[j + 1], sizeof(g_front.isos[0]),
					"%s", g_front.isos[j]);
			j--;
		}
		snprintf(g_front.isos[j + 1], sizeof(g_front.isos[0]),
				"%s", key);
	}
	g_front.sel_iso = g_front.nisos > 0 ? 0 : -1;
	if(keep[0] != '\0') {
		for(int i = 0; i < g_front.nisos; i++) {
			if(strcmp(g_front.isos[i], keep) == 0) {
				g_front.sel_iso = i;
				break;
			}
		}
	}
	if(g_front.scroll >= g_front.nisos)
		g_front.scroll = 0;
	if(g_front.sel_iso >= 0 && g_front.scroll > g_front.sel_iso)
		g_front.scroll = g_front.sel_iso;
}

static void set_status(const char* msg, int is_err) {
	snprintf(g_front.status, sizeof(g_front.status), "%s",
			msg != NULL ? msg : "");
	g_front.status_err = is_err;
}

static void format_size(uint64_t bytes, char* out, size_t len) {
	if(bytes >= (1ULL << 30))
		snprintf(out, len, "%llu.%llu GiB",
			(unsigned long long)(bytes >> 30),
			(unsigned long long)(((bytes & ((1ULL << 30) - 1)) * 10) >> 30));
	else if(bytes >= (1ULL << 20))
		snprintf(out, len, "%llu MiB",
			(unsigned long long)(bytes >> 20));
	else if(bytes >= 1024)
		snprintf(out, len, "%llu KiB",
			(unsigned long long)(bytes >> 10));
	else
		snprintf(out, len, "%llu B", (unsigned long long)bytes);
}

static int disk_exists(uint64_t* size_out) {
	struct stat st;
	if(stat(g_front.disk_path, &st) == 0 && S_ISREG(st.st_mode)) {
		if(size_out != NULL)
			*size_out = (uint64_t)st.st_size;
		return 1;
	}
	return 0;
}

typedef struct {
	grect_t install;
	grect_t start;
	grect_t refresh;
	grect_t list;
	int row_h;
	int rows;
} menu_layout_t;

static void menu_layout(int w, int h, menu_layout_t* L) {
	memset(L, 0, sizeof(*L));
	L->list.x = 12;
	L->list.y = 76;
	L->list.w = w - 24;
	if(L->list.w < 100)
		L->list.w = 100;
	int btn_h = 36;
	int btn_y = h - 72;
	if(btn_y < L->list.y + 48)
		btn_y = L->list.y + 48;
	L->list.h = btn_y - 30 - L->list.y;
	if(L->list.h < 48)
		L->list.h = 48;
	L->row_h = 28;
	L->rows = L->list.h / L->row_h;
	if(L->rows < 1)
		L->rows = 1;
	int avail = w - 24;
	if(avail < 200)
		avail = 200;
	int gap = 8;
	int bw1 = avail * 34 / 100;
	if(bw1 < 96) bw1 = 96;
	if(bw1 > 190) bw1 = 190;
	int bw2 = avail * 30 / 100;
	if(bw2 < 92) bw2 = 92;
	if(bw2 > 160) bw2 = 160;
	int bw3 = avail * 20 / 100;
	if(bw3 < 68) bw3 = 68;
	if(bw3 > 110) bw3 = 110;
	int total = bw1 + bw2 + bw3 + gap * 2;
	if(total > w - 16) {
		int over = total - (w - 16);
		bw3 -= over;
		if(bw3 < 48)
			bw3 = 48;
	}
	int bx = 12;
	L->install.x = bx;
	L->install.y = btn_y;
	L->install.w = bw1;
	L->install.h = btn_h;
	bx += bw1 + gap;
	L->start.x = bx;
	L->start.y = btn_y;
	L->start.w = bw2;
	L->start.h = btn_h;
	bx += bw2 + gap;
	L->refresh.x = bx;
	L->refresh.y = btn_y;
	L->refresh.w = bw3;
	L->refresh.h = btn_h;
}

static int pt_in_rect(int x, int y, const grect_t* r) {
	return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}

static void menu_text(graph_t* g, int x, int y, const char* s,
		uint32_t size, uint32_t color) {
	if(g_front.font != NULL)
		graph_draw_text_font(g, x, y, s, g_front.font, size, color);
}

static void draw_button(graph_t* g, const grect_t* r, const char* label,
		uint32_t bg, uint32_t fg) {
	graph_fill_round(g, r->x, r->y, r->w, r->h, 8, bg);
	graph_round(g, r->x, r->y, r->w, r->h, 8, 1, 0xff30363d);
	if(g_front.font != NULL)
		graph_draw_text_font_align(g, r->x, r->y, r->w, r->h, label,
				g_front.font, 13, fg, FONT_ALIGN_CENTER);
}

static void menu_paint(graph_t* g) {
	int w = g->w, h = g->h;
	graph_clear(g, 0xff0d1117);
	graph_fill_rect(g, 0, 0, w, 64, 0xff161b22);
	graph_fill_rect(g, 0, 63, w, 1, 0xff30363d);
	menu_text(g, 16, 8, "ewvm - AArch64 Virtual Machine", 20, 0xffe6edf3);
	char line[400];
	snprintf(line, sizeof(line), "Data: %s", g_front.data_dir);
	menu_text(g, 16, 36, line, 12, 0xff8b949e);

	menu_layout_t L;
	menu_layout(w, h, &L);
	if(g_front.sel_iso >= 0) {
		if(g_front.sel_iso < g_front.scroll)
			g_front.scroll = g_front.sel_iso;
		if(g_front.sel_iso >= g_front.scroll + L.rows)
			g_front.scroll = g_front.sel_iso - L.rows + 1;
	}
	int maxscroll = g_front.nisos > L.rows ? g_front.nisos - L.rows : 0;
	if(g_front.scroll < 0)
		g_front.scroll = 0;
	if(g_front.scroll > maxscroll)
		g_front.scroll = maxscroll;

	graph_fill_round(g, L.list.x, L.list.y, L.list.w, L.list.h, 8, 0xff161b22);
	graph_round(g, L.list.x, L.list.y, L.list.w, L.list.h, 8, 1, 0xff30363d);
	if(g_front.nisos == 0) {
		menu_text(g, L.list.x + 14, L.list.y + 14,
				"No .iso files found in data directory", 13, 0xff8b949e);
		menu_text(g, L.list.x + 14, L.list.y + 36,
				"Copy a Linux .iso here or into /data/ewvm, then Refresh", 12, 0xff6e7681);
	} else {
		for(int i = 0; i < L.rows; i++) {
			int idx = g_front.scroll + i;
			if(idx >= g_front.nisos)
				break;
			grect_t row;
			row.x = L.list.x + 4;
			row.y = L.list.y + 4 + i * L.row_h;
			row.w = L.list.w - 8;
			row.h = L.row_h - 2;
			if(idx == g_front.sel_iso) {
				graph_fill_round(g, row.x, row.y, row.w, row.h, 6,
						0xff1f6feb);
				menu_text(g, row.x + 10, row.y + 5,
						g_front.isos[idx], 13, 0xffffffff);
			} else {
				menu_text(g, row.x + 10, row.y + 5,
						g_front.isos[idx], 13, 0xffc9d1d9);
			}
		}
		if(g_front.nisos > L.rows) {
			int last = g_front.scroll + L.rows;
			if(last > g_front.nisos)
				last = g_front.nisos;
			char sc[64];
			snprintf(sc, sizeof(sc), "%d-%d / %d",
					g_front.scroll + 1, last, g_front.nisos);
			menu_text(g, L.list.x + L.list.w - 110, L.list.y + 6,
					sc, 11, 0xff6e7681);
		}
	}

	char diskline[420];
	uint64_t dsz = 0;
	char szbuf[32];
	if(disk_exists(&dsz)) {
		format_size(dsz, szbuf, sizeof(szbuf));
		snprintf(diskline, sizeof(diskline), "Disk: %s (%s)",
				g_front.disk_path, szbuf);
	} else {
		format_size(EWVM_MGR_DISK_SIZE, szbuf, sizeof(szbuf));
		snprintf(diskline, sizeof(diskline),
				"Disk: %s (not created yet, %s sparse)",
				g_front.disk_path, szbuf);
	}
	menu_text(g, 16, L.install.y - 22, diskline, 12, 0xff8b949e);

	int can_install = g_front.nisos > 0 && g_front.sel_iso >= 0;
	int can_start = disk_exists(NULL);
	draw_button(g, &L.install, "Install ISO",
			can_install ? 0xff238636 : 0xff21262d,
			can_install ? 0xffffffff : 0xff6e7681);
	draw_button(g, &L.start, "Start System",
			can_start ? 0xff1f6feb : 0xff21262d,
			can_start ? 0xffffffff : 0xff6e7681);
	draw_button(g, &L.refresh, "Refresh", 0xff30363d, 0xffc9d1d9);

	if(g_front.status[0] != '\0') {
		menu_text(g, 16, h - 26, g_front.status, 12,
				g_front.status_err ? 0xffff7b72 : 0xff7ee787);
	} else {
		menu_text(g, 16, h - 26,
				"Select a .iso then Install ISO; Start System boots the installed disk with the selected ISO kernel.",
				12, 0xff6e7681);
	}
}

static void running_stop_rect(grect_t* r) {
	int w = g_front.win_w > 0 ? g_front.win_w : 640;
	r->w = 104;
	r->h = 28;
	r->x = w - r->w - 8;
	r->y = 8;
	if(r->x < 4)
		r->x = 4;
}

static void running_paint(graph_t* g) {
	graph_clear(g, 0xff101418);
	host_ctx_t* c = g_front.ctx;
	if(c != NULL && c->fb != NULL && c->fb_w > 0 && c->fb_h > 0) {
		x_blit(g, c->fb, (int)c->fb_w, (int)c->fb_h);
		c->fb_dirty = 0;
	} else if(g_front.font != NULL) {
		grect_t r;
		r.x = 0; r.y = 0; r.w = g->w; r.h = g->h;
		graph_draw_text_font_align(g, r.x, r.y, r.w, r.h,
				"Guest starting...", g_front.font, 16, 0xff8b949e,
				FONT_ALIGN_CENTER);
	}
	grect_t sr;
	running_stop_rect(&sr);
	draw_button(g, &sr, "Stop System", 0xffda3633, 0xffffffff);
}

static void on_repaint(xwin_t* xwin, graph_t* g) {
	(void)xwin;
	g_front.win_w = g->w;
	g_front.win_h = g->h;
	if(g_front.state == FRONT_STATE_RUNNING)
		running_paint(g);
	else
		menu_paint(g);
}

static void front_close(void) {
	g_front.quit = 1;
	if(g_front.x != NULL)
		x_terminate(g_front.x);
}

static void start_vm(int install) {
	if(g_front.vm != NULL)
		return;
	if(install && (g_front.sel_iso < 0 ||
			g_front.sel_iso >= g_front.nisos)) {
		set_status("Select an .iso file first", 1);
		if(g_front.xwin != NULL)
			xwin_repaint(g_front.xwin);
		return;
	}
	if(!install && !disk_exists(NULL)) {
		set_status("No disk image yet: run Install ISO first", 1);
		if(g_front.xwin != NULL)
			xwin_repaint(g_front.xwin);
		return;
	}
	ewvm_config_t c = g_front.base_cfg;
	memset(c.disks, 0, sizeof(c.disks));
	c.ndisks = 0;
	c.kernel[0] = '\0';
	c.initrd[0] = '\0';
	c.cmdline[0] = '\0';
	c.boot_order = 0;
	ewvm_disk_cfg_t* d = &c.disks[c.ndisks++];
	memset(d, 0, sizeof(*d));
	snprintf(d->path, sizeof(d->path), "%s", g_front.disk_path);
	d->is_iso = 0;
	d->read_only = 0;
	d->create = install ? 1 : 0;
	d->create_size = EWVM_MGR_DISK_SIZE;
	if(g_front.sel_iso >= 0 && g_front.sel_iso < g_front.nisos) {
		ewvm_disk_cfg_t* cd = &c.disks[c.ndisks++];
		memset(cd, 0, sizeof(*cd));
		resolve_iso_path(g_front.isos[g_front.sel_iso],
				cd->path, sizeof(cd->path));
		cd->is_iso = 1;
		cd->read_only = 1;
		cd->create = 0;
	}
	char err[256];
	ewvm_vm_t* vm = ewvm_create(&c, &g_front.host, err, sizeof(err));
	if(vm == NULL) {
		set_status(err[0] != '\0' ? err : "failed to start VM", 1);
		if(g_front.xwin != NULL)
			xwin_repaint(g_front.xwin);
		return;
	}
	g_front.vm = vm;
	g_front.state = FRONT_STATE_RUNNING;
	g_front.buttons = 0;
	g_front.stop_arm = 0;
	host_ctx_t* ctx = g_front.ctx;
	if(ctx != NULL) {
		ctx->fb_w = 0;
		ctx->fb_h = 0;
		ctx->fb_dirty = 0;
	}
	set_status("", 0);
	if(g_front.xwin != NULL)
		xwin_repaint(g_front.xwin);
}

static void stop_vm(const char* msg, int is_err) {
	if(g_front.vm != NULL) {
		ewvm_stop(g_front.vm);
		ewvm_destroy(g_front.vm);
		g_front.vm = NULL;
	}
	g_front.buttons = 0;
	g_front.stop_arm = 0;
	g_front.state = FRONT_STATE_MENU;
	set_status(msg, is_err);
	refresh_isos(1);
	if(g_front.xwin != NULL)
		xwin_repaint(g_front.xwin);
}

static void menu_scroll(int delta) {
	g_front.scroll += delta;
	if(g_front.scroll < 0)
		g_front.scroll = 0;
	if(g_front.scroll >= g_front.nisos && g_front.nisos > 0)
		g_front.scroll = g_front.nisos - 1;
	if(g_front.xwin != NULL)
		xwin_repaint(g_front.xwin);
}

static void menu_click(int x, int y) {
	menu_layout_t L;
	menu_layout(g_front.win_w, g_front.win_h, &L);
	if(pt_in_rect(x, y, &L.list)) {
		int row = (y - (L.list.y + 4)) / L.row_h;
		int idx = g_front.scroll + row;
		if(row >= 0 && row < L.rows && idx >= 0 && idx < g_front.nisos) {
			g_front.sel_iso = idx;
			set_status("", 0);
			if(g_front.xwin != NULL)
				xwin_repaint(g_front.xwin);
		}
		return;
	}
	if(pt_in_rect(x, y, &L.install)) {
		start_vm(1);
	} else if(pt_in_rect(x, y, &L.start)) {
		start_vm(0);
	} else if(pt_in_rect(x, y, &L.refresh)) {
		refresh_isos(1);
		if(g_front.nisos > 0) {
			char msg[300];
			snprintf(msg, sizeof(msg), "Found %d ISO image(s) in data dir + %s",
					g_front.nisos, EWVM_ISO_SHARED_DIR);
			set_status(msg, 0);
		} else {
			char msg[300];
			snprintf(msg, sizeof(msg), "No .iso files in data dir or %s",
					EWVM_ISO_SHARED_DIR);
			set_status(msg, 1);
		}
		if(g_front.xwin != NULL)
			xwin_repaint(g_front.xwin);
	}
}

static void menu_key(int k) {
	if(k == KEY_UP) {
		if(g_front.nisos > 0) {
			if(g_front.sel_iso > 0)
				g_front.sel_iso--;
			set_status("", 0);
			if(g_front.xwin != NULL)
				xwin_repaint(g_front.xwin);
		}
	} else if(k == KEY_DOWN) {
		if(g_front.nisos > 0) {
			if(g_front.sel_iso < g_front.nisos - 1)
				g_front.sel_iso++;
			set_status("", 0);
			if(g_front.xwin != NULL)
				xwin_repaint(g_front.xwin);
		}
	} else if(k == KEY_ENTER) {
		if(g_front.nisos > 0 && g_front.sel_iso >= 0)
			start_vm(1);
		else
			start_vm(0);
	}
}

static void on_event(xwin_t* xwin, xevent_t* ev) {
	if(ev->type == XEVT_WIN && ev->value.window.event == XEVT_WIN_CLOSE) {
		front_close();
		return;
	}
	if(g_front.state != FRONT_STATE_RUNNING) {
		if(ev->type == XEVT_MOUSE) {
			int button = ev->value.mouse.button;
			if(button == MOUSE_BUTTON_SCROLL_UP ||
					button == MOUSE_BUTTON_SCROLL_DOWN) {
				menu_scroll(button == MOUSE_BUTTON_SCROLL_UP ? -1 : 1);
				return;
			}
			if(button != MOUSE_BUTTON_LEFT ||
					ev->state != MOUSE_STATE_CLICK)
				return;
			gpos_t p = xwin_get_inside_pos(xwin,
					ev->value.mouse.x, ev->value.mouse.y);
			menu_click(p.x, p.y);
			return;
		}
		if(ev->type == XEVT_IM && ev->state == XIM_STATE_PRESS) {
			int k = ev->value.im.key_code;
			if(k == 0)
				k = ev->value.im.value;
			menu_key(k);
		}
		return;
	}
	ewvm_vm_t* vm = g_front.vm;
	host_ctx_t* c = g_front.ctx;
	if(vm == NULL)
		return;
	if(ev->type == XEVT_IM) {
		int pressed = ev->state == XIM_STATE_PRESS;
		uint32_t code = (uint32_t)ev->value.im.key_code;
		if(code == 0)
			code = (uint32_t)ev->value.im.value;
		uint32_t lk = ewvm_linux_key_from_ewokos(code);
		if(lk != 0)
			ewvm_input_key(vm, lk, pressed);
		return;
	}
	if(ev->type == XEVT_MOUSE) {
		int32_t dx = ev->value.mouse.rx;
		int32_t dy = ev->value.mouse.ry;
		int button = ev->value.mouse.button;
		if(button == MOUSE_BUTTON_SCROLL_UP ||
				button == MOUSE_BUTTON_SCROLL_DOWN) {
			if(vm->mouse != NULL)
				virtio_input_push_wheel((ewvm_virtio_dev_t*)vm->mouse,
					button == MOUSE_BUTTON_SCROLL_UP ? 1 : -1);
			return;
		}
		uint32_t bit = 0;
		if(button == MOUSE_BUTTON_LEFT)
			bit = 1;
		else if(button == MOUSE_BUTTON_RIGHT)
			bit = 2;
		else if(button == MOUSE_BUTTON_MID)
			bit = 4;
		/* Stop System overlay button (left click). */
		if(bit == 1) {
			grect_t sr;
			running_stop_rect(&sr);
			gpos_t p = xwin_get_inside_pos(xwin,
					ev->value.mouse.x, ev->value.mouse.y);
			int in_stop = pt_in_rect(p.x, p.y, &sr);
			if(ev->state == MOUSE_STATE_DOWN && in_stop) {
				g_front.stop_arm = 1;
				return;
			}
			if(g_front.stop_arm) {
				if(ev->state == MOUSE_STATE_CLICK) {
					g_front.stop_arm = 0;
					if(in_stop)
						stop_vm("System stopped.", 0);
					return;
				}
				if(ev->state == MOUSE_STATE_UP ||
						ev->state == MOUSE_STATE_DRAG)
					return;
			}
		}
		uint32_t buttons = g_front.buttons;
		switch(ev->state) {
			case MOUSE_STATE_DOWN:
			case MOUSE_STATE_DRAG:
				buttons |= bit;
				break;
			case MOUSE_STATE_UP:
				buttons &= ~bit;
				break;
			case MOUSE_STATE_CLICK:
				ewvm_input_rel(vm, dx, dy, g_front.buttons | bit);
				g_front.buttons &= ~bit;
				ewvm_input_rel(vm, 0, 0, g_front.buttons);
				return;
			default:
				break;
		}
		g_front.buttons = buttons;
		ewvm_input_rel(vm, dx, dy, buttons);
		if(c != NULL && c->fb_dirty && g_front.xwin != NULL)
			xwin_repaint(g_front.xwin);
	}
}

static void on_loop(void* p) {
	(void)p;
	if(g_front.quit)
		return;
	if(g_front.state != FRONT_STATE_RUNNING || g_front.vm == NULL) {
		/* nothing to emulate: idle a little instead of hammering the X
		   server with back-to-back event polls */
		usleep(2000);
		return;
	}
	uint64_t t0 = cb_mono_ns(NULL);
	uint64_t slice_ns = 8ULL * 1000000ULL;
	int stopped = 0;
	while(cb_mono_ns(NULL) - t0 < slice_ns) {
		if(!ewvm_running(g_front.vm)) {
			stopped = 1;
			break;
		}
		if(ewvm_step(g_front.vm, 4000) != 0) {
			stopped = 1;
			break;
		}
		if(g_front.vm->cpu.wfi)
			usleep(1000); /* guest idle: don't burn the host core */
	}
	if(stopped) {
		if(g_front.manager) {
			int code = ewvm_exit_code(g_front.vm);
			char msg[128];
			snprintf(msg, sizeof(msg),
					"Guest stopped (exit code %d).", code);
			stop_vm(msg, code != 0);
		} else {
			front_close();
		}
		return;
	}
	host_ctx_t* c = g_front.ctx;
	if(g_front.xwin != NULL && c != NULL && c->fb_dirty)
		xwin_repaint(g_front.xwin);
}

static int host_run_x(const ewvm_config_t* cfg, host_ctx_t* ctx) {
	ewvm_host_t h;
	memset(&h, 0, sizeof(h));
	h.priv = ctx;
	h.mono_ns = cb_mono_ns;
	h.real_ns = cb_real_ns;
	h.random = cb_random;
	h.serial_write = cb_serial_write;
	h.display_present = cb_display_present;

	memset(&g_front, 0, sizeof(g_front));
	g_front.ctx = ctx;
	g_front.host = h;
	g_front.base_cfg = *cfg;
	g_front.sel_iso = -1;
	g_front.manager = !cfg_has_boot_args(cfg);
	g_front.state = FRONT_STATE_RUNNING;

	if(g_front.manager) {
		g_front.state = FRONT_STATE_MENU;
		g_front.font = font_new(DEFAULT_SYSTEM_FONT, true);
	}

	resolve_data_dir(g_front.data_dir, sizeof(g_front.data_dir));
	snprintf(g_front.disk_path, sizeof(g_front.disk_path),
			"%s/disk.img", g_front.data_dir);
	mkdir_p(g_front.data_dir);
	if(ctx->serial_fd < 0) {
		/* GUI mode: guest serial goes to a bounded log file under the data
		   directory, never to stdout - a full pipe would otherwise block or
		   spin the UI thread inside a guest UART write.*/
		char spath[260];
		snprintf(spath, sizeof(spath), "%s/serial.log", g_front.data_dir);
		int fd = open(spath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if(fd < 0)
			fd = open("/dev/null", O_WRONLY);
		if(fd >= 0) {
			ctx->serial_fd = fd;
			ctx->serial_bytes = 0;
			ctx->serial_limit = 1024 * 1024;
		}
	}

	if(g_front.manager) {
		refresh_isos(0);
		if(g_front.nisos == 0)
			set_status("Put a Linux .iso in the data dir or /data/ewvm", 1);
	} else {
		char err[256];
		ewvm_vm_t* vm = ewvm_create(cfg, &h, err, sizeof(err));
		if(vm == NULL) {
			fprintf(stderr, "ewvm: %s\n", err);
			return 1;
		}
		g_front.vm = vm;
	}

	x_t x;
	memset(&x, 0, sizeof(x));
	x_init(&x, NULL);
	g_front.x = &x;

	int w = cfg->gpu_enabled && cfg->gpu_width > 0 ? (int)cfg->gpu_width : 720;
	int hgt = cfg->gpu_enabled && cfg->gpu_height > 0 ? (int)cfg->gpu_height : 480;
	if(w < 320) w = 320;
	if(hgt < 240) hgt = 240;
	xwin_t* xwin = xwin_open(&x, -1, 48, 48, w, hgt, "ewvm", XWIN_STYLE_NORMAL);
	if(xwin == NULL) {
		if(g_front.vm != NULL) {
			ewvm_destroy(g_front.vm);
			g_front.vm = NULL;
		}
		if(g_front.font != NULL) {
			font_free(g_front.font);
			g_front.font = NULL;
		}
		return 1;
	}
	g_front.xwin = xwin;
	g_front.win_w = w;
	g_front.win_h = hgt;
	x.on_loop = on_loop;
	xwin->on_event = on_event;
	xwin->on_repaint = on_repaint;
	xwin_set_visible(xwin, true);
	if(g_front.manager)
		xwin_repaint(xwin);

	x_run(&x, NULL);
	xwin_close(xwin);
	xwin_destroy(xwin);
	g_front.xwin = NULL;

	int rc = 0;
	if(g_front.vm != NULL) {
		int code = ewvm_exit_code(g_front.vm);
		if(!g_front.manager)
			rc = code;
		ewvm_stop(g_front.vm);
		ewvm_destroy(g_front.vm);
		g_front.vm = NULL;
	}
	if(g_front.font != NULL) {
		font_free(g_front.font);
		g_front.font = NULL;
	}
	if(ctx->fb != NULL) {
		free(ctx->fb);
		ctx->fb = NULL;
	}
	return rc;
}
#endif /* __ewokos__ */

/* ---- entry point used by main.c -------------------------------------- */

int host_run(const ewvm_config_t* cfg) {
	host_ctx_t ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.serial_fd = -1;
	ctx.rng = (uint32_t)(cb_real_ns(NULL) ^ 0x2545f491u);
	if(cfg->serial_path[0] != '\0') {
		int fd = open(cfg->serial_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if(fd < 0) {
			fprintf(stderr, "ewvm: cannot open serial log '%s'\n",
					cfg->serial_path);
			return 1;
		}
		ctx.serial_fd = fd;
	}
	int rc;
#ifdef __ewokos__
	if(cfg->display_mode == EWVM_DISPLAY_X) {
		rc = host_run_x(cfg, &ctx);
	} else {
		rc = host_run_headless(cfg, &ctx);
	}
#else
	rc = host_run_headless(cfg, &ctx);
#endif
	if(ctx.serial_fd >= 0)
		close(ctx.serial_fd);
	if(ctx.fb != NULL)
		free(ctx.fb);
	return rc;
}
