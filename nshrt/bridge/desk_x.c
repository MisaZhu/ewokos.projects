/* desk_x.c — Desk Protocol client API implemented on xserverd/libx.
 *
 * nshrt runs the NSH runtime (nshdesk's Rust staticlib + ewok_abi C bridges)
 * directly against xserverd: no deskd, no desktop shell, no WM policy. The
 * runtime's desk_* calls land here; windows are ordinary libx xwin_t clients
 * (xwm draws the decorations), surfaces are plain single-buffered shm canvases
 * blitted into the xwin workspace on commit, and xserverd input events are
 * translated into desk_event_t records the runtime already understands.
 *
 * Key invariants (mirroring deskd semantics the runtime relies on):
 *  - win_id == xinfo shm handle, so xevent_t.win resolves directly.
 *  - desk_surface_commit only returns DESK_OK when the surface is bound to a
 *    mapped window; every accepted commit produces exactly one FRAME_DONE
 *    (the runtime gates its render loop on it).
 *  - the xwin close button queues WIN_CLOSE and aborts the libx close; the
 *    window is torn down only by desk_win_destroy (runtime owns lifetime).
 */
#include <desk/client.h>

#include <x/x.h>
#include <x/xwin.h>
#include <ewoksys/ipc.h>
#include <ewoksys/vfs.h>
#include <ewoksys/proc.h>
#include <ewoksys/kernel_tic.h>
#include <ewoksys/keydef.h>
#include <sys/shm.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

#define DX_MAX_WINS    32
#define DX_MAX_SURFS   64
#define DX_EV_Q_CAP    512

/* ---- subsurface registration ----------------------------------------------
 * Subsurface engines (desk-sokol3d & co) are separate processes with their own
 * desk_x instance, so window-bound state cannot be shared directly. Instead
 * the engine publishes its offscreen pixel shm + rect into a small registry
 * segment keyed by the parent win_id; the parent's desk_x composites those
 * pixels under (z<0) or over (z>=0) its own surface on every repaint. xserverd
 * has no child-window concept, so this parent-side composite is what replaces
 * deskd's subsurface stacking. */
#define DX_SUB_MAGIC    0x44585342u /* "DXSB" */
#define DX_SUB_SLOTS    4
#define DX_SUB_PROBE_US 250000ull

typedef struct {
    int32_t  active;     /* 1 live, 0 free */
    int32_t  shm_id;     /* engine pixel segment */
    uint32_t width, height, stride;
    int32_t  x, y;       /* parent-window-relative rect */
    uint32_t rw, rh;
    uint32_t flags;      /* DESK_SUBSURF_FLAG_* */
    int32_t  z_order;    /* <0 underlay */
    uint32_t frame_seq;  /* bumped by the engine on every accepted commit */
    uint32_t owner_pid;
} dx_sub_slot_t;

typedef struct dx_sub_reg {
    uint32_t magic;
    uint32_t seq;
    uint32_t parent_pid; /* parent process pid, filled on first parent attach;
                          * engines poll it to exit when the parent dies (an
                          * offscreen present never round-trips the server, so
                          * without this a killed parent orphans the engine). */
    dx_sub_slot_t slot[DX_SUB_SLOTS];
} dx_sub_reg_t;

static key_t sub_reg_key(int32_t parent_win_id) {
    return (key_t)(DX_SUB_MAGIC ^ ((uint32_t)parent_win_id * 2654435761u));
}

/* Engine side: one registration segment per parent window. The segment is
 * never removed (a few bytes per parent win_id): the parent may hold it
 * attached across engine restarts, and SysV semantics would leave it reading
 * a dead mapping otherwise. */
static dx_sub_reg_t* _sub_reg;
static int32_t _sub_reg_parent = -1;

static uint64_t now_us64(void) {
    uint64_t ns = 0;
    if(kernel_tic_nsec(&ns) == 0)
        return ns / 1000ull;
    return (uint64_t)kernel_tic_ms(0) * 1000ull;
}

typedef struct {
    desk_surface_t raw;
    bool in_use;
    int32_t bound_win; /* win_id or -1 */
    int32_t sub_parent; /* offscreen subsurface: parent win_id, -1 when window-bound */
    int32_t sub_slot;   /* slot index in the parent's registration shm */
} dx_surf_t;

typedef struct {
    xwin_t* xwin;
    int32_t win_id;
    desk_win_configure_t conf;
    uint32_t type;
    char title[DESK_MAX_TITLE];
    char app_id[DESK_MAX_APP_ID];
    dx_surf_t* surf;
    bool shown;
    bool grabbed;
    uint32_t lifecycle;
    int64_t pending_frame; /* frame_id awaiting FRAME_DONE, -1 when idle */
    bool damage_full;
    grect_t damage;
    /* parent-side subsurface compositing state (registration shm of engines) */
    struct dx_sub_reg* sub_reg;
    uint64_t sub_probe_us;
    void* sub_px[DX_SUB_SLOTS];
    int32_t sub_px_id[DX_SUB_SLOTS];
    uint32_t sub_seen[DX_SUB_SLOTS];
} dx_win_t;

struct desk_conn {
    x_t x;
    uint32_t conn_flags;
    int32_t status;
    desk_rep_hello_t hello;
    uint32_t seq;
    desk_event_t q[DX_EV_Q_CAP];
    uint32_t q_head, q_count;
    uint32_t modifiers;
    uint32_t buttons;
    bool touch_seen;
    int32_t hover_win;
    bool win_subscribed;
    uint32_t theme_generation;
    uint32_t color_scheme;
    uint32_t accent_argb;
    char theme_name[DESK_MAX_THEME_NAME];
    char clip_mime[64];
    uint8_t clip_data[4096];
    uint32_t clip_len;
};

static dx_win_t _wins[DX_MAX_WINS];
static dx_surf_t _surfs[DX_MAX_SURFS];
static uint32_t _shm_seq = 1;

/* ---- small helpers -------------------------------------------------------- */

static int32_t i32_min(int32_t a, int32_t b) { return a < b ? a : b; }

uint32_t desk_time_us(void) {
    uint64_t ns = 0;
    if(kernel_tic_nsec(&ns) == 0)
        return (uint32_t)(ns / 1000ull);
    return (uint32_t)(kernel_tic_ms(0) * 1000ull);
}

static void ev_push(desk_conn_t* c, uint16_t type, const void* payload, uint32_t len) {
    if(c == NULL || c->q_count >= DX_EV_Q_CAP)
        return;
    desk_event_t* e = &c->q[(c->q_head + c->q_count) % DX_EV_Q_CAP];
    memset(e, 0, sizeof(*e));
    e->hdr.magic = DESK_MSG_MAGIC;
    e->hdr.type = type;
    e->hdr.size = DESK_MSG_HEADER_SIZE + len;
    e->hdr.seq = ++c->seq;
    if(payload != NULL && len > 0)
        memcpy(&e->u, payload, len);
    c->q_count++;
}

static bool ev_pop(desk_conn_t* c, desk_event_t* out) {
    if(c == NULL || c->q_count == 0)
        return false;
    *out = c->q[c->q_head];
    c->q_head = (c->q_head + 1) % DX_EV_Q_CAP;
    c->q_count--;
    return true;
}

static dx_win_t* win_get(int32_t win_id) {
    for(int i = 0; i < DX_MAX_WINS; i++) {
        if(_wins[i].xwin != NULL && _wins[i].win_id == win_id)
            return &_wins[i];
    }
    return NULL;
}

static dx_surf_t* surf_get(int32_t id) {
    if(id < 1 || id > DX_MAX_SURFS)
        return NULL;
    dx_surf_t* s = &_surfs[id - 1];
    return s->in_use ? s : NULL;
}

static uint32_t desk_state_of(uint32_t xstate) {
    if(xstate == XWIN_STATE_MAX) return DESK_WIN_STATE_MAXIMIZED;
    if(xstate == XWIN_STATE_MIN) return DESK_WIN_STATE_MINIMIZED;
    return DESK_WIN_STATE_NORMAL;
}

static void lifecycle_set(desk_conn_t* c, dx_win_t* w, uint32_t state, uint32_t reason) {
    if(w->lifecycle == state)
        return;
    w->lifecycle = state;
    desk_evt_win_lifecycle_t lc = {0};
    lc.win_id = w->win_id;
    lc.state = state;
    lc.reason = reason;
    ev_push(c, DESK_EVT_WIN_LIFECYCLE, &lc, sizeof(lc));
}

/* Push a WIN_CONFIGURE whenever the live xwin geometry/state drifted from the
 * last snapshot the runtime holds (server-side move/resize/max/restore). */
static void sync_conf(desk_conn_t* c, dx_win_t* w) {
    if(w == NULL || w->xwin == NULL || w->xwin->xinfo == NULL)
        return;
    xinfo_t* xi = w->xwin->xinfo;
    uint32_t state = desk_state_of(xi->state);
    if(w->conf.x == xi->wsr.x && w->conf.y == xi->wsr.y &&
            w->conf.width == xi->wsr.w && w->conf.height == xi->wsr.h &&
            w->conf.state == state)
        return;
    w->conf.x = xi->wsr.x;
    w->conf.y = xi->wsr.y;
    w->conf.width = xi->wsr.w;
    w->conf.height = xi->wsr.h;
    w->conf.state = state;
    w->conf.epoch++;
    desk_evt_win_configure_t ev = {0};
    ev.conf = w->conf;
    ev_push(c, DESK_EVT_WIN_CONFIGURE, &ev, sizeof(ev));
}

static void hover_leave(desk_conn_t* c) {
    if(c->hover_win < 0)
        return;
    desk_evt_win_simple_t s = {0};
    s.win_id = c->hover_win;
    ev_push(c, DESK_EVT_POINTER_LEAVE, &s, sizeof(s));
    c->hover_win = -1;
}

static void hover_enter(desk_conn_t* c, dx_win_t* w, int32_t x, int32_t y) {
    if(c->hover_win == w->win_id)
        return;
    hover_leave(c);
    desk_evt_pointer_enter_t e = {0};
    e.win_id = w->win_id;
    e.x = x;
    e.y = y;
    ev_push(c, DESK_EVT_POINTER_ENTER, &e, sizeof(e));
    c->hover_win = w->win_id;
}

/* ---- input translation ---------------------------------------------------- */

static uint32_t hid_of(int32_t kc) {
    switch(kc) {
    case KEY_ENTER: return DESK_KEY_ENTER;
    case KEY_TAB: return DESK_KEY_TAB;
    case KEY_ESC: return DESK_KEY_ESC;
    case KEY_BACKSPACE: case CONSOLE_LEFT: return DESK_KEY_BACKSPACE;
    case KEY_SPACE: return DESK_KEY_SPACE;
    case KEY_RIGHT: return DESK_KEY_RIGHT;
    case KEY_UP: return DESK_KEY_UP;
    case KEY_LEFT: return DESK_KEY_LEFT;
    case KEY_DOWN: return DESK_KEY_DOWN;
    case KEY_HOME: return DESK_KEY_HOME;
    case KEY_END: return DESK_KEY_END;
    case KEY_LSHIFT: return DESK_KEY_LEFTSHIFT;
    case KEY_RSHIFT: return DESK_KEY_RIGHTSHIFT;
    case KEY_CTRL: return DESK_KEY_LEFTCTRL;
    default: break;
    }
    if(kc >= 'a' && kc <= 'z') return DESK_KEY_A + (kc - 'a');
    if(kc >= 'A' && kc <= 'Z') return DESK_KEY_A + (kc - 'A');
    if(kc >= '1' && kc <= '9') return DESK_KEY_1 + (kc - '1');
    if(kc == '0') return DESK_KEY_0;
    switch(kc) {
    case '-': case '_': return DESK_KEY_MINUS;
    case '=': case '+': return DESK_KEY_EQUAL;
    case '[': case '{': return DESK_KEY_LEFTBRACE;
    case ']': case '}': return DESK_KEY_RIGHTBRACE;
    case '\\': case '|': return DESK_KEY_BACKSLASH;
    case ';': case ':': return DESK_KEY_SEMICOLON;
    case '\'': case '"': return DESK_KEY_APOSTROPHE;
    case '`': case '~': return DESK_KEY_GRAVE;
    case ',': case '<': return DESK_KEY_COMMA;
    case '.': case '>': return DESK_KEY_DOT;
    case '/': case '?': return DESK_KEY_SLASH;
    default: return DESK_KEY_NONE;
    }
}

static void on_im(desk_conn_t* c, dx_win_t* w, xevent_t* xe) {
    bool press = (xe->state == XIM_STATE_PRESS);
    int32_t kc = xe->value.im.key_code;
    int32_t val = xe->value.im.value;

    if(kc == KEY_LSHIFT || kc == KEY_RSHIFT) {
        if(press) c->modifiers |= DESK_MOD_SHIFT;
        else c->modifiers &= ~DESK_MOD_SHIFT;
    }
    else if(kc == KEY_CTRL) {
        if(press) c->modifiers |= DESK_MOD_CTRL;
        else c->modifiers &= ~DESK_MOD_CTRL;
    }

    uint32_t hid = hid_of(kc);
    if(hid == DESK_KEY_NONE)
        hid = hid_of(val);
    uint32_t mods = c->modifiers |
        (xe->value.im.shift ? DESK_MOD_SHIFT : 0) |
        (xe->value.im.ctrl ? DESK_MOD_CTRL : 0);

    if(hid != DESK_KEY_NONE) {
        desk_evt_key_t k = {0};
        k.win_id = w->win_id;
        k.keycode = hid;
        k.modifiers = mods;
        ev_push(c, press ? DESK_EVT_KEY_PRESS : DESK_EVT_KEY_RELEASE, &k, sizeof(k));
    }
    /* printable text travels separately so layout/IME never leaks into keys */
    if(press && val >= 0x20 && val <= 0x7E && !(mods & DESK_MOD_CTRL)) {
        desk_evt_text_input_t t = {0};
        t.win_id = w->win_id;
        t.len = 1;
        t.text[0] = (char)val;
        ev_push(c, DESK_EVT_TEXT_INPUT, &t, sizeof(t));
    }
}

static uint32_t btn_bit(int32_t button) {
    if(button == MOUSE_BUTTON_MID) return DESK_BTN_MIDDLE;
    if(button == MOUSE_BUTTON_RIGHT) return DESK_BTN_RIGHT;
    return DESK_BTN_LEFT;
}

static void on_mouse(desk_conn_t* c, dx_win_t* w, xevent_t* xe) {
    int32_t x = xe->value.mouse.x;
    int32_t y = xe->value.mouse.y;
    int32_t btn = xe->value.mouse.button;

    /* wheel notches arrive as MOVE with a scroll button */
    if(xe->state == MOUSE_STATE_MOVE &&
            btn >= MOUSE_BUTTON_SCROLL_UP && btn <= MOUSE_BUTTON_SCROLL_RIGHT) {
        desk_evt_pointer_axis_t a = {0};
        a.win_id = w->win_id;
        a.x = x;
        a.y = y;
        a.axis = (btn == MOUSE_BUTTON_SCROLL_LEFT || btn == MOUSE_BUTTON_SCROLL_RIGHT)
            ? DESK_AXIS_HORIZONTAL : DESK_AXIS_VERTICAL;
        a.value = (btn == MOUSE_BUTTON_SCROLL_UP || btn == MOUSE_BUTTON_SCROLL_LEFT)
            ? DESK_AXIS_UNIT : -DESK_AXIS_UNIT;
        a.modifiers = c->modifiers;
        ev_push(c, DESK_EVT_POINTER_AXIS, &a, sizeof(a));
        return;
    }

    /* once raw MT frames flow, the server also synthesizes an absolute mouse
       stream for the lone finger: drop it or every tap would double-fire */
    if(c->touch_seen && xe->value.mouse.relative == 0)
        return;

    hover_enter(c, w, x, y);

    if(xe->state == MOUSE_STATE_MOVE || xe->state == MOUSE_STATE_DRAG) {
        desk_evt_pointer_motion_t m = {0};
        m.win_id = w->win_id;
        m.x = x;
        m.y = y;
        m.dx = xe->value.mouse.rx;
        m.dy = xe->value.mouse.ry;
        m.modifiers = c->modifiers;
        ev_push(c, DESK_EVT_POINTER_MOTION, &m, sizeof(m));
    }
    else if(xe->state == MOUSE_STATE_DOWN || xe->state == MOUSE_STATE_UP) {
        bool down = (xe->state == MOUSE_STATE_DOWN);
        uint32_t bit = btn_bit(btn);
        if(down) c->buttons |= bit;
        else c->buttons &= ~bit;
        desk_evt_pointer_button_t b = {0};
        b.win_id = w->win_id;
        b.x = x;
        b.y = y;
        b.button = bit;
        b.buttons = c->buttons;
        b.modifiers = c->modifiers;
        ev_push(c, DESK_EVT_POINTER_BUTTON, &b, sizeof(b));
    }
    /* CLICK / DOUBLE_CLICK are promotions of an already-delivered UP */
}

static void on_touch_mt(desk_conn_t* c, dx_win_t* w, xevent_t* xe) {
    int count = xe->state;
    if(count < 0) count = 0;
    if(count > X_TOUCH_MAX) count = X_TOUCH_MAX;
    c->touch_seen = true;
    for(int i = 0; i < count; i++) {
        touch_evt_t* t = &xe->value.touch.touchs[i];
        uint16_t type;
        switch(t->state) {
        case TOUCH_STATE_PRESS: type = DESK_EVT_TOUCH_DOWN; break;
        case TOUCH_STATE_MOVE: type = DESK_EVT_TOUCH_MOTION; break;
        case TOUCH_STATE_CANCEL: type = DESK_EVT_TOUCH_CANCEL; break;
        default: type = DESK_EVT_TOUCH_UP; break;
        }
        desk_evt_touch_t e = {0};
        e.win_id = w->win_id;
        e.slot = i;
        e.id = (int32_t)t->id;
        e.x = t->x;
        e.y = t->y;
        e.pressure = DESK_PRESSURE_MAX / 2;
        ev_push(c, type, &e, sizeof(e));
    }
}

/* ---- xwin callbacks ------------------------------------------------------- */

static bool cb_close(xwin_t* xw) {
    dx_win_t* w = (dx_win_t*)xw->data;
    if(w != NULL) {
        desk_evt_win_simple_t s = {0};
        s.win_id = w->win_id;
        s.value = DESK_WIN_CLOSE_USER;
        ev_push((desk_conn_t*)xw->x->data, DESK_EVT_WIN_CLOSE, &s, sizeof(s));
    }
    return false; /* the runtime decides when the window really goes away */
}

static void cb_move(xwin_t* xw) {
    sync_conf((desk_conn_t*)xw->x->data, (dx_win_t*)xw->data);
}

static void cb_resize(xwin_t* xw) {
    sync_conf((desk_conn_t*)xw->x->data, (dx_win_t*)xw->data);
}

static void cb_focus(xwin_t* xw) {
    desk_conn_t* c = (desk_conn_t*)xw->x->data;
    dx_win_t* w = (dx_win_t*)xw->data;
    if(w == NULL) return;
    desk_evt_win_simple_t s = {0};
    s.win_id = w->win_id;
    ev_push(c, DESK_EVT_WIN_FOCUS_IN, &s, sizeof(s));
    lifecycle_set(c, w, DESK_LIFECYCLE_ACTIVE, DESK_LIFECYCLE_REASON_FOCUS);
}

static void cb_unfocus(xwin_t* xw) {
    desk_conn_t* c = (desk_conn_t*)xw->x->data;
    dx_win_t* w = (dx_win_t*)xw->data;
    if(w == NULL) return;
    desk_evt_win_simple_t s = {0};
    s.win_id = w->win_id;
    ev_push(c, DESK_EVT_WIN_FOCUS_OUT, &s, sizeof(s));
    lifecycle_set(c, w, w->shown ? DESK_LIFECYCLE_INACTIVE : DESK_LIFECYCLE_BACKGROUND,
            DESK_LIFECYCLE_REASON_FOCUS);
}

static void cb_show(xwin_t* xw) {
    desk_conn_t* c = (desk_conn_t*)xw->x->data;
    dx_win_t* w = (dx_win_t*)xw->data;
    if(w == NULL) return;
    w->shown = true;
    sync_conf(c, w);
    lifecycle_set(c, w,
            (xw->xinfo != NULL && xw->xinfo->focused)
                ? DESK_LIFECYCLE_ACTIVE : DESK_LIFECYCLE_INACTIVE,
            DESK_LIFECYCLE_REASON_MINIMIZE);
}

static void cb_hide(xwin_t* xw) {
    desk_conn_t* c = (desk_conn_t*)xw->x->data;
    dx_win_t* w = (dx_win_t*)xw->data;
    if(w == NULL) return;
    w->shown = false;
    if(c->hover_win == w->win_id)
        hover_leave(c);
    lifecycle_set(c, w, DESK_LIFECYCLE_BACKGROUND, DESK_LIFECYCLE_REASON_MINIMIZE);
}

/* ---- parent-side subsurface compositing ------------------------------------ */

/* Open the engine registration segment for this window (created lazily by the
 * engine process) and keep one attachment per live pixel segment. */
static bool sub_sync(dx_win_t* w) {
    if(w->sub_reg == NULL) {
        uint64_t now = now_us64();
        if(now < w->sub_probe_us)
            return false;
        w->sub_probe_us = now + DX_SUB_PROBE_US;
        int32_t id = shmget(sub_reg_key(w->win_id), (int32_t)sizeof(dx_sub_reg_t), 0666);
        if(id == -1)
            return false;
        dx_sub_reg_t* r = (dx_sub_reg_t*)shmat(id, 0, 0);
        if(r == (void*)-1)
            return false;
        if(r->magic != DX_SUB_MAGIC) {
            shmdt(r);
            return false;
        }
        w->sub_reg = r;
        r->parent_pid = (uint32_t)getpid();
    }
    bool any = false;
    for(int i = 0; i < DX_SUB_SLOTS; i++) {
        dx_sub_slot_t* sl = &w->sub_reg->slot[i];
        if(!sl->active) {
            if(w->sub_px[i] != NULL) {
                shmdt(w->sub_px[i]);
                w->sub_px[i] = NULL;
                w->sub_px_id[i] = -1;
            }
            continue;
        }
        any = true;
        if(w->sub_px_id[i] != sl->shm_id) {
            if(w->sub_px[i] != NULL)
                shmdt(w->sub_px[i]);
            w->sub_px[i] = NULL;
            w->sub_px_id[i] = -1;
            void* p = shmat(sl->shm_id, 0, 0);
            if(p != (void*)-1) {
                w->sub_px[i] = p;
                w->sub_px_id[i] = sl->shm_id;
            }
        }
    }
    return any;
}

/* Engine-side liveness probe: an offscreen subsurface present only bumps the
 * registration shm, so the engine never learns from the server that its parent
 * window (or process) is gone. Poll the parent pid the parent stamped on attach
 * and quit once it no longer exists, instead of orphaning and holding the GPU. */
bool desk_sub_parent_gone(void) {
    if(_sub_reg == NULL || _sub_reg->parent_pid == 0)
        return false;
    procinfo_t info;
    return proc_info((int)_sub_reg->parent_pid, &info) != 0;
}

/* Blit one engine surface into the workspace at its parent-relative rect,
 * clipped to the canvas; nearest-neighbour scale when the engine renders at a
 * different resolution than the rect (render_limit cap). */
static void sub_blit(graph_t* g, const dx_sub_slot_t* sl, const void* px) {
    int32_t rw = (int32_t)sl->rw, rh = (int32_t)sl->rh;
    if(rw <= 0 || rh <= 0 || px == NULL)
        return;
    int32_t x0 = sl->x < 0 ? 0 : sl->x;
    int32_t y0 = sl->y < 0 ? 0 : sl->y;
    int32_t x1 = sl->x + rw > g->w ? g->w : sl->x + rw;
    int32_t y1 = sl->y + rh > g->h ? g->h : sl->y + rh;
    if(x1 <= x0 || y1 <= y0)
        return;
    uint32_t sw = sl->width, sh = sl->height;
    if(sw == 0 || sh == 0 || sl->stride < sw * 4)
        return;
    const uint8_t* src = (const uint8_t*)px;
    uint8_t* dst = (uint8_t*)g->buffer;
    bool ident = (sw == (uint32_t)rw && sh == (uint32_t)rh);
    for(int32_t yy = y0; yy < y1; yy++) {
        uint32_t sy = ident ? (uint32_t)(yy - sl->y)
            : (uint32_t)(((uint64_t)(yy - sl->y) * sh) / (uint32_t)rh);
        if(sy >= sh) sy = sh - 1;
        const uint32_t* srow = (const uint32_t*)(src + (size_t)sy * sl->stride);
        uint32_t* drow = (uint32_t*)(dst + (size_t)yy * g->w * 4);
        if(ident) {
            memcpy(drow + x0, srow + (x0 - sl->x), (size_t)(x1 - x0) * 4);
        }
        else {
            for(int32_t xx = x0; xx < x1; xx++) {
                uint32_t sx = (uint32_t)(((uint64_t)(xx - sl->x) * sw) / (uint32_t)rw);
                if(sx >= sw) sx = sw - 1;
                drow[xx] = srow[sx];
            }
        }
    }
}

static inline uint32_t blend_ch(uint32_t sc, uint32_t dc, uint32_t a, uint32_t inv) {
    uint32_t t = sc * a + dc * inv + 128u;
    return (t + (t >> 8)) >> 8;
}

/* src-over blend of the app surface onto the workspace (which already holds
 * the underlay). Fully transparent pixels keep the underlay, fully opaque ones
 * replace it; only the mixed case pays for per-channel math. The composite
 * destination is only ever opaque (underlay) or zero (cleared canvas), so the
 * NEON path handles da==0 / da==255 exactly and leaves the both-semi case to
 * the scalar tail. The u32 widening keeps blend_ch rounding exact. */
static void blend_argb(uint8_t* dst, int32_t dst_stride, const uint8_t* src,
        int32_t src_stride, int32_t w, int32_t h) {
    for(int32_t row = 0; row < h; row++) {
        const uint8_t* s = src + (size_t)row * src_stride;
        uint8_t* d = dst + (size_t)row * dst_stride;
        int32_t x = 0;
#ifdef __aarch64__
        for(; x + 16 <= w; x += 16) {
            uint8x16x4_t S = vld4q_u8(s + (size_t)x * 4);
            uint8x16_t a8 = S.val[3];
            if(vmaxvq_u8(a8) == 0)
                continue; /* fully transparent: keep the underlay */
            uint8x16x4_t D = vld4q_u8(d + (size_t)x * 4);
            if(vmaxvq_u8(D.val[3]) == 0 || vminvq_u8(a8) == 255) {
                vst4q_u8(d + (size_t)x * 4, S);
                continue;
            }
            /* Per-pixel selection inside a mixed block: a transparent dst
             * pixel takes the src verbatim (straight alpha, no premultiply),
             * an opaque src pixel copies exactly, only src-semi over dst-opaque
             * pays for the blend math. */
            uint8x16_t take_src = vorrq_u8(vceqzq_u8(D.val[3]),
                    vceqq_u8(a8, vdupq_n_u8(255)));
            uint8x16_t inv8 = vsubq_u8(vdupq_n_u8(255), a8);
            uint16x8_t a0 = vmovl_u8(vget_low_u8(a8));
            uint16x8_t a1 = vmovl_u8(vget_high_u8(a8));
            uint16x8_t i0 = vmovl_u8(vget_low_u8(inv8));
            uint16x8_t i1 = vmovl_u8(vget_high_u8(inv8));
            uint8x16x4_t O;
            for(int c = 0; c < 3; c++) {
                /* widening u16*u16 -> u32: (s-d)*a does not fit int16, so keep
                 * the exact blend_ch form t = s*a + d*inv + 128 in u32. */
                uint16x8_t s0 = vmovl_u8(vget_low_u8(S.val[c]));
                uint16x8_t s1 = vmovl_u8(vget_high_u8(S.val[c]));
                uint16x8_t d0 = vmovl_u8(vget_low_u8(D.val[c]));
                uint16x8_t d1 = vmovl_u8(vget_high_u8(D.val[c]));
                uint32x4_t t00 = vaddq_u32(vaddq_u32(
                        vmull_u16(vget_low_u16(s0), vget_low_u16(a0)),
                        vmull_u16(vget_low_u16(d0), vget_low_u16(i0))),
                        vdupq_n_u32(128));
                uint32x4_t t01 = vaddq_u32(vaddq_u32(
                        vmull_high_u16(s0, a0), vmull_high_u16(d0, i0)),
                        vdupq_n_u32(128));
                uint32x4_t t10 = vaddq_u32(vaddq_u32(
                        vmull_u16(vget_low_u16(s1), vget_low_u16(a1)),
                        vmull_u16(vget_low_u16(d1), vget_low_u16(i1))),
                        vdupq_n_u32(128));
                uint32x4_t t11 = vaddq_u32(vaddq_u32(
                        vmull_high_u16(s1, a1), vmull_high_u16(d1, i1)),
                        vdupq_n_u32(128));
                t00 = vshrq_n_u32(vaddq_u32(t00, vshrq_n_u32(t00, 8)), 8);
                t01 = vshrq_n_u32(vaddq_u32(t01, vshrq_n_u32(t01, 8)), 8);
                t10 = vshrq_n_u32(vaddq_u32(t10, vshrq_n_u32(t10, 8)), 8);
                t11 = vshrq_n_u32(vaddq_u32(t11, vshrq_n_u32(t11, 8)), 8);
                uint16x8_t n0 = vcombine_u16(vqmovn_u32(t00), vqmovn_u32(t01));
                uint16x8_t n1 = vcombine_u16(vqmovn_u32(t10), vqmovn_u32(t11));
                O.val[c] = vbslq_u8(take_src, S.val[c],
                        vcombine_u8(vqmovn_u16(n0), vqmovn_u16(n1)));
            }
            /* alpha: src alpha over a transparent dst, opaque elsewhere */
            O.val[3] = vbslq_u8(vceqzq_u8(D.val[3]), a8, vdupq_n_u8(255));
            vst4q_u8(d + (size_t)x * 4, O);
        }
#endif
        const uint32_t* s32 = (const uint32_t*)s;
        uint32_t* d32 = (uint32_t*)d;
        for(; x < w; x++) {
            uint32_t sp = s32[x];
            uint32_t a = sp >> 24;
            if(a == 255) {
                d32[x] = sp;
            }
            else if(a != 0) {
                uint32_t dp = d32[x];
                uint32_t da = dp >> 24;
                uint32_t inv = 255 - a;
                if(da == 0) {
                    d32[x] = sp;
                }
                else if(da == 255) {
                    uint32_t r = blend_ch((sp >> 16) & 255, (dp >> 16) & 255, a, inv);
                    uint32_t g = blend_ch((sp >> 8) & 255, (dp >> 8) & 255, a, inv);
                    uint32_t b = blend_ch(sp & 255, dp & 255, a, inv);
                    d32[x] = 0xff000000u | (r << 16) | (g << 8) | b;
                }
                else {
                    /* both semi-transparent: exact straight-alpha src-over */
                    uint32_t oa = a + ((da * inv + 127u) / 255u);
                    if(oa == 0) { d32[x] = 0; continue; }
                    uint32_t sc[3] = { (sp >> 16) & 255, (sp >> 8) & 255, sp & 255 };
                    uint32_t dc[3] = { (dp >> 16) & 255, (dp >> 8) & 255, dp & 255 };
                    uint32_t out[3];
                    for(int k = 0; k < 3; k++) {
                        uint32_t premul = sc[k] * a + (dc[k] * da * inv + 127u) / 255u;
                        out[k] = (premul * 255u + oa / 2) / oa;
                        if(out[k] > 255) out[k] = 255;
                    }
                    d32[x] = (oa << 24) | (out[0] << 16) | (out[1] << 8) | out[2];
                }
            }
        }
    }
}

static void cb_repaint(xwin_t* xw, graph_t* g) {
    dx_win_t* w = (dx_win_t*)xw->data;
    if(w == NULL || g == NULL || g->buffer == NULL)
        return;
    bool has_sub = sub_sync(w);
    if(has_sub) {
        /* the blend keeps destination pixels where the app is transparent, so
           the canvas must start clean or stale underlay rects would ghost.
           A underlay covering the whole canvas overwrites every pixel anyway. */
        bool cover = false;
        for(int i = 0; i < DX_SUB_SLOTS; i++) {
            const dx_sub_slot_t* sl = &w->sub_reg->slot[i];
            if(sl->active && sl->z_order < 0 && (sl->flags & DESK_SUBSURF_FLAG_VISIBLE)
                    && sl->x <= 0 && sl->y <= 0
                    && (int32_t)(sl->x + sl->rw) >= g->w
                    && (int32_t)(sl->y + sl->rh) >= g->h)
                cover = true;
        }
        if(!cover)
            memset(g->buffer, 0, (size_t)g->w * g->h * 4);
        for(int i = 0; i < DX_SUB_SLOTS; i++) {
            const dx_sub_slot_t* sl = &w->sub_reg->slot[i];
            if(sl->active && sl->z_order < 0 && (sl->flags & DESK_SUBSURF_FLAG_VISIBLE))
                sub_blit(g, sl, w->sub_px[i]);
        }
    }
    desk_surface_t* s = w->surf != NULL ? &w->surf->raw : NULL;
    if(s != NULL && s->pixels != NULL) {
        int32_t cw = i32_min((int32_t)s->width, g->w);
        int32_t ch = i32_min((int32_t)s->height, g->h);
        uint8_t* src = (uint8_t*)s->pixels;
        uint8_t* dst = (uint8_t*)g->buffer;
        if(has_sub && (s->flags & DESK_SURFACE_FLAG_ALPHA))
            blend_argb(dst, g->w * 4, src, (int32_t)s->stride, cw, ch);
        else {
            for(int32_t row = 0; row < ch; row++)
                memcpy(dst + (size_t)row * g->w * 4, src + (size_t)row * s->stride, (size_t)cw * 4);
        }
    }
    if(has_sub) {
        for(int i = 0; i < DX_SUB_SLOTS; i++) {
            const dx_sub_slot_t* sl = &w->sub_reg->slot[i];
            if(sl->active && sl->z_order >= 0 && (sl->flags & DESK_SUBSURF_FLAG_VISIBLE))
                sub_blit(g, sl, w->sub_px[i]);
        }
    }

    if(w->damage_full || w->damage.w <= 0 || w->damage.h <= 0)
        xwin_set_damage(xw, NULL);
    else
        xwin_set_damage(xw, &w->damage);

    if(w->pending_frame >= 0) {
        desk_evt_frame_done_t fd = {0};
        fd.win_id = w->win_id;
        fd.frame_id = (uint32_t)w->pending_frame;
        fd.presentation_us = desk_time_us();
        ev_push((desk_conn_t*)xw->x->data, DESK_EVT_FRAME_DONE, &fd, sizeof(fd));
        w->pending_frame = -1;
    }
}

/* The app only repaints when its own content changes; a live 3D underlay has
 * to drive repaints itself. Called from the event pump so engine frames reach
 * the screen even while the JS side is idle. */
static void sub_poll_repaint(desk_conn_t* c) {
    (void)c;
    for(int i = 0; i < DX_MAX_WINS; i++) {
        dx_win_t* w = &_wins[i];
        if(w->xwin == NULL || !w->shown)
            continue;
        if(!sub_sync(w))
            continue;
        bool changed = false;
        for(int k = 0; k < DX_SUB_SLOTS; k++) {
            const dx_sub_slot_t* sl = &w->sub_reg->slot[k];
            if(!sl->active)
                continue;
            uint32_t seq = __atomic_load_n(&sl->frame_seq, __ATOMIC_ACQUIRE);
            if(seq != w->sub_seen[k]) {
                w->sub_seen[k] = seq;
                changed = true;
            }
        }
        if(changed) {
            w->damage_full = true;
            xwin_repaint(w->xwin);
        }
    }
}

static void cb_theme(xwin_t* xw) {
    desk_conn_t* c = (desk_conn_t*)xw->x->data;
    desk_evt_theme_changed_t t = {0};
    t.generation = c->theme_generation;
    t.color_scheme = c->color_scheme;
    t.accent_argb = c->accent_argb;
    ev_push(c, DESK_EVT_THEME_CHANGED, &t, sizeof(t));
}

static void cb_noop(xwin_t* xw) { (void)xw; }

static void cb_event(xwin_t* xw, xevent_t* xe) {
    desk_conn_t* c = (desk_conn_t*)xw->x->data;
    dx_win_t* w = (dx_win_t*)xw->data;
    if(c == NULL || w == NULL)
        return;
    if(xe->type == XEVT_MOUSE || xe->type == XEVT_MOUSE_TPAD)
        on_mouse(c, w, xe);
    else if(xe->type == XEVT_IM || xe->type == XEVT_IM_VKEYB)
        on_im(c, w, xe);
    else if(xe->type == XEVT_TOUCH_MT)
        on_touch_mt(c, w, xe);
}

static void win_bind_callbacks(xwin_t* xw, dx_win_t* w) {
    xw->data = w;
    xw->on_close = cb_close;
    xw->on_min = cb_noop;
    xw->on_resize = cb_resize;
    xw->on_move = cb_move; /* xwin_move_to calls this unconditionally */
    xw->on_focus = cb_focus;
    xw->on_unfocus = cb_unfocus;
    xw->on_show = cb_show;
    xw->on_hide = cb_hide;
    xw->on_update_theme = cb_theme;
    xw->on_repaint = cb_repaint;
    xw->on_reorg = cb_noop;
    xw->on_event = cb_event;
}

/* ---- connection ----------------------------------------------------------- */

static void fill_display(desk_display_t* d, uint32_t index) {
    memset(d, 0, sizeof(*d));
    d->index = index;
    d->rotation = DESK_ROTATE_0;
    d->format = DESK_FORMAT_XRGB8888;
    d->scale = 1000;
    d->dpi_x = 96;
    d->dpi_y = 96;
    d->flags = (index == 0) ? DESK_DISPLAY_FLAG_PRIMARY : 0;
    d->shape.type = DESK_SHAPE_RECT;
    xscreen_info_t scr;
    if(x_screen_info(&scr, (int32_t)index) == 0) {
        d->width = scr.size.w;
        d->height = scr.size.h;
        d->refresh_hz = scr.fps;
    }
    snprintf(d->name, sizeof(d->name), "xserverd:%u", (unsigned)index);
}

desk_conn_t* desk_connect(const char* dev_path) {
    return desk_connect_ex(dev_path, 0);
}

desk_conn_t* desk_connect_ex(const char* dev_path, uint32_t conn_flags) {
    (void)dev_path; /* the transport is /dev/x, not /dev/desk */
    if(dev_get_pid("/dev/x") <= 0)
        return NULL;
    desk_conn_t* c = (desk_conn_t*)calloc(1, sizeof(*c));
    if(c == NULL)
        return NULL;
    x_init(&c->x, c);
    c->hover_win = -1;
    /* no deskd privilege plane here: grant only what libx can honour */
    c->conn_flags = conn_flags & (DESK_CONN_FLAG_WANT_TOUCH |
            DESK_CONN_FLAG_IME | DESK_CONN_FLAG_GESTURE_HANDOFF);
    c->hello.server_version = DESK_VERSION;
    c->hello.server_caps = DESK_CAP_FRAME_DONE | DESK_CAP_POINTER_GRAB |
        DESK_CAP_TOUCH | DESK_CAP_SHARED_MEM_SURFACE;
    c->hello.conn_flags = c->conn_flags;
    int n = x_get_display_num();
    c->hello.display_count = n > 0 ? (uint32_t)n : 1;
    c->hello.max_windows = DX_MAX_WINS;
    c->hello.max_surfaces = DX_MAX_SURFS;
    c->hello.evt_slot_size = DESK_EVENT_MAX_SIZE;
    fill_display(&c->hello.primary, 0);
    c->theme_generation = 1;
    c->color_scheme = DESK_COLOR_SCHEME_LIGHT;
    c->accent_argb = 0xFF4A90D9;
    snprintf(c->theme_name, sizeof(c->theme_name), "default");
    return c;
}

void desk_disconnect(desk_conn_t* c) {
    if(c == NULL)
        return;
    for(int i = 0; i < DX_MAX_WINS; i++) {
        if(_wins[i].xwin != NULL)
            desk_win_destroy(c, _wins[i].win_id);
    }
    for(int i = 0; i < DX_MAX_SURFS; i++) {
        if(_surfs[i].in_use)
            desk_surface_destroy(c, &_surfs[i].raw);
    }
    free(c);
}

int32_t desk_last_status(desk_conn_t* c) {
    return c != NULL ? c->status : DESK_ERR_INVAL;
}

const desk_rep_hello_t* desk_hello_reply(desk_conn_t* c) {
    return c != NULL ? &c->hello : NULL;
}

int32_t desk_call(desk_conn_t* c, uint16_t type,
        const void* payload, uint32_t payload_len,
        void* reply, uint32_t reply_cap, uint32_t* reply_len) {
    (void)c; (void)type; (void)payload; (void)payload_len;
    (void)reply; (void)reply_cap;
    if(reply_len != NULL) *reply_len = 0;
    return DESK_ERR_NOTSUP;
}

/* ---- displays ------------------------------------------------------------- */

int32_t desk_get_display(desk_conn_t* c, uint32_t index, desk_display_t* out) {
    if(c == NULL || out == NULL)
        return DESK_ERR_INVAL;
    if(index >= c->hello.display_count)
        return DESK_ERR_NOSUCH;
    fill_display(out, index);
    if(out->width == 0 || out->height == 0)
        return DESK_ERR_STATE;
    return DESK_OK;
}

int32_t desk_set_display_config(desk_conn_t* c, uint32_t index,
        uint32_t change_mask, desk_rotation_t rotation, uint32_t scale) {
    (void)c; (void)index; (void)change_mask; (void)rotation; (void)scale;
    return DESK_ERR_NOTSUP;
}

int32_t desk_set_display_mode(desk_conn_t* c, uint32_t index,
        uint32_t width, uint32_t height) {
    (void)c; (void)index; (void)width; (void)height;
    return DESK_ERR_NOTSUP;
}

int32_t desk_set_display_power(desk_conn_t* c, uint32_t index, uint32_t power_state) {
    (void)c; (void)index; (void)power_state;
    return DESK_ERR_NOTSUP;
}

/* ---- surfaces ------------------------------------------------------------- */

static int32_t dx_alloc_shm(int32_t size) {
    uint32_t salt = proc_get_uuid(getpid()) ^ 0x53555246u; /* "SURF" */
    for(uint32_t i = 0; i < 16; i++) {
        uint32_t seq = _shm_seq++;
        key_t key = (key_t)((salt * 2654435761u) ^ (seq * 2246822519u));
        if(key == 0)
            key = (key_t)(seq | 1u);
        int32_t id = shmget(key, size, 0666 | IPC_CREAT | IPC_EXCL);
        if(id != -1)
            return id;
    }
    return -1;
}

int32_t desk_surface_create_ex(desk_conn_t* c, uint32_t w, uint32_t h,
        uint32_t format, uint32_t flags, desk_surface_t* out) {
    if(c == NULL || out == NULL)
        return DESK_ERR_INVAL;
    if(w < DESK_MIN_SURFACE_SIDE || h < DESK_MIN_SURFACE_SIDE ||
            w > DESK_MAX_SURFACE_SIDE || h > DESK_MAX_SURFACE_SIDE)
        return DESK_ERR_INVAL;
    if(format != DESK_FORMAT_ARGB8888)
        return DESK_ERR_NOTSUP;
    dx_surf_t* s = NULL;
    for(int i = 0; i < DX_MAX_SURFS; i++) {
        if(!_surfs[i].in_use) { s = &_surfs[i]; break; }
    }
    if(s == NULL)
        return DESK_ERR_LIMIT;
    uint32_t stride = w * 4;
    int32_t shm_id = dx_alloc_shm((int32_t)(stride * h));
    if(shm_id == -1)
        return DESK_ERR_NOMEM;
    void* px = shmat(shm_id, 0, 0);
    if(px == (void*)-1) {
        shmctl(shm_id, IPC_RMID, NULL);
        return DESK_ERR_NOMEM;
    }
    memset(px, 0, (size_t)stride * h);
    memset(s, 0, sizeof(*s));
    s->in_use = true;
    s->bound_win = -1;
    s->sub_parent = -1;
    s->sub_slot = -1;
    s->raw.id = (int32_t)(s - _surfs) + 1;
    s->raw.width = w;
    s->raw.height = h;
    s->raw.stride = stride;
    s->raw.format = format;
    /* single-buffered: the runtime handles bufs[1] == NULL natively */
    s->raw.flags = flags & (DESK_SURFACE_FLAG_OPAQUE | DESK_SURFACE_FLAG_ALPHA |
            DESK_SURFACE_FLAG_NO_SNAPSHOT);
    s->raw.shm_id = shm_id;
    s->raw.pixels = px;
    s->raw.back_shm_id = -1;
    s->raw.bufs[0] = px;
    s->raw.bufs[1] = NULL;
    s->raw.draw_idx = 0;
    s->raw.used = true;
    *out = s->raw;
    return DESK_OK;
}

int32_t desk_surface_create(desk_conn_t* c, uint32_t w, uint32_t h,
        uint32_t flags, desk_surface_t* out) {
    return desk_surface_create_ex(c, w, h, DESK_FORMAT_ARGB8888, flags, out);
}

int32_t desk_surface_commit(desk_conn_t* c, desk_surface_t* s,
        const desk_rect_t* damage, uint32_t damage_count) {
    if(c == NULL || s == NULL)
        return DESK_ERR_INVAL;
    dx_surf_t* ss = surf_get(s->id);
    if(ss == NULL)
        return DESK_ERR_NOSUCH;
    /* offscreen subsurface: no window exists; the parent composites the pixels
       from the registration shm, so publish the frame counter and ack now */
    if(ss->sub_parent >= 0) {
        s->frame_id++;
        ss->raw.frame_id = s->frame_id;
        if(_sub_reg != NULL && ss->sub_slot >= 0 && ss->sub_slot < DX_SUB_SLOTS) {
            dx_sub_slot_t* sl = &_sub_reg->slot[ss->sub_slot];
            __atomic_add_fetch(&sl->frame_seq, 1u, __ATOMIC_RELEASE);
        }
        desk_evt_frame_done_t fd = {0};
        fd.win_id = ss->sub_parent;
        fd.frame_id = s->frame_id;
        fd.presentation_us = desk_time_us();
        ev_push(c, DESK_EVT_FRAME_DONE, &fd, sizeof(fd));
        return DESK_OK;
    }
    dx_win_t* w = ss->bound_win >= 0 ? win_get(ss->bound_win) : NULL;
    /* an unbound/hidden surface must fail: the runtime would otherwise wait
       for a FRAME_DONE that can never come */
    if(w == NULL || w->xwin == NULL || !w->shown)
        return DESK_ERR_STATE;

    s->frame_id++;
    ss->raw.frame_id = s->frame_id;
    w->pending_frame = (int64_t)s->frame_id;
    w->damage_full = (damage_count == 0 || damage == NULL);
    memset(&w->damage, 0, sizeof(w->damage));
    for(uint32_t i = 0; i < damage_count && i < DESK_DAMAGE_MAX; i++) {
        const desk_rect_t* r = &damage[i];
        if(r->w <= 0 || r->h <= 0)
            continue;
        if(w->damage.w <= 0 || w->damage.h <= 0) {
            w->damage.x = r->x; w->damage.y = r->y;
            w->damage.w = r->w; w->damage.h = r->h;
        }
        else {
            int32_t x1 = r->x < w->damage.x ? r->x : w->damage.x;
            int32_t y1 = r->y < w->damage.y ? r->y : w->damage.y;
            int32_t x2 = (r->x + r->w) > (w->damage.x + w->damage.w)
                ? (r->x + r->w) : (w->damage.x + w->damage.w);
            int32_t y2 = (r->y + r->h) > (w->damage.y + w->damage.h)
                ? (r->y + r->h) : (w->damage.y + w->damage.h);
            w->damage.x = x1; w->damage.y = y1;
            w->damage.w = x2 - x1; w->damage.h = y2 - y1;
        }
    }
    /* on_repaint blits the surface into the workspace, stages the damage and
       queues the FRAME_DONE the runtime's render gate waits for */
    xwin_repaint(w->xwin);
    return DESK_OK;
}

int32_t desk_surface_destroy(desk_conn_t* c, desk_surface_t* s) {
    if(c == NULL || s == NULL)
        return DESK_ERR_INVAL;
    dx_surf_t* ss = surf_get(s->id);
    if(ss == NULL)
        return DESK_ERR_NOSUCH;
    if(ss->bound_win >= 0) {
        dx_win_t* w = win_get(ss->bound_win);
        if(w != NULL) {
            w->surf = NULL;
            w->conf.surface_id = -1;
        }
    }
    if(ss->sub_parent >= 0 && _sub_reg != NULL &&
            ss->sub_slot >= 0 && ss->sub_slot < DX_SUB_SLOTS) {
        _sub_reg->slot[ss->sub_slot].active = 0;
        _sub_reg->seq++;
    }
    if(ss->raw.pixels != NULL)
        shmdt(ss->raw.pixels);
    if(ss->raw.shm_id >= 0)
        shmctl(ss->raw.shm_id, IPC_RMID, NULL);
    memset(ss, 0, sizeof(*ss));
    ss->bound_win = -1;
    ss->sub_parent = -1;
    ss->sub_slot = -1;
    s->pixels = NULL;
    s->bufs[0] = NULL;
    s->bufs[1] = NULL;
    s->used = false;
    return DESK_OK;
}

/* ---- subsurfaces ---------------------------------------------------------- */

static dx_sub_reg_t* sub_reg_create(int32_t parent_win_id) {
    if(_sub_reg != NULL && _sub_reg_parent == parent_win_id)
        return _sub_reg;
    key_t key = sub_reg_key(parent_win_id);
    int32_t id = shmget(key, (int32_t)sizeof(dx_sub_reg_t), 0666 | IPC_CREAT | IPC_EXCL);
    bool created = id != -1;
    if(id == -1)
        id = shmget(key, (int32_t)sizeof(dx_sub_reg_t), 0666);
    if(id == -1)
        return NULL;
    dx_sub_reg_t* r = (dx_sub_reg_t*)shmat(id, 0, 0);
    if(r == (void*)-1) {
        if(created)
            shmctl(id, IPC_RMID, NULL);
        return NULL;
    }
    if(created) {
        memset(r, 0, sizeof(*r));
        r->magic = DX_SUB_MAGIC;
    }
    else {
        /* another process created it microseconds ago; wait for the magic */
        for(int i = 0; i < 100 && r->magic != DX_SUB_MAGIC; i++)
            usleep(1000);
        if(r->magic != DX_SUB_MAGIC) {
            shmdt(r);
            return NULL;
        }
    }
    if(_sub_reg != NULL)
        shmdt(_sub_reg);
    _sub_reg = r;
    _sub_reg_parent = parent_win_id;
    return r;
}

static dx_sub_slot_t* sub_slot_get(int32_t subsurf_id) {
    if(_sub_reg == NULL || subsurf_id < 1 || subsurf_id > DX_SUB_SLOTS)
        return NULL;
    dx_sub_slot_t* sl = &_sub_reg->slot[subsurf_id - 1];
    return sl->active ? sl : NULL;
}

static void sub_surface_mark(dx_surf_t* ss, int32_t parent, int32_t slot) {
    ss->sub_parent = parent;
    ss->sub_slot = slot;
}

int32_t desk_subsurface_create(desk_conn_t* c, int32_t parent_win_id,
        const desk_surface_t* s, int32_t x, int32_t y,
        uint32_t width, uint32_t height, int32_t z_order, uint32_t flags,
        int32_t* out_subsurf_id) {
    if(out_subsurf_id != NULL)
        *out_subsurf_id = -1;
    if(c == NULL || s == NULL || parent_win_id <= 0)
        return DESK_ERR_INVAL;
    dx_surf_t* ss = surf_get(s->id);
    if(ss == NULL)
        return DESK_ERR_NOSUCH;
    dx_sub_reg_t* r = sub_reg_create(parent_win_id);
    if(r == NULL)
        return DESK_ERR_NOMEM;
    int idx = -1;
    for(int i = 0; i < DX_SUB_SLOTS; i++) {
        if(!r->slot[i].active) { idx = i; break; }
    }
    if(idx < 0)
        return DESK_ERR_LIMIT;
    dx_sub_slot_t* sl = &r->slot[idx];
    memset(sl, 0, sizeof(*sl));
    sl->shm_id = ss->raw.shm_id;
    sl->width = ss->raw.width;
    sl->height = ss->raw.height;
    sl->stride = ss->raw.stride;
    sl->x = x; sl->y = y;
    sl->rw = width; sl->rh = height;
    sl->flags = flags;
    sl->z_order = z_order;
    sl->owner_pid = (uint32_t)getpid();
    sl->active = 1;
    sub_surface_mark(ss, parent_win_id, idx);
    r->seq++;
    if(out_subsurf_id != NULL)
        *out_subsurf_id = idx + 1;
    return DESK_OK;
}

int32_t desk_subsurface_destroy(desk_conn_t* c, int32_t subsurf_id) {
    (void)c;
    dx_sub_slot_t* sl = sub_slot_get(subsurf_id);
    if(sl == NULL)
        return DESK_ERR_NOSUCH;
    for(int i = 0; i < DX_MAX_SURFS; i++) {
        if(_surfs[i].in_use && _surfs[i].sub_parent == _sub_reg_parent &&
                _surfs[i].sub_slot == subsurf_id - 1)
            sub_surface_mark(&_surfs[i], -1, -1);
    }
    sl->active = 0;
    _sub_reg->seq++;
    return DESK_OK;
}

int32_t desk_subsurface_set_rect(desk_conn_t* c, int32_t subsurf_id,
        int32_t x, int32_t y, uint32_t width, uint32_t height, uint32_t flags) {
    (void)c;
    dx_sub_slot_t* sl = sub_slot_get(subsurf_id);
    if(sl == NULL)
        return DESK_ERR_NOSUCH;
    sl->x = x; sl->y = y;
    sl->rw = width; sl->rh = height;
    sl->flags = flags;
    _sub_reg->seq++;
    return DESK_OK;
}

int32_t desk_subsurface_set_surface(desk_conn_t* c, int32_t subsurf_id, int32_t surface_id) {
    (void)c;
    dx_sub_slot_t* sl = sub_slot_get(subsurf_id);
    if(sl == NULL)
        return DESK_ERR_NOSUCH;
    dx_surf_t* ss = surf_get(surface_id);
    if(ss == NULL)
        return DESK_ERR_NOSUCH;
    for(int i = 0; i < DX_MAX_SURFS; i++) {
        if(_surfs[i].in_use && _surfs[i].sub_parent == _sub_reg_parent &&
                _surfs[i].sub_slot == subsurf_id - 1)
            sub_surface_mark(&_surfs[i], -1, -1);
    }
    sl->shm_id = ss->raw.shm_id;
    sl->width = ss->raw.width;
    sl->height = ss->raw.height;
    sl->stride = ss->raw.stride;
    sub_surface_mark(ss, _sub_reg_parent, subsurf_id - 1);
    _sub_reg->seq++;
    return DESK_OK;
}

int32_t desk_query_gpu(desk_conn_t* c, desk_rep_query_gpu_t* out) {
    (void)c;
    if(out != NULL) memset(out, 0, sizeof(*out));
    return DESK_ERR_NOTSUP;
}

/* ---- windows -------------------------------------------------------------- */

static uint32_t style_for(uint32_t type, uint32_t flags) {
    uint32_t s = 0;
    if(!(flags & DESK_WIN_FLAG_DECORATED))
        s |= XWIN_STYLE_NO_FRAME | XWIN_STYLE_NO_TITLE;
    if(!(flags & DESK_WIN_FLAG_RESIZABLE))
        s |= XWIN_STYLE_NO_RESIZE;
    if(flags & DESK_WIN_FLAG_NO_FOCUS)
        s |= XWIN_STYLE_NO_FOCUS;
    if(flags & DESK_WIN_FLAG_NO_INPUT)
        s |= XWIN_STYLE_LAZY;
    switch(type) {
    case DESK_WIN_TYPE_POPUP:
    case DESK_WIN_TYPE_TOOLTIP:
    case DESK_WIN_TYPE_NOTIFICATION:
        s |= XWIN_STYLE_NO_FRAME | XWIN_STYLE_NO_TITLE | XWIN_STYLE_SYSTOP;
        break;
    case DESK_WIN_TYPE_PANEL:
        s |= XWIN_STYLE_SYSTOP | XWIN_STYLE_NO_FOCUS;
        break;
    case DESK_WIN_TYPE_DESKTOP:
        s |= XWIN_STYLE_SYSBOTTOM | XWIN_STYLE_NO_FRAME |
             XWIN_STYLE_NO_TITLE | XWIN_STYLE_NO_FOCUS;
        break;
    case DESK_WIN_TYPE_WIDGET:
        s |= XWIN_STYLE_NO_FRAME | XWIN_STYLE_NO_TITLE;
        break;
    default:
        break;
    }
    if(flags & DESK_WIN_FLAG_ALWAYS_ON_TOP)
        s |= XWIN_STYLE_SYSTOP;
    return s;
}

static void win_info_fill(dx_win_t* w, desk_win_info_t* info) {
    memset(info, 0, sizeof(*info));
    info->win_id = w->win_id;
    info->type = w->type;
    info->state = w->conf.state;
    info->flags = w->conf.flags;
    info->epoch = w->conf.epoch;
    info->x = w->conf.x;
    info->y = w->conf.y;
    info->w = w->conf.width;
    info->h = w->conf.height;
    info->focused = (w->xwin->xinfo != NULL && w->xwin->xinfo->focused) ? 1 : 0;
    info->title_len = (uint32_t)strlen(w->title);
    info->app_id_len = (uint32_t)strlen(w->app_id);
    info->mapped = w->shown ? 1 : 0;
}

static void win_info_push(desk_conn_t* c, dx_win_t* w, uint32_t kind) {
    if(!c->win_subscribed)
        return;
    desk_evt_win_info_t ev = {0};
    ev.kind = kind;
    if(kind == DESK_WIN_INFO_REMOVED)
        ev.info.win_id = w->win_id;
    else
        win_info_fill(w, &ev.info);
    ev_push(c, DESK_EVT_WIN_INFO, &ev, sizeof(ev));
}

int32_t desk_win_create(desk_conn_t* c, const desk_surface_t* s,
        uint32_t type, uint32_t flags, int32_t x, int32_t y,
        const char* title, const char* app_id,
        desk_win_configure_t* out_conf) {
    if(c == NULL || s == NULL || out_conf == NULL)
        return DESK_ERR_INVAL;
    dx_surf_t* ss = surf_get(s->id);
    if(ss == NULL)
        return DESK_ERR_NOSUCH;
    if(ss->bound_win >= 0)
        return DESK_ERR_BUSY;
    dx_win_t* w = NULL;
    for(int i = 0; i < DX_MAX_WINS; i++) {
        if(_wins[i].xwin == NULL) { w = &_wins[i]; break; }
    }
    if(w == NULL)
        return DESK_ERR_LIMIT;

    grect_t ds;
    if(x_get_desktop_space(0, &ds) != 0)
        memset(&ds, 0, sizeof(ds));
    int32_t px = x >= 0 ? x : ds.x + (ds.w - (int32_t)s->width) / 2;
    int32_t py = y >= 0 ? y : ds.y + (ds.h - (int32_t)s->height) / 2;
    if(px < ds.x) px = ds.x;
    if(py < ds.y) py = ds.y;

    uint32_t style = style_for(type, flags);
    xwin_t* xw = xwin_open(&c->x, 0, px, py, (int)s->width, (int)s->height,
            title != NULL ? title : "", (int)style);
    if(xw == NULL)
        return DESK_ERR_NOMEM;

    memset(w, 0, sizeof(*w));
    w->xwin = xw;
    w->win_id = xw->xinfo_shm_id;
    w->type = type;
    w->surf = ss;
    w->pending_frame = -1;
    for(int i = 0; i < DX_SUB_SLOTS; i++)
        w->sub_px_id[i] = -1;
    w->lifecycle = DESK_LIFECYCLE_ACTIVE;
    snprintf(w->title, sizeof(w->title), "%s", title != NULL ? title : "");
    snprintf(w->app_id, sizeof(w->app_id), "%s", app_id != NULL ? app_id : "");
    win_bind_callbacks(xw, w);
    strncpy(xw->xinfo->name, w->app_id, X_APP_NAME_MAX - 1);
    if(ss->raw.flags & DESK_SURFACE_FLAG_ALPHA)
        xwin_set_alpha(xw, true);
    if(flags & DESK_WIN_FLAG_HIDE_CURSOR)
        xwin_hide_cursor(xw, true);
    ss->bound_win = w->win_id;

    memset(&w->conf, 0, sizeof(w->conf));
    w->conf.win_id = w->win_id;
    w->conf.surface_id = ss->raw.id;
    w->conf.x = xw->xinfo->wsr.x;
    w->conf.y = xw->xinfo->wsr.y;
    w->conf.width = xw->xinfo->wsr.w;
    w->conf.height = xw->xinfo->wsr.h;
    w->conf.state = desk_state_of(xw->xinfo->state);
    w->conf.flags = flags & DESK_WIN_FLAG_CLIENT_MASK;
    w->conf.display_index = 0;
    w->conf.epoch = 1;
    *out_conf = w->conf;
    win_info_push(c, w, DESK_WIN_INFO_ADDED);
    return DESK_OK;
}

int32_t desk_win_destroy(desk_conn_t* c, int32_t win_id) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    xwin_t* xw = w->xwin;
    if(w->grabbed)
        xwin_grab_mouse(xw, false);
    if(c->hover_win == win_id)
        c->hover_win = -1;
    if(w->surf != NULL) {
        w->surf->bound_win = -1;
        w->surf = NULL;
    }
    for(int i = 0; i < DX_SUB_SLOTS; i++) {
        if(w->sub_px[i] != NULL) {
            shmdt(w->sub_px[i]);
            w->sub_px[i] = NULL;
            w->sub_px_id[i] = -1;
        }
    }
    if(w->sub_reg != NULL) {
        shmdt(w->sub_reg);
        w->sub_reg = NULL;
    }
    win_info_push(c, w, DESK_WIN_INFO_REMOVED);
    xw->on_close = NULL; /* real teardown now, not a close request */
    xw->data = NULL;
    xwin_close(xw);
    xwin_destroy(xw);
    memset(w, 0, sizeof(*w));
    return DESK_OK;
}

int32_t desk_win_show(desk_conn_t* c, int32_t win_id, bool show) {
    return desk_win_show_ex(c, win_id, show ? DESK_WIN_SHOW_NORMAL : DESK_WIN_SHOW_HIDE);
}

int32_t desk_win_show_ex(desk_conn_t* c, int32_t win_id, uint32_t mode) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    xwin_set_visible(w->xwin, mode != DESK_WIN_SHOW_HIDE);
    return DESK_OK;
}

int32_t desk_win_set_title(desk_conn_t* c, int32_t win_id, const char* title) {
    if(c == NULL || title == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    snprintf(w->title, sizeof(w->title), "%s", title);
    strncpy(w->xwin->xinfo->title, title, XWIN_TITLE_MAX - 1);
    /* no public title-refresh API: a no-op move issues UPDATE_INFO REFRESH */
    xwin_move_to(w->xwin, w->xwin->xinfo->wsr.x, w->xwin->xinfo->wsr.y);
    return DESK_OK;
}

int32_t desk_win_set_flags(desk_conn_t* c, int32_t win_id, uint32_t flags) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    w->conf.flags = flags & DESK_WIN_FLAG_CLIENT_MASK;
    uint32_t style = style_for(w->type, flags);
    if(w->xwin->xinfo->style != style) {
        /* live style switch: write xinfo->style then force a geometry
           refresh so xserverd/xwm re-read it (no public style API) */
        w->xwin->xinfo->style = style;
        xwin_resize_to(w->xwin, w->xwin->xinfo->wsr.w, w->xwin->xinfo->wsr.h);
    }
    if(flags & DESK_WIN_FLAG_ALWAYS_ON_TOP)
        xwin_top(w->xwin);
    w->conf.epoch++;
    desk_evt_win_configure_t ev = {0};
    ev.conf = w->conf;
    ev_push(c, DESK_EVT_WIN_CONFIGURE, &ev, sizeof(ev));
    return DESK_OK;
}

int32_t desk_win_set_state(desk_conn_t* c, int32_t win_id, uint32_t state) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    xwin_t* xw = w->xwin;
    switch(state) {
    case DESK_WIN_STATE_MAXIMIZED:
        if(xw->xinfo->state != XWIN_STATE_MAX)
            xwin_max(xw);
        break;
    case DESK_WIN_STATE_FULLSCREEN:
        xwin_fullscreen(xw);
        break;
    case DESK_WIN_STATE_MINIMIZED:
        xwin_set_visible(xw, false);
        w->conf.state = DESK_WIN_STATE_MINIMIZED;
        break;
    case DESK_WIN_STATE_NORMAL:
    default:
        if(xw->xinfo->state == XWIN_STATE_MAX) {
            /* reuse libx's MAX toggle: it restores xinfo_prev geometry */
            xevent_t e;
            memset(&e, 0, sizeof(e));
            e.type = XEVT_WIN;
            e.win = (ewokos_addr_t)w->win_id;
            e.value.window.event = XEVT_WIN_MAX;
            x_push_event(&c->x, &e);
        }
        if(!xw->xinfo->visible)
            xwin_set_visible(xw, true);
        break;
    }
    return DESK_OK;
}

int32_t desk_win_set_surface(desk_conn_t* c, int32_t win_id, int32_t surface_id) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    if(w->surf != NULL) {
        w->surf->bound_win = -1;
        w->surf = NULL;
    }
    if(surface_id <= 0) { /* reclaim: window keeps living without pixels */
        w->conf.surface_id = -1;
        return DESK_OK;
    }
    dx_surf_t* ss = surf_get(surface_id);
    if(ss == NULL)
        return DESK_ERR_NOSUCH;
    if(ss->bound_win >= 0 && ss->bound_win != win_id)
        return DESK_ERR_BUSY;
    ss->bound_win = win_id;
    w->surf = ss;
    w->conf.surface_id = ss->raw.id;
    if((int32_t)ss->raw.width != w->xwin->xinfo->wsr.w ||
            (int32_t)ss->raw.height != w->xwin->xinfo->wsr.h)
        xwin_resize_to(w->xwin, (int)ss->raw.width, (int)ss->raw.height);
    else
        xwin_repaint(w->xwin);
    return DESK_OK;
}

int32_t desk_win_raise(desk_conn_t* c, int32_t win_id) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    xwin_top(w->xwin);
    return DESK_OK;
}

int32_t desk_win_request_focus(desk_conn_t* c, int32_t win_id) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    vfs_fcntl(w->xwin->fd, XWIN_CNTL_TRY_FOCUS, NULL, NULL);
    return DESK_OK;
}

int32_t desk_win_set_cursor(desk_conn_t* c, int32_t win_id, uint32_t cursor_id) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    xwin_hide_cursor(w->xwin, cursor_id == DESK_CURSOR_HIDDEN);
    return DESK_OK;
}

int32_t desk_win_list(desk_conn_t* c, uint32_t start, uint32_t max_count,
        uint32_t filter, desk_win_info_t* out, uint32_t out_cap, uint32_t* total) {
    if(c == NULL || total == NULL)
        return DESK_ERR_INVAL;
    uint32_t n = 0, written = 0;
    for(int i = 0; i < DX_MAX_WINS; i++) {
        dx_win_t* w = &_wins[i];
        if(w->xwin == NULL)
            continue;
        if(!(filter & DESK_WIN_LIST_INCLUDE_ALL)) {
            if(w->type != DESK_WIN_TYPE_NORMAL && w->type != DESK_WIN_TYPE_DIALOG)
                continue;
            if(w->conf.flags & DESK_WIN_FLAG_SKIP_TASKBAR)
                continue;
        }
        if(n >= start && written < out_cap && written < max_count && out != NULL)
            win_info_fill(w, &out[written++]);
        n++;
    }
    *total = n;
    return DESK_OK;
}

int32_t desk_win_subscribe(desk_conn_t* c, bool enable, uint32_t filter) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    (void)filter;
    c->win_subscribed = enable;
    if(enable) {
        desk_evt_win_info_t ev = {0};
        ev.kind = DESK_WIN_INFO_SNAPSHOT;
        ev_push(c, DESK_EVT_WIN_INFO, &ev, sizeof(ev));
    }
    return DESK_OK;
}

int32_t desk_win_get_text(desk_conn_t* c, int32_t win_id, uint32_t field,
        char* out, uint32_t out_cap, uint32_t* out_len) {
    if(c == NULL || out == NULL || out_len == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    const char* src = field == 1 ? w->app_id : w->title;
    *out_len = (uint32_t)strlen(src);
    if(out_cap > 0) {
        strncpy(out, src, out_cap - 1);
        out[out_cap - 1] = '\0';
    }
    return DESK_OK;
}

int32_t desk_win_activate(desk_conn_t* c, int32_t win_id) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    xwin_set_visible(w->xwin, true);
    xwin_top(w->xwin);
    vfs_fcntl(w->xwin->fd, XWIN_CNTL_TRY_FOCUS, NULL, NULL);
    return DESK_OK;
}

int32_t desk_win_request_close(desk_conn_t* c, int32_t win_id) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    desk_evt_win_simple_t s = {0};
    s.win_id = win_id;
    s.value = DESK_WIN_CLOSE_WM;
    ev_push(c, DESK_EVT_WIN_CLOSE, &s, sizeof(s));
    return DESK_OK;
}

int32_t desk_win_set_geometry(desk_conn_t* c, int32_t win_id,
        int32_t x, int32_t y, int32_t w, int32_t h) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* win = win_get(win_id);
    if(win == NULL)
        return DESK_ERR_NOSUCH;
    xwin_t* xw = win->xwin;
    if(w > 0 && h > 0 && (w != xw->xinfo->wsr.w || h != xw->xinfo->wsr.h))
        xwin_resize_to(xw, w, h);
    if(x != xw->xinfo->wsr.x || y != xw->xinfo->wsr.y)
        xwin_move_to(xw, x, y);
    return DESK_OK;
}

int32_t desk_win_set_strut(desk_conn_t* c, int32_t win_id, uint32_t edge, int32_t size) {
    (void)c; (void)win_id; (void)edge; (void)size;
    return DESK_OK; /* xserverd owns the work area */
}

int32_t desk_win_set_parent(desk_conn_t* c, int32_t win_id,
        int32_t parent_win_id, uint32_t flags) {
    (void)c; (void)win_id; (void)parent_win_id; (void)flags;
    return DESK_OK;
}

int32_t desk_win_interactive_move(desk_conn_t* c, int32_t win_id) {
    (void)c; (void)win_id;
    return DESK_ERR_NOTSUP; /* xwm drives title-bar drags natively */
}

int32_t desk_win_interactive_resize(desk_conn_t* c, int32_t win_id, uint32_t edges) {
    (void)c; (void)win_id; (void)edges;
    return DESK_ERR_NOTSUP;
}

int32_t desk_win_ack_configure(desk_conn_t* c, int32_t win_id, uint32_t epoch) {
    (void)c; (void)win_id; (void)epoch;
    return DESK_OK;
}

int32_t desk_win_set_size_hints(desk_conn_t* c, int32_t win_id,
        int32_t min_w, int32_t min_h, int32_t max_w, int32_t max_h,
        int32_t step_w, int32_t step_h) {
    (void)c; (void)win_id; (void)min_w; (void)min_h;
    (void)max_w; (void)max_h; (void)step_w; (void)step_h;
    return DESK_OK;
}

int32_t desk_win_set_backdrop(desk_conn_t* c, int32_t win_id,
        uint32_t style, uint32_t radius, uint32_t tint_argb, uint32_t corner_radius) {
    (void)c; (void)win_id; (void)style; (void)radius; (void)tint_argb; (void)corner_radius;
    return DESK_OK;
}

int32_t desk_win_set_regions(desk_conn_t* c, int32_t win_id, uint32_t flags,
        const desk_rect_t* opaque, uint32_t opaque_count,
        const desk_rect_t* input, uint32_t input_count) {
    (void)c; (void)win_id; (void)flags;
    (void)opaque; (void)opaque_count; (void)input; (void)input_count;
    return DESK_OK;
}

int32_t desk_win_set_transform(desk_conn_t* c, int32_t win_id, uint32_t flags,
        int32_t tx, int32_t ty, int32_t scale_x, int32_t scale_y,
        uint32_t opacity, uint32_t duration_ms) {
    (void)c; (void)win_id; (void)flags; (void)tx; (void)ty;
    (void)scale_x; (void)scale_y; (void)opacity; (void)duration_ms;
    return DESK_OK;
}

int32_t desk_inject_input(desk_conn_t* c, uint32_t kind, uint32_t flags,
        int32_t a, int32_t b, int32_t c_arg, int32_t d_arg) {
    (void)c; (void)kind; (void)flags; (void)a; (void)b; (void)c_arg; (void)d_arg;
    return DESK_ERR_NOTSUP;
}

int32_t desk_capture_frame(desk_conn_t* c, int32_t target_win_id,
        uint32_t display_index, uint32_t flags, uint32_t max_w, uint32_t max_h,
        desk_rep_capture_frame_t* out) {
    (void)c; (void)target_win_id; (void)display_index; (void)flags;
    (void)max_w; (void)max_h;
    if(out != NULL) memset(out, 0, sizeof(*out));
    return DESK_ERR_NOTSUP;
}

void* desk_capture_map(desk_conn_t* c, const desk_rep_capture_frame_t* rep) {
    (void)c;
    if(rep == NULL || rep->shm_id < 0)
        return NULL;
    void* p = shmat(rep->shm_id, 0, 0);
    return p == (void*)-1 ? NULL : p;
}

void desk_capture_unmap(desk_conn_t* c, void* ptr, uint32_t size) {
    (void)c; (void)size;
    if(ptr != NULL)
        shmdt(ptr);
}

/* ---- theme / shell policy -------------------------------------------------- */

int32_t desk_set_theme(desk_conn_t* c, uint32_t flags, const char* theme_name,
        uint32_t color_scheme, uint32_t accent_argb) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    if((flags & DESK_THEME_FLAG_NAME) && theme_name != NULL)
        snprintf(c->theme_name, sizeof(c->theme_name), "%s", theme_name);
    if(flags & DESK_THEME_FLAG_COLOR_SCHEME)
        c->color_scheme = color_scheme;
    if(flags & DESK_THEME_FLAG_ACCENT)
        c->accent_argb = accent_argb;
    c->theme_generation++;
    desk_evt_theme_changed_t t = {0};
    t.generation = c->theme_generation;
    t.color_scheme = c->color_scheme;
    t.accent_argb = c->accent_argb;
    ev_push(c, DESK_EVT_THEME_CHANGED, &t, sizeof(t));
    return DESK_OK;
}

int32_t desk_get_theme(desk_conn_t* c, desk_rep_get_theme_t* out) {
    if(c == NULL || out == NULL)
        return DESK_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    out->generation = c->theme_generation;
    out->color_scheme = c->color_scheme;
    out->accent_argb = c->accent_argb;
    snprintf(out->theme_name, sizeof(out->theme_name), "%s", c->theme_name);
    return DESK_OK;
}

int32_t desk_set_insets(desk_conn_t* c, uint32_t display_index, uint32_t flags,
        int32_t safe_top, int32_t safe_bottom, int32_t safe_left, int32_t safe_right,
        int32_t keyboard_height, uint32_t keyboard_anim_ms) {
    (void)c; (void)display_index; (void)flags; (void)safe_top; (void)safe_bottom;
    (void)safe_left; (void)safe_right; (void)keyboard_height; (void)keyboard_anim_ms;
    return DESK_OK;
}

int32_t desk_set_wm_policy(desk_conn_t* c, uint32_t mode, uint32_t flags,
        const desk_rect_t* min_target) {
    (void)c; (void)mode; (void)flags; (void)min_target;
    return DESK_OK; /* xwm is the WM; nothing to negotiate */
}

int32_t desk_win_set_min_target(desk_conn_t* c, int32_t win_id, const desk_rect_t* rect) {
    (void)c; (void)win_id; (void)rect;
    return DESK_OK;
}

/* ---- seat / grabs ---------------------------------------------------------- */

int32_t desk_pointer_grab(desk_conn_t* c, int32_t win_id, bool enable) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    int rc = xwin_grab_mouse(w->xwin, enable);
    w->grabbed = enable && rc == 0;
    return rc == 0 ? DESK_OK : DESK_ERR_STATE;
}

int32_t desk_pointer_lock(desk_conn_t* c, int32_t win_id, bool enable) {
    (void)c; (void)win_id; (void)enable;
    return DESK_ERR_NOTSUP;
}

int32_t desk_pointer_warp(desk_conn_t* c, int32_t x, int32_t y) {
    (void)c; (void)x; (void)y;
    return DESK_ERR_NOTSUP;
}

int32_t desk_key_grab(desk_conn_t* c, uint32_t keycode, uint32_t modifiers,
        bool enable, uint32_t grab_id) {
    (void)c; (void)keycode; (void)modifiers; (void)enable; (void)grab_id;
    return DESK_ERR_NOTSUP;
}

int32_t desk_gesture_grab(desk_conn_t* c, uint32_t kind, uint32_t fingers,
        bool enable, uint32_t grab_id) {
    (void)c; (void)kind; (void)fingers; (void)enable; (void)grab_id;
    return DESK_ERR_NOTSUP;
}

int32_t desk_gesture_handoff(desk_conn_t* c, int32_t win_id, uint32_t kind,
        int32_t start_x, int32_t start_y) {
    (void)c; (void)win_id; (void)kind; (void)start_x; (void)start_y;
    return DESK_ERR_NOTSUP;
}

/* ---- clipboard / dnd / notify ---------------------------------------------- */

int32_t desk_clipboard_set(desk_conn_t* c, const char* mime,
        const void* data, uint32_t data_len) {
    if(c == NULL || mime == NULL || (data == NULL && data_len > 0))
        return DESK_ERR_INVAL;
    if(data_len > sizeof(c->clip_data))
        return DESK_ERR_TOOBIG;
    snprintf(c->clip_mime, sizeof(c->clip_mime), "%s", mime);
    if(data_len > 0)
        memcpy(c->clip_data, data, data_len);
    c->clip_len = data_len;
    return DESK_OK;
}

int32_t desk_clipboard_get(desk_conn_t* c, const char* mime,
        void* out_data, uint32_t cap, uint32_t* out_len) {
    if(c == NULL || out_len == NULL)
        return DESK_ERR_INVAL;
    if(c->clip_len == 0 || (mime != NULL && strcmp(mime, c->clip_mime) != 0))
        return DESK_ERR_NOSUCH;
    *out_len = c->clip_len;
    if(out_data != NULL && cap > 0) {
        uint32_t n = c->clip_len < cap ? c->clip_len : cap;
        memcpy(out_data, c->clip_data, n);
    }
    return DESK_OK;
}

int32_t desk_dnd_start(desk_conn_t* c, int32_t win_id, uint32_t actions,
        uint32_t flags, const void* data, uint32_t data_len) {
    (void)c; (void)win_id; (void)actions; (void)flags; (void)data; (void)data_len;
    return DESK_ERR_NOTSUP;
}

int32_t desk_notify(desk_conn_t* c, uint32_t flags,
        const char* title, const char* body, uint32_t* out_id) {
    (void)c; (void)flags; (void)title; (void)body;
    if(out_id != NULL) *out_id = 0;
    return DESK_ERR_NOTSUP;
}

/* ---- IME / virtual keyboard ------------------------------------------------ */

int32_t desk_text_input_state(desk_conn_t* c, int32_t win_id, bool active,
        uint32_t purpose, int32_t cx, int32_t cy, int32_t cw, int32_t ch) {
    if(c == NULL)
        return DESK_ERR_INVAL;
    (void)purpose; (void)cx; (void)cy; (void)cw; (void)ch;
    dx_win_t* w = win_get(win_id);
    if(w == NULL)
        return DESK_ERR_NOSUCH;
    xwin_call_xim(w->xwin, active); /* xserverd's soft keyboard */
    return DESK_OK;
}

int32_t desk_ime_commit(desk_conn_t* c, int32_t win_id, const char* text, uint32_t len) {
    if(c == NULL || text == NULL)
        return DESK_ERR_INVAL;
    if(len > DESK_MAX_TEXT_INPUT)
        len = DESK_MAX_TEXT_INPUT;
    desk_evt_text_input_t t = {0};
    t.win_id = win_id;
    t.len = len;
    memcpy(t.text, text, len);
    ev_push(c, DESK_EVT_TEXT_INPUT, &t, sizeof(t));
    return DESK_OK;
}

int32_t desk_ime_preedit(desk_conn_t* c, int32_t win_id,
        const char* text, uint32_t len, int32_t cursor_begin, int32_t cursor_end) {
    if(c == NULL || text == NULL)
        return DESK_ERR_INVAL;
    if(len > DESK_MAX_IME_PREEDIT)
        len = DESK_MAX_IME_PREEDIT;
    desk_evt_ime_preedit_t p = {0};
    p.win_id = win_id;
    p.len = len;
    p.cursor_begin = cursor_begin;
    p.cursor_end = cursor_end;
    memcpy(p.text, text, len);
    ev_push(c, DESK_EVT_IME_PREEDIT, &p, sizeof(p));
    return DESK_OK;
}

int32_t desk_ime_set_active(desk_conn_t* c, bool active, uint32_t flags) {
    (void)c; (void)active; (void)flags;
    return DESK_OK;
}

/* ---- events ---------------------------------------------------------------- */

/* One pump step: translate at most one xserverd event into the desk queue.
 * Returns true when an xserverd event was consumed. */
static bool pump_one(desk_conn_t* c) {
    xwin_retry_pending_presents();
    xevent_t xe;
    if(x_poll_event(&c->x, &xe) != 0)
        return false;
    xwin_dispatch_event(&c->x, &xe);
    return true;
}

bool desk_peek_event(desk_conn_t* c, desk_event_t* ev) {
    if(c == NULL || ev == NULL)
        return false;
    if(ev_pop(c, ev))
        return true;
    if(c->x.terminated)
        return false;
    while(pump_one(c)) {
        if(ev_pop(c, ev))
            return true;
    }
    sub_poll_repaint(c);
    return ev_pop(c, ev);
}

int desk_wait_event(desk_conn_t* c, desk_event_t* ev, int timeout_ms) {
    if(c == NULL || ev == NULL)
        return -1;
    uint64_t deadline = 0;
    if(timeout_ms > 0)
        deadline = (uint64_t)desk_time_us() + (uint64_t)timeout_ms * 1000ull;
    for(;;) {
        if(ev_pop(c, ev))
            return 1;
        if(c->x.terminated)
            return -1;
        if(pump_one(c))
            continue;
        sub_poll_repaint(c);
        if(timeout_ms == 0)
            return 0;
        uint32_t slice = 10000; /* park in small slices so local queues stay live */
        if(timeout_ms > 0) {
            uint64_t now = (uint64_t)desk_time_us();
            if(now >= deadline)
                return 0;
            uint64_t left = deadline - now;
            if(left < slice)
                slice = (uint32_t)left;
        }
        x_wait_event_timeout(&c->x, slice);
    }
}