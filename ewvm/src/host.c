/* ewvm host frontends: EwokOS X window + serial/headless runner. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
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
#include <sys/time.h>
#include <ntpc/ntpc.h>
#include <mouse/mouse.h>
#include <graph/graph.h>
#include <font/font.h>
#include <gterminal/gterminal.h>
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
	int            fb_nonblank;    /* presented frame has meaningful content */
	int            fb_shown;       /* auto view has switched to the display */
	uint64_t       fb_nonblank_ns; /* last time a presented frame had content */
	uint64_t       fb_content_ns;  /* start of the current content streak */
	uint32_t       serial_bytes;
	uint32_t       serial_limit; /* 0: unlimited */
	/* optional live tap of every serial byte (GUI terminal view) */
	void           (*serial_sink)(void* priv, const char* buf, uint32_t len);
	void*          serial_sink_priv;
	uint64_t       serial_total;
	uint64_t       serial_last_ns;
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

#ifdef __ewokos__
/* Wall-clock anchor obtained directly via NTP, used while timed has not
 * synced /dev/time yet (libgloss then reports raw uptime).  Kept as an
 * offset from the monotonic clock so it advances between queries. */
static uint64_t rtc_wall_ns = 0;
static uint64_t rtc_wall_mono_ns = 0;

static void rtc_try_ntp(void) {
	time_t t = ntpc_get_time("203.107.6.88", 123);
	if(t <= 1700000000)
		t = ntpc_get_time("162.159.200.1", 123);
	if(t > 1700000000) {
		rtc_wall_ns = (uint64_t)t * 1000000000ULL;
		rtc_wall_mono_ns = cb_mono_ns(NULL);
	}
}
#endif

static uint64_t cb_real_ns(void* priv) {
	(void)priv;
#ifdef __ewokos__
	/* kernel_tic() is uptime, not wall time (and its usec out is the
	 * full timestamp, not the sub-second remainder).  The RTC must
	 * report the epoch-anchored clock or guests date themselves to
	 * 1970 and reject every TLS certificate as not-yet-valid.
	 * gettimeofday() syncs against /dev/time and does the anchoring;
	 * until timed is ready, fall back to our own NTP anchor. */
	struct timeval tv;
	if(gettimeofday(&tv, NULL) == 0 && tv.tv_sec > 1700000000)
		return (uint64_t)tv.tv_sec * 1000000000ULL +
			(uint64_t)tv.tv_usec * 1000ULL;
	if(rtc_wall_ns != 0)
		return rtc_wall_ns + (cb_mono_ns(NULL) - rtc_wall_mono_ns);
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
	c->serial_total += len;
	c->serial_last_ns = cb_mono_ns(NULL);
	if(c->serial_sink != NULL)
		c->serial_sink(c->serial_sink_priv, buf, len);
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
	/* fbcon on a just-probed DRM device can present an all-black frame,
	   and a lone blinking cursor on black is not a usable display either.
	   Count non-black pixels and only call the frame "content" once a
	   meaningful amount is drawn, so the UI keeps the serial console
	   until the guest display actually shows something. */
	{
		const uint32_t* px = (const uint32_t*)c->fb;
		uint64_t npix = (uint64_t)w * h;
		uint64_t need = npix / 2048;
		if(need < 512)
			need = 512;
		uint64_t cnt = 0;
		for(uint64_t i = 0; i < npix && cnt <= need; i++) {
			if((px[i] & 0x00ffffffu) != 0)
				cnt++;
		}
		int nonblank = cnt > need;
		uint64_t now = cb_mono_ns(NULL);
		c->fb_nonblank = nonblank;
		if(nonblank) {
			if(c->fb_content_ns == 0)
				c->fb_content_ns = now;
			c->fb_nonblank_ns = now;
		} else {
			c->fb_content_ns = 0;
		}
	}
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
	float mouse_acc_x, mouse_acc_y;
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

	/* running view: in-window serial terminal + progress */
	gterminal_t term;
	int term_inited;
	int term_dirty;
	int term_w, term_h;
	int live_mode;
	int view_pref; /* 0 = auto (guest fb when it has content), 1 = console, 2 = display */
	int boot_phase;
	char serial_tail[256];
	int serial_tail_len;
	char serial_detail[96];
	int esc7_pending;
	int saved_curs_x, saved_curs_y, curs_saved;
	uint64_t run_start_ns;
	uint64_t last_repaint_ns;
	/* live speed readout for the status bar */
	uint64_t stat_last_ns;
	uint64_t stat_last_ic;
	uint32_t stat_mips;
} x_front_t;

static x_front_t g_front;

/* HiDPI: UI metrics in this file are authored in logical pixels while the
 * x window graph is in device pixels, so fixed sizes go through ui_s(). */
static float ui_ratio(void) {
	float r = x_hidpi_ratio();
	if(r < 1.0f)
		r = 1.0f;
	return r;
}

static int ui_s(int v) {
	int out = (int)((float)v * ui_ratio() + 0.5f);
	return out < 1 ? 1 : out;
}

/* Guest display is upscaled by the HiDPI ratio in the window, so relative
 * pointer motion in device pixels converts back to guest pixels here. */
static int32_t scale_mouse_delta(float* acc, int32_t d) {
	float r = ui_ratio();
	if(r <= 1.0f)
		return d;
	*acc += (float)d / r;
	int32_t out = (int32_t)(*acc >= 0 ? *acc + 0.5f : *acc - 0.5f);
	*acc -= (float)out;
	return out;
}

static void x_blit_area(graph_t* g, const uint8_t* fb, int sw, int sh,
		int dx, int dy, int dw, int dh) {
	if(g == NULL || fb == NULL || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
		return;
	const uint32_t* src = (const uint32_t*)fb;
	for(int y = 0; y < dh; y++) {
		int gy = dy + y;
		if(gy < 0 || gy >= g->h)
			continue;
		int sy = (int)((int64_t)y * sh / dh);
		const uint32_t* srow = src + (int64_t)sy * sw;
		uint32_t* drow = g->buffer + (int64_t)gy * g->w;
		for(int x = 0; x < dw; x++) {
			int gx = dx + x;
			if(gx < 0 || gx >= g->w)
				continue;
			int sx = (int)((int64_t)x * sw / dw);
			drow[gx] = 0xff000000u | (srow[sx] & 0x00ffffffu);
		}
	}
}

/* ---- in-window serial terminal (gterminal-backed) -------------------- */

static void term_init(void) {
	if(g_front.term_inited)
		return;
	gterminal_init(&g_front.term);
	g_front.term.font = font_new(DEFAULT_SYSTEM_FONT, true);
	g_front.term.font_size = ui_s(13);
	g_front.term.char_space = -1;
	g_front.term.line_space = 0;
	g_front.term.fg_color = 0xffe6edf3;
	g_front.term.bg_color = 0xff0d1117;
	g_front.term.transparent = 0xff;
	gterminal_set_max_rows(&g_front.term, 2048);
	g_front.term_w = 0;
	g_front.term_h = 0;
	g_front.term_dirty = 0;
	g_front.term_inited = 1;
}

static void term_close(void) {
	if(g_front.term_inited) {
		gterminal_close(&g_front.term);
		g_front.term_inited = 0;
	}
}

static void term_reset(void) {
	term_close();
	term_init();
	g_front.esc7_pending = 0;
	g_front.curs_saved = 0;
}

/* Extract a readable "last action" fragment from the raw serial tail: take
 * the most recent line (split on CR/LF), strip ANSI escapes and control
 * bytes, trim whitespace. */
static void serial_update_detail(const char* tail) {
	char line[96];
	int n = 0;
	int end = (int)strlen(tail);
	while(end > 0 && (tail[end - 1] == '\n' || tail[end - 1] == '\r'))
		end--;
	int start = 0;
	for(int i = end - 1; i >= 0; i--) {
		if(tail[i] == '\n' || tail[i] == '\r') {
			start = i + 1;
			break;
		}
	}
	for(const char* p = tail + start; p < tail + end && n < (int)sizeof(line) - 1;) {
		if(*p == 27) { /* skip escape sequences */
			p++;
			if(p < tail + end && *p == '[') {
				p++;
				while(p < tail + end && (*p < '@' || *p > '~'))
					p++;
				if(p < tail + end)
					p++;
			} else if(p < tail + end) {
				p++;
			}
			continue;
		}
		unsigned char c = (unsigned char)*p++;
		if(c < 32 || c == 127)
			continue;
		line[n++] = (char)c;
	}
	line[n] = '\0';
	/* trim */
	int s = 0;
	while(s < n && line[s] == ' ')
		s++;
	while(n > s && line[n - 1] == ' ')
		n--;
	if(n <= s) {
		/* empty line: keep the previous detail rather than blanking it */
		return;
	}
	if(n - s > (int)sizeof(g_front.serial_detail) - 1)
		n = s + (int)sizeof(g_front.serial_detail) - 1;
	memcpy(g_front.serial_detail, line + s, (size_t)(n - s));
	g_front.serial_detail[n - s] = '\0';
}

static void gui_note_serial(const char* buf, uint32_t len) {
	char* tail = g_front.serial_tail;
	int cap = (int)sizeof(g_front.serial_tail) - 1;
	if((int)len >= cap) {
		memcpy(tail, buf + (len - (uint32_t)cap), (size_t)cap);
		g_front.serial_tail_len = cap;
	} else {
		int tl = g_front.serial_tail_len;
		if(tl + (int)len > cap) {
			int drop = tl + (int)len - cap;
			memmove(tail, tail + drop, (size_t)(tl - drop));
			tl -= drop;
		}
		memcpy(tail + tl, buf, len);
		tl += (int)len;
		g_front.serial_tail_len = tl;
	}
	tail[g_front.serial_tail_len] = '\0';
	serial_update_detail(tail);
	if(g_front.boot_phase < 1 && strstr(tail, "Linux version") != NULL)
		g_front.boot_phase = 1;
	if(g_front.boot_phase < 2 &&
			(strstr(tail, "Welcome to Alpine") != NULL ||
			 strstr(tail, "OpenRC") != NULL))
		g_front.boot_phase = 2;
	if(g_front.boot_phase < 3 && strstr(tail, "login:") != NULL)
		g_front.boot_phase = 3;
	if(g_front.boot_phase < 4 &&
			(strstr(tail, ":~#") != NULL || strstr(tail, ":~ $") != NULL ||
			 strstr(tail, "localhost:~") != NULL))
		g_front.boot_phase = 4;
}

/* DEC save/restore cursor (ESC 7 / ESC 8). gterminal does not implement the
 * single-character forms, so intercept them here and move the textgrid cursor
 * directly; otherwise it waits for a letter and swallows the stream. */
static void term_cursor_save(void) {
	textgrid_t* tg = g_front.term.textgrid;
	if(tg == NULL)
		return;
	g_front.saved_curs_x = tg->curs_x;
	g_front.saved_curs_y = tg->curs_y;
	g_front.curs_saved = 1;
}

static void term_cursor_restore(void) {
	textgrid_t* tg = g_front.term.textgrid;
	if(tg == NULL || !g_front.curs_saved)
		return;
	textgrid_move_to(tg, g_front.saved_curs_x, g_front.saved_curs_y);
}

static void term_feed(const char* buf, uint32_t len) {
	uint32_t start = 0;
	uint32_t i = 0;
	if(g_front.esc7_pending) {
		g_front.esc7_pending = 0;
		if(len > 0 && buf[0] == '7') {
			term_cursor_save();
			start = 1;
			i = 1;
		} else if(len > 0 && buf[0] == '8') {
			term_cursor_restore();
			start = 1;
			i = 1;
		} else {
			char esc = 27;
			gterminal_put(&g_front.term, &esc, 1);
		}
	}
	for(; i < len; i++) {
		if(buf[i] != 27)
			continue;
		if(i + 1 >= len) {
			if(i > start)
				gterminal_put(&g_front.term, buf + start, (int)(i - start));
			g_front.esc7_pending = 1;
			start = len;
			break;
		}
		if(buf[i + 1] == '7' || buf[i + 1] == '8') {
			if(i > start)
				gterminal_put(&g_front.term, buf + start, (int)(i - start));
			if(buf[i + 1] == '7')
				term_cursor_save();
			else
				term_cursor_restore();
			i++;
			start = i + 1;
		}
	}
	if(start < len)
		gterminal_put(&g_front.term, buf + start, (int)(len - start));
}

static void gui_serial_sink(void* priv, const char* buf, uint32_t len) {
	(void)priv;
	if(!g_front.term_inited)
		return;
	if(g_front.term.scroll_offset != 0)
		gterminal_scroll(&g_front.term, 0);
	term_feed(buf, len);
	g_front.term_dirty = 1;
	gui_note_serial(buf, len);
}

/* Translate an EwokOS IM value (printable/shifted char or special key code)
 * into bytes a Linux guest tty expects on its serial line. */
static int serial_key_bytes(int32_t v, char* out) {
	if(v >= 32 && v < 127) {
		out[0] = (char)v;
		return 1;
	}
	switch(v) {
		case '\r':
		case '\n':
			out[0] = '\r';
			return 1;
		case '\b':
		case 127:
			out[0] = 127; /* DEL: Linux tty erase */
			return 1;
		case '\t':
			out[0] = '\t';
			return 1;
		case KEY_ESC:
			out[0] = 27;
			return 1;
		case KEY_UP:
			out[0] = 27; out[1] = '['; out[2] = 'A';
			return 3;
		case KEY_DOWN:
			out[0] = 27; out[1] = '['; out[2] = 'B';
			return 3;
		case KEY_RIGHT:
			out[0] = 27; out[1] = '['; out[2] = 'C';
			return 3;
		case KEY_LEFT:
			out[0] = 27; out[1] = '['; out[2] = 'D';
			return 3;
		case KEY_HOME:
			out[0] = 27; out[1] = '['; out[2] = 'H';
			return 3;
		case KEY_END:
			out[0] = 27; out[1] = '['; out[2] = 'F';
			return 3;
		case 0xF2: /* delete */
			out[0] = 27; out[1] = '['; out[2] = '3'; out[3] = '~';
			return 4;
		default:
			break;
	}
	if(v > 0 && v < 27) { /* ctrl+letter */
		out[0] = (char)v;
		return 1;
	}
	return 0;
}

static void fmt_count(uint64_t v, char* out, size_t len) {
	if(v >= 1000000000ULL)
		snprintf(out, len, "%llu.%lluG",
				(unsigned long long)(v / 1000000000ULL),
				(unsigned long long)((v % 1000000000ULL) / 100000000ULL));
	else if(v >= 1000000ULL)
		snprintf(out, len, "%llu.%lluM",
				(unsigned long long)(v / 1000000ULL),
				(unsigned long long)((v % 1000000ULL) / 100000ULL));
	else if(v >= 1000ULL)
		snprintf(out, len, "%llu.%lluK",
				(unsigned long long)(v / 1000ULL),
				(unsigned long long)((v % 1000ULL) / 100ULL));
	else
		snprintf(out, len, "%llu", (unsigned long long)v);
}

static void format_run_status(char* out, size_t len) {
	static const char* phases[] = {
		"Starting guest",
		"Kernel started",
		"Userspace booting",
		"Login prompt ready",
		"Shell ready"
	};
	int ph = g_front.boot_phase;
	if(ph < 0 || ph > 4)
		ph = 0;
	uint64_t elapsed = 0;
	if(g_front.run_start_ns > 0) {
		uint64_t now = cb_mono_ns(NULL);
		if(now > g_front.run_start_ns)
			elapsed = (now - g_front.run_start_ns) / 1000000000ULL;
	}
	char ic[32] = "0", sc[32] = "0";
	uint64_t now_ns = cb_mono_ns(NULL);
	uint64_t icount = 0;
	if(g_front.vm != NULL) {
		icount = g_front.vm->cpu.icount;
		fmt_count(icount, ic, sizeof(ic));
		if(g_front.ctx != NULL)
			fmt_count(g_front.ctx->serial_total, sc, sizeof(sc));
		if(g_front.stat_last_ns == 0) {
			g_front.stat_last_ns = now_ns;
			g_front.stat_last_ic = icount;
		} else if(now_ns > g_front.stat_last_ns &&
				now_ns - g_front.stat_last_ns >= 200000000ULL) {
			uint64_t dt_ms = (now_ns -
				g_front.stat_last_ns) / 1000000ULL;
			uint64_t di = icount - g_front.stat_last_ic;
			g_front.stat_mips = dt_ms > 0 ?
				(uint32_t)(di / dt_ms) : 0;
			g_front.stat_last_ns = now_ns;
			g_front.stat_last_ic = icount;
		}
	}
	/* spinner gives visible liveness while the guest is busy but silent */
	static const char spin[] = "|/-\\";
	char sp = spin[(uint32_t)(now_ns / 250000000ULL) & 3u];
	char det[64];
	det[0] = '\0';
	if(ph < 4 && g_front.serial_detail[0] != '\0')
		snprintf(det, sizeof(det), " | %.48s", g_front.serial_detail);
	snprintf(out, len, "%s %c | %u:%02u | %s insn %uM/s | console %s%s%s",
			phases[ph], sp, (unsigned)(elapsed / 60),
			(unsigned)(elapsed % 60), ic, g_front.stat_mips, sc,
			(g_front.vm != NULL && g_front.vm->cpu.wfi) ? " | idle" : "",
			det);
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
	grect_t live;
	grect_t refresh;
	grect_t list;
	int row_h;
	int rows;
} menu_layout_t;

static void menu_layout(int w, int h, menu_layout_t* L) {
	memset(L, 0, sizeof(*L));
	int pad = ui_s(12);
	L->list.x = pad;
	L->list.y = ui_s(76);
	L->list.w = w - 2 * pad;
	if(L->list.w < ui_s(100))
		L->list.w = ui_s(100);
	int btn_h = ui_s(36);
	int btn_y = h - ui_s(72);
	if(btn_y < L->list.y + ui_s(48))
		btn_y = L->list.y + ui_s(48);
	L->list.h = btn_y - ui_s(30) - L->list.y;
	if(L->list.h < ui_s(48))
		L->list.h = ui_s(48);
	L->row_h = ui_s(28);
	if(L->row_h < 1)
		L->row_h = 1;
	L->rows = L->list.h / L->row_h;
	if(L->rows < 1)
		L->rows = 1;
	int gap = ui_s(6);
	int avail = w - 2 * pad;
	if(avail < ui_s(220))
		avail = ui_s(220);
	int bw1 = avail * 24 / 100;
	if(bw1 > ui_s(140)) bw1 = ui_s(140);
	if(bw1 < ui_s(84)) bw1 = ui_s(84);
	int bw2 = avail * 25 / 100;
	if(bw2 > ui_s(146)) bw2 = ui_s(146);
	if(bw2 < ui_s(86)) bw2 = ui_s(86);
	int bw3 = avail * 26 / 100;
	if(bw3 > ui_s(150)) bw3 = ui_s(150);
	if(bw3 < ui_s(88)) bw3 = ui_s(88);
	int bw4 = avail * 16 / 100;
	if(bw4 > ui_s(96)) bw4 = ui_s(96);
	if(bw4 < ui_s(56)) bw4 = ui_s(56);
	int total = bw1 + bw2 + bw3 + bw4 + gap * 3;
	int maxw = w - 2 * pad;
	while(total > maxw) {
		int* ws[4] = {&bw1, &bw2, &bw3, &bw4};
		int* mx = NULL;
		int minw = ui_s(48);
		for(int i = 0; i < 4; i++) {
			if(*ws[i] > minw && (mx == NULL || *ws[i] > *mx))
				mx = ws[i];
		}
		if(mx == NULL)
			break;
		(*mx)--;
		total--;
	}
	int bx = pad;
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
	L->live.x = bx;
	L->live.y = btn_y;
	L->live.w = bw3;
	L->live.h = btn_h;
	bx += bw3 + gap;
	L->refresh.x = bx;
	L->refresh.y = btn_y;
	L->refresh.w = bw4;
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
	int round = ui_s(8);
	graph_fill_round(g, r->x, r->y, r->w, r->h, round, bg);
	graph_round(g, r->x, r->y, r->w, r->h, round, 1, 0xff30363d);
	if(g_front.font != NULL) {
		uint32_t sz = (uint32_t)ui_s(13);
		uint32_t minsz = (uint32_t)ui_s(9);
		if(minsz < 6)
			minsz = 6;
		int avail = r->w - ui_s(8);
		if(avail < 1)
			avail = 1;
		uint32_t tw = 0;
		font_text_size(label, g_front.font, sz, &tw, NULL);
		while(tw > (uint32_t)avail && sz > minsz) {
			sz--;
			font_text_size(label, g_front.font, sz, &tw, NULL);
		}
		graph_draw_text_font_align(g, r->x, r->y, r->w, r->h, label,
				g_front.font, sz, fg, FONT_ALIGN_CENTER);
	}
}

static void menu_paint(graph_t* g) {
	int w = g->w, h = g->h;
	graph_clear(g, 0xff0d1117);
	int hh = ui_s(64);
	graph_fill_rect(g, 0, 0, w, hh, 0xff161b22);
	graph_fill_rect(g, 0, hh - 1, w, 1, 0xff30363d);
	menu_text(g, ui_s(16), ui_s(8), "ewvm - AArch64 Virtual Machine",
			(uint32_t)ui_s(20), 0xffe6edf3);
	char line[400];
	snprintf(line, sizeof(line), "Data: %s", g_front.data_dir);
	menu_text(g, ui_s(16), ui_s(36), line, (uint32_t)ui_s(12), 0xff8b949e);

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

	int rad = ui_s(8);
	graph_fill_round(g, L.list.x, L.list.y, L.list.w, L.list.h, rad,
			0xff161b22);
	graph_round(g, L.list.x, L.list.y, L.list.w, L.list.h, rad, 1,
			0xff30363d);
	if(g_front.nisos == 0) {
		menu_text(g, L.list.x + ui_s(14), L.list.y + ui_s(14),
				"No .iso files found in data directory",
				(uint32_t)ui_s(13), 0xff8b949e);
		menu_text(g, L.list.x + ui_s(14), L.list.y + ui_s(36),
				"Copy a Linux .iso here or into /data/ewvm, then Refresh",
				(uint32_t)ui_s(12), 0xff6e7681);
	} else {
		for(int i = 0; i < L.rows; i++) {
			int idx = g_front.scroll + i;
			if(idx >= g_front.nisos)
				break;
			grect_t row;
			row.x = L.list.x + ui_s(4);
			row.y = L.list.y + ui_s(4) + i * L.row_h;
			row.w = L.list.w - ui_s(8);
			row.h = L.row_h - ui_s(2);
			if(row.h < 2)
				row.h = 2;
			if(idx == g_front.sel_iso) {
				graph_fill_round(g, row.x, row.y, row.w, row.h,
						ui_s(6), 0xff1f6feb);
				menu_text(g, row.x + ui_s(10), row.y + ui_s(5),
						g_front.isos[idx],
						(uint32_t)ui_s(13), 0xffffffff);
			} else {
				menu_text(g, row.x + ui_s(10), row.y + ui_s(5),
						g_front.isos[idx],
						(uint32_t)ui_s(13), 0xffc9d1d9);
			}
		}
		if(g_front.nisos > L.rows) {
			int last = g_front.scroll + L.rows;
			if(last > g_front.nisos)
				last = g_front.nisos;
			char sc[64];
			snprintf(sc, sizeof(sc), "%d-%d / %d",
					g_front.scroll + 1, last, g_front.nisos);
			menu_text(g, L.list.x + L.list.w - ui_s(110),
					L.list.y + ui_s(6),
					sc, (uint32_t)ui_s(11), 0xff6e7681);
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
	menu_text(g, ui_s(16), L.install.y - ui_s(22), diskline,
			(uint32_t)ui_s(12), 0xff8b949e);

	int can_install = g_front.nisos > 0 && g_front.sel_iso >= 0;
	int can_start = disk_exists(NULL);
	draw_button(g, &L.install, "Install ISO",
			can_install ? 0xff238636 : 0xff21262d,
			can_install ? 0xffffffff : 0xff6e7681);
	draw_button(g, &L.start, "Start System",
			can_start ? 0xff1f6feb : 0xff21262d,
			can_start ? 0xffffffff : 0xff6e7681);
	draw_button(g, &L.live, "Run ISO Live",
			can_install ? 0xff8957e5 : 0xff21262d,
			can_install ? 0xffffffff : 0xff6e7681);
	draw_button(g, &L.refresh, "Refresh", 0xff30363d, 0xffc9d1d9);

	if(g_front.status[0] != '\0') {
		menu_text(g, ui_s(16), h - ui_s(26), g_front.status,
				(uint32_t)ui_s(12),
				g_front.status_err ? 0xffff7b72 : 0xff7ee787);
	} else {
		menu_text(g, ui_s(16), h - ui_s(26),
				"Install ISO writes disk.img; Run ISO Live boots the selected .iso directly (no disk); Start System boots disk.img.",
				(uint32_t)ui_s(12), 0xff6e7681);
	}
}

#define RUN_TOPBAR_H 30

static void running_stop_rect(grect_t* r) {
	int w = g_front.win_w > 0 ? g_front.win_w : ui_s(640);
	r->w = ui_s(96);
	r->h = ui_s(24);
	r->x = w - r->w - ui_s(8);
	r->y = ui_s(3);
	if(r->x < ui_s(4))
		r->x = ui_s(4);
}

static int guest_fb_ready(void) {
	host_ctx_t* c = g_front.ctx;
	return c != NULL && c->fb != NULL && c->fb_w > 0 && c->fb_h > 0;
}

static int running_term_mode(void) {
	host_ctx_t* c = g_front.ctx;
	if(c == NULL || c->fb == NULL || c->fb_w == 0 || c->fb_h == 0)
		return 1;
	if(g_front.view_pref == 1)
		return 1;
	if(g_front.view_pref == 2)
		return 0;
	/* auto: stay on the serial console for the whole boot. The guest
	   display goes through content/blank cycles while booting (logo,
	   screen clears, modesets), so any time-based fallback ping-pongs
	   the view. Switch to the display one-way only: once the serial
	   login prompt is up AND the guest fb shows real, sustained content
	   (not a lone cursor on black), latch to the display for the rest
	   of the run. Blank frames after that never switch back; the user
	   can always toggle manually. */
	if(!c->fb_shown) {
		uint64_t now = cb_mono_ns(NULL);
		if(g_front.boot_phase >= 3 && c->fb_nonblank &&
				c->fb_content_ns != 0 &&
				now - c->fb_content_ns >= 1000000000ULL)
			c->fb_shown = 1;
	}
	return c->fb_shown ? 0 : 1;
}

static void running_view_rect(grect_t* r) {
	int w = g_front.win_w > 0 ? g_front.win_w : ui_s(640);
	r->w = ui_s(84);
	r->h = ui_s(24);
	r->y = ui_s(3);
	r->x = w - ui_s(104) - ui_s(6) - r->w;
	if(r->x < ui_s(4))
		r->x = ui_s(4);
}

static void running_paint(graph_t* g) {
	graph_clear(g, 0xff0d1117);
	host_ctx_t* c = g_front.ctx;
	int top = ui_s(RUN_TOPBAR_H);
	int ah = g->h - top;
	if(ah < 1)
		ah = 1;
	int term_mode = running_term_mode();
	if(!term_mode && c != NULL && c->fb != NULL && c->fb_w > 0 && c->fb_h > 0) {
		x_blit_area(g, c->fb, (int)c->fb_w, (int)c->fb_h,
				0, top, g->w, ah);
	} else if(g_front.term_inited) {
		if(g_front.term_w != g->w || g_front.term_h != ah) {
			gterminal_resize(&g_front.term, (uint32_t)g->w, (uint32_t)ah);
			g_front.term_w = g->w;
			g_front.term_h = ah;
		}
		graph_fill_rect(g, 0, top, g->w, ah, g_front.term.bg_color);
		gterminal_invalidate(&g_front.term);
		gterminal_paint(&g_front.term, g, 0, top, g->w, ah);
		if(c != NULL && c->serial_total == 0 && g_front.font != NULL) {
			grect_t r;
			r.x = 0; r.y = top; r.w = g->w; r.h = ah;
			graph_draw_text_font_align(g, r.x, r.y, r.w, r.h,
					g_front.live_mode ?
					"Booting live ISO... (no serial output yet)" :
					"Guest starting...",
					g_front.font, (uint32_t)ui_s(14),
					0xff8b949e, FONT_ALIGN_CENTER);
		}
	} else if(g_front.font != NULL) {
		grect_t r;
		r.x = 0; r.y = top; r.w = g->w; r.h = ah;
		graph_draw_text_font_align(g, r.x, r.y, r.w, r.h,
				"Guest starting...", g_front.font,
				(uint32_t)ui_s(16), 0xff8b949e,
				FONT_ALIGN_CENTER);
	}
	/* the guest framebuffer is consumed here (or intentionally hidden while
	   the console view is active); either way this snapshot is handled */
	if(c != NULL)
		c->fb_dirty = 0;
	/* top status bar: progress details + view toggle + Stop button */
	graph_fill_rect(g, 0, 0, g->w, top, 0xff161b22);
	graph_fill_rect(g, 0, top - 1, g->w, 1, 0xff30363d);
	grect_t sr;
	running_stop_rect(&sr);
	int clip_right = sr.x - ui_s(6);
	grect_t vr;
	vr.x = 0;
	if(guest_fb_ready()) {
		running_view_rect(&vr);
		clip_right = vr.x - ui_s(6);
	}
	char st[256];
	format_run_status(st, sizeof(st));
	if(g_front.font != NULL) {
		int clip_x = ui_s(6);
		graph_set_clip(g, clip_x, 0, clip_right - clip_x, top);
		graph_draw_text_font(g, ui_s(10), ui_s(7), st, g_front.font,
				(uint32_t)ui_s(12), 0xffc9d1d9);
		graph_unset_clip(g);
	}
	if(guest_fb_ready()) {
		draw_button(g, &vr, term_mode ? "Display" : "Console",
				0xff30363d, 0xffc9d1d9);
	}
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

/* mode: 0 = boot installed disk, 1 = install ISO onto disk, 2 = live-boot ISO only */
static void start_vm(int mode) {
	if(g_front.vm != NULL)
		return;
	int install = mode == 1;
	int live = mode == 2;
	if((install || live) && (g_front.sel_iso < 0 ||
			g_front.sel_iso >= g_front.nisos)) {
		set_status("Select an .iso file first", 1);
		if(g_front.xwin != NULL)
			xwin_repaint(g_front.xwin);
		return;
	}
	if(!install && !live && !disk_exists(NULL)) {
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
	if(!live) {
		ewvm_disk_cfg_t* d = &c.disks[c.ndisks++];
		memset(d, 0, sizeof(*d));
		snprintf(d->path, sizeof(d->path), "%s", g_front.disk_path);
		d->is_iso = 0;
		d->read_only = 0;
		d->create = install ? 1 : 0;
		d->create_size = EWVM_MGR_DISK_SIZE;
	}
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
	g_front.mouse_acc_x = 0;
	g_front.mouse_acc_y = 0;
	g_front.stop_arm = 0;
	host_ctx_t* ctx = g_front.ctx;
	if(ctx != NULL) {
		ctx->fb_w = 0;
		ctx->fb_h = 0;
		ctx->fb_dirty = 0;
		ctx->fb_nonblank = 0;
		ctx->fb_shown = 0;
		ctx->fb_nonblank_ns = 0;
		ctx->fb_content_ns = 0;
		ctx->serial_total = 0;
		ctx->serial_last_ns = 0;
		ctx->serial_bytes = 0;
	}
	term_reset();
	g_front.live_mode = live;
	g_front.view_pref = 0;
	g_front.boot_phase = 0;
	g_front.serial_tail_len = 0;
	g_front.serial_tail[0] = '\0';
	g_front.serial_detail[0] = '\0';
	g_front.run_start_ns = cb_mono_ns(NULL);
	g_front.last_repaint_ns = 0;
	g_front.stat_last_ns = 0;
	g_front.stat_last_ic = 0;
	g_front.stat_mips = 0;
	g_front.term_w = 0;
	g_front.term_h = 0;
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
		int row = (y - (L.list.y + ui_s(4))) / L.row_h;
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
	} else if(pt_in_rect(x, y, &L.live)) {
		start_vm(2);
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
		if(pressed) {
			char sb[8];
			int sn = serial_key_bytes(ev->value.im.value, sb);
			if(sn > 0)
				ewvm_serial_rx(vm, sb, (uint32_t)sn);
		}
		return;
	}
	if(ev->type == XEVT_MOUSE) {
		int32_t dx = scale_mouse_delta(&g_front.mouse_acc_x,
				ev->value.mouse.rx);
		int32_t dy = scale_mouse_delta(&g_front.mouse_acc_y,
				ev->value.mouse.ry);
		int button = ev->value.mouse.button;
		if(button == MOUSE_BUTTON_SCROLL_UP ||
				button == MOUSE_BUTTON_SCROLL_DOWN) {
			if(running_term_mode() && g_front.term_inited) {
				gterminal_scroll(&g_front.term,
						button == MOUSE_BUTTON_SCROLL_UP ? -1 : 1);
				g_front.term_dirty = 1;
				if(g_front.xwin != NULL)
					xwin_repaint(g_front.xwin);
			} else if(vm->mouse != NULL) {
				virtio_input_push_wheel((ewvm_virtio_dev_t*)vm->mouse,
					button == MOUSE_BUTTON_SCROLL_UP ? 1 : -1);
			}
			return;
		}
		uint32_t bit = 0;
		if(button == MOUSE_BUTTON_LEFT)
			bit = 1;
		else if(button == MOUSE_BUTTON_RIGHT)
			bit = 2;
		else if(button == MOUSE_BUTTON_MID)
			bit = 4;
		/* Stop System / view toggle overlay buttons (left click). */
		if(bit == 1) {
			gpos_t p = xwin_get_inside_pos(xwin,
					ev->value.mouse.x, ev->value.mouse.y);
			if(guest_fb_ready()) {
				grect_t vr;
				running_view_rect(&vr);
				if(pt_in_rect(p.x, p.y, &vr)) {
					if(ev->state == MOUSE_STATE_CLICK) {
						int term = running_term_mode();
						g_front.view_pref = term ? 2 : 1;
						if(g_front.xwin != NULL)
							xwin_repaint(g_front.xwin);
					}
					return;
				}
			}
			grect_t sr;
			running_stop_rect(&sr);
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
	uint64_t slice_ns = 12ULL * 1000000ULL;
	int stopped = 0;
	while(cb_mono_ns(NULL) - t0 < slice_ns) {
		if(!ewvm_running(g_front.vm)) {
			stopped = 1;
			break;
		}
		if(ewvm_step(g_front.vm, 16000) != 0) {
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
	if(g_front.xwin != NULL && c != NULL) {
		uint64_t now = cb_mono_ns(NULL);
		int dirty = (c->fb_dirty != 0) || (g_front.term_dirty != 0);
		uint64_t interval = dirty ? 80ULL * 1000000ULL : 120ULL * 1000000ULL;
		if(now - g_front.last_repaint_ns >= interval) {
			g_front.last_repaint_ns = now;
			if(dirty)
				g_front.term_dirty = 0;
			else if(g_front.term_inited)
				gterminal_flash(&g_front.term);
			xwin_repaint(g_front.xwin);
		}
	}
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

	/* x_init() loads the theme and refreshes the libx HiDPI cache, so it
	   must run before any ui_s()/term_init() scaling below. */
	x_t x;
	memset(&x, 0, sizeof(x));
	x_init(&x, NULL);
	g_front.x = &x;

	g_front.font = font_new(DEFAULT_SYSTEM_FONT, true);
	term_init();
	ctx->serial_sink = gui_serial_sink;
	ctx->serial_sink_priv = NULL;
	ctx->serial_total = 0;
	g_front.run_start_ns = cb_mono_ns(NULL);

	if(g_front.manager) {
		g_front.state = FRONT_STATE_MENU;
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

	int w = cfg->gpu_enabled && cfg->gpu_width > 0 ? (int)cfg->gpu_width : 720;
	int hgt = cfg->gpu_enabled && cfg->gpu_height > 0 ? (int)cfg->gpu_height : 480;
	if(w < 320) w = 320;
	if(hgt < 240) hgt = 240;
	int win_w = ui_s(w);
	int win_h = ui_s(hgt);
	xwin_t* xwin = xwin_open(&x, -1, ui_s(48), ui_s(48), win_w, win_h,
			"ewvm", XWIN_STYLE_NORMAL);
	if(xwin == NULL) {
		if(g_front.vm != NULL) {
			ewvm_destroy(g_front.vm);
			g_front.vm = NULL;
		}
		term_close();
		if(g_front.font != NULL) {
			font_free(g_front.font);
			g_front.font = NULL;
		}
		return 1;
	}
	g_front.xwin = xwin;
	g_front.win_w = win_w;
	g_front.win_h = win_h;
	x.on_loop = on_loop;
	xwin->on_event = on_event;
	xwin->on_repaint = on_repaint;
	xwin_set_visible(xwin, true);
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
	ctx->serial_sink = NULL;
	ctx->serial_sink_priv = NULL;
	term_close();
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
#ifdef __ewokos__
	/* The guest reads the PL031 RTC within the first seconds of boot.
	 * libgloss' epoch anchor (/dev/time, fed by timed's NTP sync) may
	 * not be ready yet right after EwokOS boot; until it is,
	 * gettimeofday() reports raw uptime and the guest would date itself
	 * to 1970 (or fall back to the ISO build date), failing every TLS
	 * certificate check.  Wait for a sane epoch before starting the VM,
	 * anchoring our own clock via NTP if timed stays unsynced. */
	for(int i = 0; i < 75; i++) {
		struct timeval tv;
		if(gettimeofday(&tv, NULL) == 0 && tv.tv_sec > 1700000000)
			break;
		if(i == 5 || i == 30 || i == 55) {
			rtc_try_ntp();
			if(rtc_wall_ns != 0)
				break;
		}
		usleep(200000);
	}
#endif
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
