/*
 * The display server for graphical programs of the compatibility layer. It
 * speaks the Wayland protocol (the parts desktop programs need: surfaces with
 * shared memory buffers, sub-surfaces and pop-ups, windows, pointer, keyboard,
 * output) over a socket at /run/user/<uid>/wayland-0 and shows every program
 * window as an ordinary ZenithOS window.
 *
 * One thread serves each connected program; each of its windows has a thread
 * that draws it and turns window events into protocol events. All state of a
 * program is guarded by its lock; only the program's thread writes to the
 * socket (the others queue and wake it), so a program that stops reading can
 * never stall the rest of the system.
 */
#include <kernel.h>
#include <sched.h>
#include <mm.h>
#include <umm.h>
#include <vfs.h>
#include <wm.h>
#include <sys.h>
#include <input.h>
#include <abierr.h>
#include "sv.h"

#define WL_MAX_OBJECTS 8192
#define WL_IN_BUF      (64 * 1024)
#define WL_MAX_FDS     32
#define WL_MAX_OUT     (1024 * 1024)
#define WL_MAX_SURFACE 4096             /* pixels, either way */
#define SERVER_ID      0xFF000000u

enum {
    T_NONE, T_DISPLAY, T_REGISTRY, T_CALLBACK, T_COMPOSITOR, T_SURFACE, T_REGION, T_SUBCOMPOSITOR, T_SUBSURFACE, T_SHM,
    T_POOL, T_BUFFER, T_SEAT, T_POINTER, T_KEYBOARD, T_TOUCH, T_OUTPUT, T_DDM, T_SOURCE, T_DEVICE, T_OFFER, T_WM_BASE,
    T_POSITIONER, T_XDG_SURFACE, T_TOPLEVEL, T_POPUP, T_DECO_MANAGER, T_DECO,
};

/* the globals a program can bind, in the order they are announced */
static const struct { const char *name; uint32_t version; uint8_t type; } globals[] = {
    { "wl_compositor", 5, T_COMPOSITOR },
    { "wl_subcompositor", 1, T_SUBCOMPOSITOR },
    { "wl_shm", 1, T_SHM },
    { "wl_seat", 5, T_SEAT },
    { "wl_output", 3, T_OUTPUT },
    { "wl_data_device_manager", 3, T_DDM },
    { "xdg_wm_base", 2, T_WM_BASE },
    { "zxdg_decoration_manager_v1", 1, T_DECO_MANAGER },
};

struct wl_client;
struct wsurf;

struct pool {
    struct shm *shm;
    struct sfile *file;
    uint64_t size;
    int refs;
};

struct buffer {
    struct pool *pool;
    uint32_t offset;
    int w, h, stride;
    uint32_t format;                    /* 0 ARGB8888, 1 XRGB8888 */
    uint32_t id;
};

struct positioner {
    int w, h;
    rect_t anchor_rect;
    uint32_t anchor, gravity;
    int ox, oy;
};

struct frame_cb { struct frame_cb *next; uint32_t id; };

enum { ROLE_NONE, ROLE_TOPLEVEL, ROLE_POPUP, ROLE_SUBSURFACE, ROLE_CURSOR };

struct wsurf {
    struct wl_client *c;
    uint32_t id;
    struct wsurf *next;               /* all surfaces of the client */
    /* pending state, applied on commit */
    bool attach_set;
    uint32_t attach_id;                 /* 0 = remove the buffer */
    int damage_x0, damage_y0, damage_x1, damage_y1;
    int pending_scale;
    struct frame_cb *pending_cbs;
    /* current state */
    uint32_t *px;                       /* copy of the last buffer, straight alpha */
    int w, h;
    bool has_alpha;
    int scale;
    struct frame_cb *cbs;               /* to be told when the picture has been shown */
    int role;
    /* xdg surface */
    uint32_t xdg_id;
    bool configured;                    /* the first configure was sent */
    rect_t geometry;                    /* the part that is the window (without shadows), w=0: all of it */
    /* toplevel */
    uint32_t toplevel_id;
    char title[128], app_id[64];
    int min_w, min_h;
    bool maximized, activated;
    uint32_t sent_serial, acked_serial; /* the last configure sent and answered */
    int seen_w, seen_h;                 /* the size the program last chose */
    int told_w, told_h;                 /* the size it was last told there is room for */
    uint32_t deco_id;
    bool server_decor;
    struct wl_window *win;
    /* popup and sub-surface: placed relative to the parent */
    uint32_t popup_id, subsurface_id;
    struct wsurf *parent;
    int x, y;
};

struct wl_window {
    struct wl_client *c;
    struct wsurf *s;                  /* NULL once the program destroyed it */
    window_t *win;
    bool dirty, closing, retitle;
    int close_requests;
    /* pointer and keyboard state of this window */
    struct wsurf *pointer;            /* the surface the pointer is in */
    int px, py;
    int cw, ch;                       /* the room the window has, as last painted */
    bool keyboard;
    uint32_t mods;
};

struct chunk { uint8_t *b; size_t len, cap; };

struct wl_client {
    struct wl_client *next;
    mutex_t lock;
    struct sfile *sock;
    int pid;
    volatile bool dead;
    int nwindows;
    struct { uint8_t type; uint32_t version; void *data; } *obj;
    uint32_t nobj;
    struct wsurf *surfaces;
    uint8_t in[WL_IN_BUF];
    size_t inlen;
    struct sfile *fds[WL_MAX_FDS];
    int nfds;
    struct chunk out;
    struct sfile *out_fds[8];
    int nout_fds;
    uint32_t registry_id, output_id, seat_id;
    uint32_t pointer_id[4], keyboard_id[4];
    uint32_t next_server_id;
};

static uint32_t serial_counter = 1;
static volatile bool server_started;

static uint32_t next_serial(void) { return __atomic_add_fetch(&serial_counter, 1, __ATOMIC_ACQ_REL); }
static uint32_t now_ms(void) { return (uint32_t)uptime_ms(); }

/* ------------------------------------------------------------------------
 * writing messages
 * ---------------------------------------------------------------------- */

static void out_bytes(struct wl_client *c, const void *p, size_t n)
{
    if (c->dead) return;
    if (c->out.len + n > c->out.cap) {
        size_t cap = MAX(c->out.cap * 2, c->out.len + n + 4096);
        if (cap > WL_MAX_OUT) { c->dead = true; return; }        /* it stopped reading long ago */
        uint8_t *b = kmalloc(cap);
        if (!b) { c->dead = true; return; }
        memcpy(b, c->out.b, c->out.len);
        kfree(c->out.b);
        c->out.b = b;
        c->out.cap = cap;
    }
    memcpy(c->out.b + c->out.len, p, n);
    c->out.len += n;
}

/* an event: fmt says what the arguments are: u/i integer, f fixed, s string, a array (ptr, bytes), h descriptor */
static void event(struct wl_client *c, uint32_t object, int opcode, const char *fmt, ...)
{
    uint8_t msg[512];
    size_t n = 8;
    va_list ap;
    va_start(ap, fmt);
    for (const char *f = fmt; *f; f++) {
        uint32_t v = 0;
        switch (*f) {
        case 'u': case 'i': case 'f':
            v = va_arg(ap, uint32_t);
            if (n + 4 <= sizeof(msg)) { memcpy(msg + n, &v, 4); n += 4; }
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            uint32_t l = (uint32_t)strlen(s) + 1;
            if (n + 4 + ALIGN_UP(l, 4) <= sizeof(msg)) {
                memcpy(msg + n, &l, 4);
                memset(msg + n + 4, 0, ALIGN_UP(l, 4));
                memcpy(msg + n + 4, s, l);
                n += 4 + ALIGN_UP(l, 4);
            }
            break;
        }
        case 'a': {
            const void *p = va_arg(ap, const void *);
            uint32_t l = va_arg(ap, uint32_t);
            if (n + 4 + ALIGN_UP(l, 4) <= sizeof(msg)) {
                memcpy(msg + n, &l, 4);
                memset(msg + n + 4, 0, ALIGN_UP(l, 4));
                if (l) memcpy(msg + n + 4, p, l);
                n += 4 + ALIGN_UP(l, 4);
            }
            break;
        }
        case 'h': {
            struct sfile *h = va_arg(ap, struct sfile *);
            if (c->nout_fds < (int)ARRAY_SIZE(c->out_fds)) c->out_fds[c->nout_fds++] = sfile_get(h);
            break;
        }
        }
    }
    va_end(ap);
    uint32_t head[2] = { object, (uint32_t)(n << 16) | (uint32_t)opcode };
    memcpy(msg, head, 8);
    out_bytes(c, msg, n);
}

static void flush(struct wl_client *c)
{
    while (c->out.len && !c->dead) {
        long r = sk_kernel_send(c->sock, c->out.b, c->out.len, c->out_fds, c->nout_fds);
        if (r == -ERR_AGAIN) return;
        if (r < 0) { c->dead = true; return; }
        for (int i = 0; i < c->nout_fds; i++) sfile_put(c->out_fds[i]);      /* they travel with the first bytes */
        c->nout_fds = 0;
        memmove(c->out.b, c->out.b + r, c->out.len - (size_t)r);
        c->out.len -= (size_t)r;
    }
}

static void protocol_error(struct wl_client *c, uint32_t object, uint32_t code, const char *what)
{
    klog("wayland: program %d: %s", c->pid, what);
    event(c, 1, 0, "uus", object, code, what);
    flush(c);
    c->dead = true;
}

/* ------------------------------------------------------------------------
 * objects
 * ---------------------------------------------------------------------- */

static bool obj_add(struct wl_client *c, uint32_t id, uint8_t type, uint32_t version, void *data)
{
    if (!id || id >= WL_MAX_OBJECTS) { protocol_error(c, 1, 1, "object id out of range"); return false; }
    if (id >= c->nobj) {
        uint32_t n = MIN(MAX(c->nobj * 2, id + 64), (uint32_t)WL_MAX_OBJECTS);
        void *p = kzalloc((size_t)n * sizeof(*c->obj));
        if (!p) { c->dead = true; return false; }
        memcpy(p, c->obj, (size_t)c->nobj * sizeof(*c->obj));
        kfree(c->obj);
        c->obj = p;
        c->nobj = n;
    }
    if (c->obj[id].type) { protocol_error(c, 1, 1, "object id already in use"); return false; }
    c->obj[id].type = type;
    c->obj[id].version = version;
    c->obj[id].data = data;
    return true;
}

static void *obj_get(struct wl_client *c, uint32_t id, uint8_t type)
{
    return id && id < c->nobj && c->obj[id].type == type ? c->obj[id].data : NULL;
}

/* forget an object and tell the program the number is free again */
static void obj_del(struct wl_client *c, uint32_t id)
{
    if (!id || id >= c->nobj || !c->obj[id].type) return;
    c->obj[id].type = T_NONE;
    c->obj[id].data = NULL;
    event(c, 1, 1, "u", id);
}

/* ------------------------------------------------------------------------
 * pools and buffers
 * ---------------------------------------------------------------------- */

static void pool_put(struct pool *p)
{
    if (--p->refs) return;
    sfile_put(p->file);
    kfree(p);
}

/* the pixels of a surface become a copy of its new buffer (only the damaged rows are read again) */
static void take_buffer(struct wl_client *c, struct wsurf *s, struct buffer *b)
{
    int w = b->w, h = b->h;
    bool fresh = !s->px || s->w != w || s->h != h;
    if (fresh) {
        uint32_t *n = kmalloc((size_t)w * (size_t)h * 4);
        if (!n) return;
        kfree(s->px);
        s->px = n;
        s->w = w;
        s->h = h;
    }
    int y0 = fresh ? 0 : CLAMP(s->damage_y0, 0, h), y1 = fresh ? h : CLAMP(s->damage_y1, 0, h);
    s->has_alpha = b->format == 0;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = s->px + (size_t)y * w;
        long got = shm_read(b->pool->shm, (uint64_t)b->offset + (uint64_t)y * b->stride, row, (size_t)w * 4);
        if (got != (long)w * 4) memset(row + (got > 0 ? got / 4 : 0), 0, (size_t)(w - (got > 0 ? got / 4 : 0)) * 4);
        if (!s->has_alpha) {
            for (int x = 0; x < w; x++) row[x] |= 0xFF000000u;
        } else {
            /* the protocol's colours are premultiplied, the window system's are not */
            for (int x = 0; x < w; x++) {
                uint32_t p = row[x], a = p >> 24;
                if (a == 0 || a == 255) continue;
                uint32_t r = MIN(((p >> 16) & 255) * 255 / a, 255u), g = MIN(((p >> 8) & 255) * 255 / a, 255u),
                         bl = MIN((p & 255) * 255 / a, 255u);
                row[x] = (a << 24) | (r << 16) | (g << 8) | bl;
            }
        }
    }
    UNUSED(c);
}

/* ------------------------------------------------------------------------
 * window contents
 * ---------------------------------------------------------------------- */

static rect_t geometry_of(const struct wsurf *s)
{
    int sc = MAX(s->scale, 1);
    if (s->geometry.w > 0 && s->geometry.h > 0)
        return R(s->geometry.x * sc, s->geometry.y * sc, s->geometry.w * sc, s->geometry.h * sc);
    return R(0, 0, s->w, s->h);
}

/* the window a surface is drawn in: follow the parents up to a toplevel */
static struct wl_window *window_of(struct wsurf *s)
{
    for (int depth = 0; s && depth < 16; depth++, s = s->parent)
        if (s->role == ROLE_TOPLEVEL) return s->win;
    return NULL;
}

/* position of a surface in the coordinates of its window */
static void place_of(const struct wsurf *s, int *x, int *y)
{
    int ax = 0, ay = 0;
    for (int depth = 0; s && s->role != ROLE_TOPLEVEL && depth < 16; depth++, s = s->parent) {
        ax += s->x;
        ay += s->y;
        if (s->role == ROLE_POPUP && s->parent) {
            /* a pop-up is placed relative to the window part of its parent */
            rect_t g = geometry_of(s->parent), own = geometry_of(s);
            ax += g.x - own.x;
            ay += g.y - own.y;
        }
    }
    if (s) {
        rect_t g = geometry_of(s);
        ax -= g.x;
        ay -= g.y;
    }
    *x = ax;
    *y = ay;
}

static void blit_surface(surface_t *dst, const struct wsurf *s, int ox, int oy)
{
    if (!s->px) return;
    for (int y = MAX(0, -oy); y < s->h && oy + y < dst->h; y++) {
        const uint32_t *src = s->px + (size_t)y * s->w;
        uint32_t *d = dst->px + (size_t)(oy + y) * dst->stride;
        for (int x = MAX(0, -ox); x < s->w && ox + x < dst->w; x++) {
            uint32_t p = src[x], a = p >> 24;
            if (a == 255) { d[ox + x] = p; continue; }
            if (!a) continue;
            uint32_t q = d[ox + x], qa = q >> 24;
            uint32_t oa = a + qa * (255 - a) / 255;
            if (!oa) continue;
            uint32_t r = (((p >> 16) & 255) * a + ((q >> 16) & 255) * qa * (255 - a) / 255) / oa;
            uint32_t g = (((p >> 8) & 255) * a + ((q >> 8) & 255) * qa * (255 - a) / 255) / oa;
            uint32_t b = ((p & 255) * a + (q & 255) * qa * (255 - a) / 255) / oa;
            d[ox + x] = (oa << 24) | (MIN(r, 255u) << 16) | (MIN(g, 255u) << 8) | MIN(b, 255u);
        }
    }
}

/* the surfaces drawn on top of parent, in creation order (the list is newest first) */
static void draw_children(struct wl_client *c, surface_t *dst, const struct wsurf *parent, struct wsurf *from, int depth)
{
    if (!from || depth > 8) return;
    draw_children(c, dst, parent, from->next, depth);
    if (from->parent != parent || (from->role != ROLE_SUBSURFACE && from->role != ROLE_POPUP)) return;
    int x, y;
    place_of(from, &x, &y);
    blit_surface(dst, from, x, y);
    draw_children(c, dst, from, c->surfaces, depth + 1);
}

static void send_frame_callbacks(struct wl_client *c, struct wsurf *s)
{
    while (s->cbs) {
        struct frame_cb *f = s->cbs;
        s->cbs = f->next;
        event(c, f->id, 0, "u", now_ms());
        obj_del(c, f->id);
        kfree(f);
    }
}

static void send_configure(struct wl_client *c, struct wsurf *s, int w, int h);

static void paint_window(struct wl_client *c, struct wl_window *w)
{
    struct wsurf *s = w->s;
    rect_t g = geometry_of(s);
    /* a size the program chose itself (not one still answering an older question) resizes the window */
    if ((g.w != s->seen_w || g.h != s->seen_h) && s->acked_serial == s->sent_serial) {
        s->seen_w = g.w;
        s->seen_h = g.h;
        wm_request_resize(w->win, g.w, g.h);
    }
    surface_t *dst = wm_begin(w->win);
    w->cw = dst->w;
    w->ch = dst->h;
    /* it wants more than there is: say how much room it has */
    if (s->role == ROLE_TOPLEVEL && (g.w > dst->w || g.h > dst->h) && (s->told_w != dst->w || s->told_h != dst->h)) {
        s->told_w = dst->w;
        s->told_h = dst->h;
        send_configure(c, s, dst->w, dst->h);
    }
    color_t back = s->server_decor ? theme.bg : 0;
    for (int y = 0; y < dst->h; y++) memset32(dst->px + (size_t)y * dst->stride, back, (size_t)dst->w);
    blit_surface(dst, s, -g.x, -g.y);
    draw_children(c, dst, s, c->surfaces, 0);
    wm_present(w->win);
    w->dirty = false;
    for (struct wsurf *x = c->surfaces; x; x = x->next)
        if (window_of(x) == w) send_frame_callbacks(c, x);
}

static void window_damaged(struct wl_window *w)
{
    if (!w || w->dirty || !w->win) return;
    w->dirty = true;
    struct gui_event ev = { 0 };
    ev.type = EV_TIMER;
    wm_post_event(w->win, &ev);
}

/* ------------------------------------------------------------------------
 * configure: the size and state the server suggests
 * ---------------------------------------------------------------------- */

static void send_configure(struct wl_client *c, struct wsurf *s, int w, int h)
{
    if (s->role == ROLE_TOPLEVEL && s->toplevel_id) {
        uint32_t states[4];
        uint32_t n = 0;
        if (s->maximized) states[n++] = 1;
        if (s->activated) states[n++] = 4;
        int sc = MAX(s->scale, 1);
        event(c, s->toplevel_id, 0, "iia", w / sc, h / sc, states, n * 4);
    }
    if (s->deco_id) event(c, s->deco_id, 0, "u", s->server_decor ? 2 : 1);
    if (s->xdg_id) {
        s->sent_serial = next_serial();
        event(c, s->xdg_id, 0, "u", s->sent_serial);
    }
}

/* ------------------------------------------------------------------------
 * input
 * ---------------------------------------------------------------------- */

/* the topmost surface of a window at a point, with the point in that surface's coordinates */
static struct wsurf *surface_at(struct wl_client *c, struct wl_window *w, int x, int y, int *sx, int *sy)
{
    struct wsurf *hit = NULL;
    int best_depth = -1;
    for (struct wsurf *s = c->surfaces; s; s = s->next) {
        if (!s->px || window_of(s) != w) continue;
        int ox, oy, depth = 0;
        if (s->role == ROLE_TOPLEVEL) {
            rect_t g = geometry_of(s);
            ox = -g.x;
            oy = -g.y;
        } else {
            place_of(s, &ox, &oy);
            for (struct wsurf *p = s; p && p->role != ROLE_TOPLEVEL && depth < 16; p = p->parent) depth++;
            if (s->role == ROLE_POPUP) depth += 16;
        }
        if (x < ox || y < oy || x >= ox + s->w || y >= oy + s->h) continue;
        /* the list is newest first: among equals the newest wins */
        if (depth > best_depth) {
            best_depth = depth;
            hit = s;
            *sx = x - ox;
            *sy = y - oy;
        }
    }
    return hit;
}

static void pointer_frame(struct wl_client *c)
{
    for (int i = 0; i < 4; i++)
        if (c->pointer_id[i] && c->obj[c->pointer_id[i]].version >= 5) event(c, c->pointer_id[i], 5, "");
}

static void pointer_move(struct wl_client *c, struct wl_window *w, int x, int y)
{
    int sx = 0, sy = 0;
    struct wsurf *s = surface_at(c, w, x, y, &sx, &sy);
    w->px = x;
    w->py = y;
    int sc = s ? MAX(s->scale, 1) : 1;
    if (s != w->pointer) {
        uint32_t serial = next_serial();
        for (int i = 0; i < 4; i++) {
            if (!c->pointer_id[i]) continue;
            if (w->pointer) event(c, c->pointer_id[i], 1, "uu", serial, w->pointer->id);
            if (s) event(c, c->pointer_id[i], 0, "uuff", serial, s->id, (sx * 256) / sc, (sy * 256) / sc);
        }
        w->pointer = s;
    } else if (s) {
        for (int i = 0; i < 4; i++)
            if (c->pointer_id[i]) event(c, c->pointer_id[i], 2, "uff", now_ms(), (sx * 256) / sc, (sy * 256) / sc);
    }
    pointer_frame(c);
}

static void pointer_leave(struct wl_client *c, struct wl_window *w)
{
    if (!w->pointer) return;
    for (int i = 0; i < 4; i++)
        if (c->pointer_id[i]) event(c, c->pointer_id[i], 1, "uu", next_serial(), w->pointer->id);
    w->pointer = NULL;
    pointer_frame(c);
}

/* a click outside all pop-ups of a window closes them */
static void dismiss_popups(struct wl_client *c, struct wl_window *w, struct wsurf *clicked)
{
    for (struct wsurf *s = c->surfaces; s; s = s->next)
        if (s->role == ROLE_POPUP && s->popup_id && s != clicked && window_of(s) == w && (!clicked || clicked->role != ROLE_POPUP))
            event(c, s->popup_id, 1, "");
}

static void send_modifiers(struct wl_client *c, struct wl_window *w, int mods, bool force)
{
    uint32_t dep = 0, lock = 0;
    if (mods & MOD_SHIFT) dep |= 1;
    if (mods & MOD_CAPS) lock |= 2;
    if (mods & MOD_CTRL) dep |= 4;
    if (mods & MOD_ALT) dep |= 8;
    if (mods & MOD_SUPER) dep |= 64;
    if (mods & MOD_ALTGR) dep |= 128;
    uint32_t both = dep | (lock << 16);
    if (both == w->mods && !force) return;
    w->mods = both;
    for (int i = 0; i < 4; i++)
        if (c->keyboard_id[i]) event(c, c->keyboard_id[i], 4, "uuuuu", next_serial(), dep, 0, lock, 0);
}

static void keyboard_focus(struct wl_client *c, struct wl_window *w, bool on)
{
    if (w->keyboard == on || !w->s) return;
    w->keyboard = on;
    for (int i = 0; i < 4; i++) {
        if (!c->keyboard_id[i]) continue;
        if (on) event(c, c->keyboard_id[i], 1, "uua", next_serial(), w->s->id, NULL, 0);
        else event(c, c->keyboard_id[i], 2, "uu", next_serial(), w->s->id);
    }
    if (on) send_modifiers(c, w, 0, true);
}

static void window_event(struct wl_client *c, struct wl_window *w, const struct gui_event *ev)
{
    struct wsurf *s = w->s;
    switch (ev->type) {
    case EV_RESIZE: {
        w->cw = ev->x;
        w->ch = ev->y;
        send_configure(c, s, ev->x, ev->y);
        w->dirty = true;
        break;
    }
    case EV_CLOSE:
        if (++w->close_requests >= 3) { c->dead = true; break; }        /* it does not answer */
        if (s->toplevel_id) event(c, s->toplevel_id, 1, "");
        break;
    case EV_FOCUS: case EV_BLUR:
        s->activated = ev->type == EV_FOCUS;
        keyboard_focus(c, w, s->activated);
        { rect_t g = geometry_of(s); send_configure(c, s, w->cw ? w->cw : g.w, w->ch ? w->ch : g.h); }
        break;
    case EV_KEY_DOWN: case EV_KEY_UP:
        if (!w->keyboard) { s->activated = true; keyboard_focus(c, w, true); }
        send_modifiers(c, w, ev->mods, false);
        for (int i = 0; i < 4; i++)
            if (c->keyboard_id[i])
                event(c, c->keyboard_id[i], 3, "uuuu", next_serial(), now_ms(), (uint32_t)ev->key, ev->type == EV_KEY_DOWN ? 1 : 0);
        break;
    case EV_MOUSE_MOVE:
        pointer_move(c, w, ev->x, ev->y);
        break;
    case EV_MOUSE_LEAVE:
        pointer_leave(c, w);
        break;
    case EV_MOUSE_DOWN: case EV_MOUSE_UP: {
        if (!w->pointer) pointer_move(c, w, ev->x, ev->y);
        bool down = ev->type == EV_MOUSE_DOWN;
        if (down) dismiss_popups(c, w, w->pointer);
        uint32_t button = ev->button == BTN_RIGHT ? 0x111 : ev->button == BTN_MIDDLE ? 0x112 : 0x110;
        uint32_t serial = next_serial();
        for (int i = 0; i < 4; i++)
            if (c->pointer_id[i]) event(c, c->pointer_id[i], 3, "uuuu", serial, now_ms(), button, down ? 1 : 0);
        pointer_frame(c);
        break;
    }
    case EV_MOUSE_WHEEL:
        for (int i = 0; i < 4; i++) {
            uint32_t p = c->pointer_id[i];
            if (!p) continue;
            if (c->obj[p].version >= 5) {
                event(c, p, 6, "u", 0);                                     /* source: a wheel */
                event(c, p, 8, "ui", 0, ev->wheel);                          /* discrete steps */
            }
            event(c, p, 4, "uuf", now_ms(), 0, ev->wheel * 15 * 256);
        }
        pointer_frame(c);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------------
 * the window thread
 * ---------------------------------------------------------------------- */

static int window_main(void *arg)
{
    struct wl_window *w = arg;
    struct wl_client *c = w->c;
    mutex_lock(&c->lock);
    struct wsurf *s = w->s;
    if (s) {
        rect_t g = geometry_of(s);
        int flags = WF_RESIZABLE | (s->server_decor ? 0 : WF_NO_DECOR | WF_TRANSLUCENT);
        char title[128];
        strlcpy(title, s->title[0] ? s->title : s->app_id[0] ? s->app_id : "Program", sizeof(title));
        mutex_unlock(&c->lock);
        s->seen_w = g.w;
        s->seen_h = g.h;
        window_t *win = wm_create(title, g.w, g.h, flags);
        mutex_lock(&c->lock);
        w->win = win;
    }
    if (!w->win) {
        c->dead = true;
    } else {
        wm_set_icon(w->win, ICON_APP);
        if (w->s && w->s->maximized) wm_toggle_maximize(w->win);   /* asked for before there was a window */
        if (w->s) wm_set_min_size(w->win, MAX(w->s->min_w * MAX(w->s->scale, 1), 64), MAX(w->s->min_h * MAX(w->s->scale, 1), 48));
        w->dirty = true;
    }
    while (!c->dead && w->s) {
        if (w->retitle) {
            w->retitle = false;
            wm_set_title(w->win, w->s->title);
        }
        if (w->dirty) paint_window(c, w);
        flush(c);
        mutex_unlock(&c->lock);
        sv_poll_wake();                                     /* the program's thread sends what did not fit */
        struct gui_event ev;
        bool got = wm_wait_event(w->win, &ev, 100);
        mutex_lock(&c->lock);
        if (got && w->s && !c->dead) window_event(c, w, &ev);
    }
    window_t *win = w->win;
    if (w->s) w->s->win = NULL;
    w->win = NULL;
    mutex_unlock(&c->lock);
    if (win) wm_destroy(win);
    mutex_lock(&c->lock);
    c->nwindows--;
    mutex_unlock(&c->lock);
    kfree(w);
    return 0;
}

static void open_window(struct wl_client *c, struct wsurf *s)
{
    struct wl_window *w = kzalloc(sizeof(*w));
    if (!w) return;
    w->c = c;
    w->s = s;
    s->win = w;
    c->nwindows++;
    if (!thread_create_ex("wl-window", window_main, w, 0, -1, NULL, 64 * 1024)) {
        c->nwindows--;
        s->win = NULL;
        kfree(w);
    }
}

/* the surface does not show in a window any more */
static void close_window(struct wsurf *s)
{
    struct wl_window *w = s->win;
    if (!w) return;
    w->s = NULL;                                            /* its thread notices and closes the window */
    w->pointer = NULL;
    s->win = NULL;
    if (w->win) {
        struct gui_event ev = { 0 };
        ev.type = EV_TIMER;
        wm_post_event(w->win, &ev);
    }
}

/* ------------------------------------------------------------------------
 * surfaces
 * ---------------------------------------------------------------------- */

static void forget_surface(struct wl_client *c, struct wsurf *s)
{
    struct wl_window *in = window_of(s);
    if (in && in->pointer == s) in->pointer = NULL;
    close_window(s);
    for (struct wsurf *o = c->surfaces; o; o = o->next)
        if (o->parent == s) o->parent = NULL;
    for (struct wsurf **pp = &c->surfaces; *pp; pp = &(*pp)->next)
        if (*pp == s) { *pp = s->next; break; }
    struct frame_cb *lists[2] = { s->cbs, s->pending_cbs };
    for (int i = 0; i < 2; i++)
        while (lists[i]) { struct frame_cb *n = lists[i]->next; obj_del(c, lists[i]->id); kfree(lists[i]); lists[i] = n; }
    kfree(s->px);
    kfree(s);
    if (in && in->s != NULL) window_damaged(in);
}

static void commit(struct wl_client *c, struct wsurf *s)
{
    s->scale = s->pending_scale ? s->pending_scale : 1;
    if (s->pending_cbs) {
        struct frame_cb **tail = &s->cbs;
        while (*tail) tail = &(*tail)->next;
        *tail = s->pending_cbs;
        s->pending_cbs = NULL;
    }
    if (s->attach_set) {
        s->attach_set = false;
        struct buffer *b = obj_get(c, s->attach_id, T_BUFFER);
        if (b) {
            take_buffer(c, s, b);
            event(c, b->id, 0, "");                          /* copied: the program may draw into it again */
        } else if (!s->attach_id) {
            kfree(s->px);
            s->px = NULL;
            s->w = s->h = 0;
            if (s->role == ROLE_TOPLEVEL) { close_window(s); s->configured = false; }
        }
    }
    s->damage_x0 = s->damage_y0 = 0x7FFFFFF;
    s->damage_x1 = s->damage_y1 = 0;

    if (s->xdg_id && !s->configured && !s->px && (s->role == ROLE_TOPLEVEL || s->role == ROLE_POPUP)) {
        s->configured = true;
        if (s->role == ROLE_POPUP && s->popup_id) event(c, s->popup_id, 0, "iiii", s->x, s->y, s->geometry.w, s->geometry.h);
        send_configure(c, s, 0, 0);
    }
    if (s->role == ROLE_TOPLEVEL && s->px && !s->win) {
        open_window(c, s);
        if (c->output_id) event(c, s->id, 0, "u", c->output_id);                /* wl_surface.enter */
    }
    struct wl_window *w = window_of(s);
    if (w) window_damaged(w);
    else if (s->role != ROLE_TOPLEVEL) send_frame_callbacks(c, s);
}

static void damage(struct wsurf *s, int x, int y, int w, int h)
{
    int x1 = (int)MIN((int64_t)x + w, (int64_t)WL_MAX_SURFACE), y1 = (int)MIN((int64_t)y + h, (int64_t)WL_MAX_SURFACE);
    s->damage_x0 = MIN(s->damage_x0, MAX(x, 0));
    s->damage_y0 = MIN(s->damage_y0, MAX(y, 0));
    s->damage_x1 = MAX(s->damage_x1, x1);
    s->damage_y1 = MAX(s->damage_y1, y1);
}

/* where a pop-up goes, from the rules of its positioner */
static void place_popup(struct wsurf *s, const struct positioner *p, const struct wsurf *parent)
{
    int ax = p->anchor_rect.x, ay = p->anchor_rect.y, aw = p->anchor_rect.w, ah = p->anchor_rect.h;
    /* anchors and gravities: 1 top, 2 bottom, 3 left, 4 right, 5 top left, 6 bottom left, 7 top right, 8 bottom right */
    uint32_t a = p->anchor, g = p->gravity;
    int px = a == 3 || a == 5 || a == 6 ? ax : a == 4 || a == 7 || a == 8 ? ax + aw : ax + aw / 2;
    int py = a == 1 || a == 5 || a == 7 ? ay : a == 2 || a == 6 || a == 8 ? ay + ah : ay + ah / 2;
    int x = g == 3 || g == 5 || g == 6 ? px - p->w : g == 4 || g == 7 || g == 8 ? px : px - p->w / 2;
    int y = g == 1 || g == 5 || g == 7 ? py - p->h : g == 2 || g == 6 || g == 8 ? py : py - p->h / 2;
    x += p->ox;
    y += p->oy;
    if (parent && parent->role == ROLE_TOPLEVEL && parent->px) {
        /* it is drawn inside the window: slide it back in */
        rect_t pg = geometry_of(parent);
        int sc = MAX(parent->scale, 1);
        x = CLAMP(x, 0, MAX(0, pg.w / sc - p->w));
        y = CLAMP(y, 0, MAX(0, pg.h / sc - p->h));
    }
    s->x = x;
    s->y = y;
    s->geometry = R(0, 0, p->w, p->h);
}

/* ------------------------------------------------------------------------
 * requests
 * ---------------------------------------------------------------------- */

struct args {
    const uint8_t *p, *end;
    bool bad;
};

static uint32_t a_u(struct args *a)
{
    uint32_t v = 0;
    if (a->p + 4 > a->end) { a->bad = true; return 0; }
    memcpy(&v, a->p, 4);
    a->p += 4;
    return v;
}

static int a_i(struct args *a) { return (int)a_u(a); }

static const char *a_s(struct args *a)
{
    uint32_t l = a_u(a);
    if (!l) return "";
    if (l > (uint32_t)(a->end - a->p) || a->p[l - 1]) { a->bad = true; return ""; }
    const char *s = (const char *)a->p;
    a->p += MIN((size_t)ALIGN_UP(l, 4), (size_t)(a->end - a->p));
    return s;
}

static struct sfile *a_fd(struct wl_client *c)
{
    if (!c->nfds) return NULL;
    struct sfile *f = c->fds[0];
    memmove(c->fds, c->fds + 1, (size_t)(--c->nfds) * sizeof(c->fds[0]));
    return f;
}

static void send_output_info(struct wl_client *c, uint32_t id, uint32_t version)
{
    int w = wm_screen_w(), h = wm_screen_h();
    /* physical size for a 96 dpi screen */
    event(c, id, 0, "iiiiissi", 0, 0, w * 254 / 960, h * 254 / 960, 0, "ZenithOS", "Screen", 0);
    event(c, id, 1, "uiii", 3, w, h, 60000);
    if (version >= 2) { event(c, id, 3, "i", 1); event(c, id, 2, ""); }
}

static void send_keymap(struct wl_client *c, uint32_t keyboard, uint32_t version)
{
    size_t n = 0;
    char *text = wl_keymap_text(&n);
    struct sfile *f = text ? sv_memfd_new("xkb-keymap", 0) : NULL;
    if (f && shm_write(sv_memfd_shm(f), 0, text, n + 1) == (long)(n + 1)) {
        event(c, keyboard, 0, "uhu", 1, f, (uint32_t)(n + 1));              /* format: XKB text */
        if (version >= 4) event(c, keyboard, 5, "ii", 25, 500);
    }
    if (f) sfile_put(f);
    kfree(text);
}

static void bind_global(struct wl_client *c, uint32_t name, uint32_t version, uint32_t id)
{
    if (!name || name > ARRAY_SIZE(globals)) { protocol_error(c, c->registry_id, 0, "no such global"); return; }
    uint8_t type = globals[name - 1].type;
    version = MIN(version, globals[name - 1].version);
    if (!obj_add(c, id, type, version, NULL)) return;
    switch (type) {
    case T_SHM:
        event(c, id, 0, "u", 0);
        event(c, id, 0, "u", 1);
        break;
    case T_SEAT:
        c->seat_id = id;
        event(c, id, 0, "u", 3);                            /* pointer and keyboard */
        if (version >= 2) event(c, id, 1, "s", "seat0");
        break;
    case T_OUTPUT:
        c->output_id = id;
        send_output_info(c, id, version);
        break;
    }
}

static void surface_request(struct wl_client *c, uint32_t id, struct wsurf *s, int op, struct args *a)
{
    switch (op) {
    case 0: forget_surface(c, s); obj_del(c, id); break;
    case 1:                                                 /* attach */
        s->attach_id = a_u(a);
        s->attach_set = true;
        break;
    case 2: case 9: {                                       /* damage, damage_buffer */
        int x = a_i(a), y = a_i(a), w = a_i(a), h = a_i(a);
        int sc = op == 2 ? MAX(s->pending_scale, 1) : 1;
        damage(s, x * sc, y * sc, (int)MIN((int64_t)w * sc, (int64_t)WL_MAX_SURFACE), (int)MIN((int64_t)h * sc, (int64_t)WL_MAX_SURFACE));
        break;
    }
    case 3: {                                               /* frame */
        uint32_t cb = a_u(a);
        struct frame_cb *f = kzalloc(sizeof(*f));
        if (!f || !obj_add(c, cb, T_CALLBACK, 1, NULL)) { kfree(f); break; }
        f->id = cb;
        struct frame_cb **tail = &s->pending_cbs;
        while (*tail) tail = &(*tail)->next;
        *tail = f;
        break;
    }
    case 6: commit(c, s); break;
    case 8: { int v = a_i(a); s->pending_scale = CLAMP(v, 1, 4); break; }     /* CLAMP reads its argument twice */
    default: break;                                         /* regions, transforms */
    }
}

static void toplevel_request(struct wl_client *c, uint32_t id, struct wsurf *s, int op, struct args *a)
{
    struct wl_window *w = s->win;
    switch (op) {
    case 0:
        close_window(s);
        s->toplevel_id = 0;
        s->role = ROLE_NONE;
        s->configured = false;
        obj_del(c, id);
        break;
    case 2: strlcpy(s->title, a_s(a), sizeof(s->title)); if (w) w->retitle = true; window_damaged(w); break;
    case 3: strlcpy(s->app_id, a_s(a), sizeof(s->app_id)); break;
    case 5: if (w && w->win) wm_begin_move(w->win); break;                      /* move */
    case 6: {                                                                   /* resize */
        a_u(a);
        a_u(a);
        uint32_t edges = a_u(a);                            /* 1 top, 2 bottom, 4 left, 8 right */
        if (w && w->win) wm_begin_resize(w->win, ((edges & 8) ? 1 : 0) | ((edges & 2) ? 2 : 0));
        break;
    }
    case 7: { a_i(a); a_i(a); break; }
    case 8: s->min_w = a_i(a); s->min_h = a_i(a); break;
    case 9: case 10: {
        bool on = op == 9;
        if (s->maximized != on) {
            s->maximized = on;
            if (w && w->win) wm_toggle_maximize(w->win);
        } else {
            rect_t g = geometry_of(s);
            send_configure(c, s, w && w->cw ? w->cw : g.w, w && w->ch ? w->ch : g.h);
        }
        break;
    }
    case 13: if (w && w->win) wm_minimize(w->win); break;
    default: break;
    }
}

static void request(struct wl_client *c, uint32_t id, int op, struct args *a)
{
    if (id >= c->nobj || !c->obj[id].type) { protocol_error(c, 1, 0, "request for an unknown object"); return; }
    uint8_t type = c->obj[id].type;
    uint32_t version = c->obj[id].version;
    void *data = c->obj[id].data;
    switch (type) {
    case T_DISPLAY:
        if (op == 0) {                                      /* sync */
            uint32_t cb = a_u(a);
            if (!obj_add(c, cb, T_CALLBACK, 1, NULL)) break;
            event(c, cb, 0, "u", next_serial());
            obj_del(c, cb);
        } else if (op == 1) {
            uint32_t reg = a_u(a);
            if (!obj_add(c, reg, T_REGISTRY, 1, NULL)) break;
            c->registry_id = reg;
            for (unsigned i = 0; i < ARRAY_SIZE(globals); i++) event(c, reg, 0, "usu", i + 1, globals[i].name, globals[i].version);
        }
        break;
    case T_REGISTRY:
        if (op == 0) {
            uint32_t name = a_u(a);
            a_s(a);
            uint32_t v = a_u(a), nid = a_u(a);
            bind_global(c, name, v, nid);
        }
        break;
    case T_COMPOSITOR:
        if (op == 0) {
            uint32_t nid = a_u(a);
            struct wsurf *s = kzalloc(sizeof(*s));
            if (!s || !obj_add(c, nid, T_SURFACE, version, s)) { kfree(s); break; }
            s->c = c;
            s->id = nid;
            s->scale = 1;
            s->damage_x0 = s->damage_y0 = 0x7FFFFFF;
            s->next = c->surfaces;
            c->surfaces = s;
        } else if (op == 1) obj_add(c, a_u(a), T_REGION, 1, NULL);
        break;
    case T_SURFACE:
        surface_request(c, id, data, op, a);
        break;
    case T_REGION:
        if (op == 0) obj_del(c, id);
        break;
    case T_SUBCOMPOSITOR:
        if (op == 0) obj_del(c, id);
        else if (op == 1) {
            uint32_t nid = a_u(a);
            struct wsurf *s = obj_get(c, a_u(a), T_SURFACE), *parent = obj_get(c, a_u(a), T_SURFACE);
            if (!s || !parent || s == parent || s->role == ROLE_TOPLEVEL) { protocol_error(c, id, 0, "bad sub-surface"); break; }
            if (!obj_add(c, nid, T_SUBSURFACE, 1, s)) break;
            s->role = ROLE_SUBSURFACE;
            s->parent = parent;
            s->subsurface_id = nid;
            s->x = s->y = 0;
        }
        break;
    case T_SUBSURFACE: {
        struct wsurf *s = data;
        if (op == 0) {
            if (s) {
                struct wl_window *w = window_of(s);
                s->role = ROLE_NONE;
                s->parent = NULL;
                s->subsurface_id = 0;
                window_damaged(w);
            }
            obj_del(c, id);
        } else if (op == 1 && s) {
            s->x = a_i(a);
            s->y = a_i(a);
        }
        break;
    }
    case T_SHM:
        if (op == 0) {
            uint32_t nid = a_u(a);
            int size = a_i(a);
            struct sfile *f = a_fd(c);
            struct shm *shm = f ? sv_memfd_shm(f) : NULL;
            struct pool *p = shm ? kzalloc(sizeof(*p)) : NULL;
            if (!p || size <= 0 || !obj_add(c, nid, T_POOL, 1, p)) {
                if (f) sfile_put(f);
                kfree(p);
                if (!c->dead) protocol_error(c, id, 2, "the buffer memory cannot be used");
                break;
            }
            p->file = f;
            p->shm = shm;
            p->size = (uint64_t)size;
            p->refs = 1;
        }
        break;
    case T_POOL: {
        struct pool *p = data;
        if (op == 0) {                                      /* create_buffer */
            uint32_t nid = a_u(a);
            int offset = a_i(a), w = a_i(a), h = a_i(a), stride = a_i(a);
            uint32_t format = a_u(a);
            if (w <= 0 || h <= 0 || w > WL_MAX_SURFACE || h > WL_MAX_SURFACE || offset < 0 || stride < w * 4 || format > 1 ||
                (uint64_t)offset + (uint64_t)stride * (uint64_t)h > p->size) {
                protocol_error(c, id, 1, "bad buffer geometry");
                break;
            }
            struct buffer *b = kzalloc(sizeof(*b));
            if (!b || !obj_add(c, nid, T_BUFFER, 1, b)) { kfree(b); break; }
            b->pool = p;
            p->refs++;
            b->id = nid;
            b->offset = (uint32_t)offset;
            b->w = w;
            b->h = h;
            b->stride = stride;
            b->format = format;
        } else if (op == 1) {
            pool_put(p);
            obj_del(c, id);
        } else if (op == 2) {
            int size = a_i(a);
            if (size > 0 && (uint64_t)size > p->size) p->size = (uint64_t)size;
        }
        break;
    }
    case T_BUFFER:
        if (op == 0) {
            struct buffer *b = data;
            pool_put(b->pool);
            kfree(b);
            obj_del(c, id);
        }
        break;
    case T_SEAT:
        if (op == 0 || op == 1) {
            uint32_t nid = a_u(a);
            uint32_t *slot = op == 0 ? c->pointer_id : c->keyboard_id;
            if (!obj_add(c, nid, op == 0 ? T_POINTER : T_KEYBOARD, version, NULL)) break;
            for (int i = 0; i < 4; i++) if (!slot[i]) { slot[i] = nid; break; }
            if (op == 1) send_keymap(c, nid, version);
        } else if (op == 2) obj_add(c, a_u(a), T_TOUCH, version, NULL);
        else if (op == 3) obj_del(c, id);
        break;
    case T_POINTER:
        if (op == 0) {                                      /* set_cursor: the system draws the cursor itself */
            a_u(a);
            struct wsurf *s = obj_get(c, a_u(a), T_SURFACE);
            if (s && s->role == ROLE_NONE) s->role = ROLE_CURSOR;
        } else if (op == 1) {
            for (int i = 0; i < 4; i++) if (c->pointer_id[i] == id) c->pointer_id[i] = 0;
            obj_del(c, id);
        }
        break;
    case T_KEYBOARD:
        if (op == 0) {
            for (int i = 0; i < 4; i++) if (c->keyboard_id[i] == id) c->keyboard_id[i] = 0;
            obj_del(c, id);
        }
        break;
    case T_TOUCH: case T_OUTPUT:
        if (op == 0) obj_del(c, id);
        break;
    case T_DDM:
        if (op == 0) obj_add(c, a_u(a), T_SOURCE, version, NULL);
        else if (op == 1) obj_add(c, a_u(a), T_DEVICE, version, NULL);
        break;
    case T_SOURCE:
        if (op == 1) obj_del(c, id);
        break;
    case T_DEVICE:
        if (op == 2) obj_del(c, id);
        break;
    case T_WM_BASE:
        if (op == 0) obj_del(c, id);
        else if (op == 1) {
            uint32_t nid = a_u(a);
            struct positioner *p = kzalloc(sizeof(*p));
            if (!p || !obj_add(c, nid, T_POSITIONER, version, p)) kfree(p);
        } else if (op == 2) {
            uint32_t nid = a_u(a);
            struct wsurf *s = obj_get(c, a_u(a), T_SURFACE);
            if (!s || s->xdg_id) { protocol_error(c, id, 0, "bad xdg surface"); break; }
            if (obj_add(c, nid, T_XDG_SURFACE, version, s)) { s->xdg_id = nid; s->configured = false; }
        }
        break;
    case T_POSITIONER: {
        struct positioner *p = data;
        switch (op) {
        case 0: kfree(p); obj_del(c, id); break;
        case 1: { int w = a_i(a), h = a_i(a); p->w = CLAMP(w, 1, WL_MAX_SURFACE); p->h = CLAMP(h, 1, WL_MAX_SURFACE); break; }
        case 2: { int x = a_i(a), y = a_i(a), w = a_i(a), h = a_i(a); p->anchor_rect = R(x, y, w, h); break; }
        case 3: p->anchor = a_u(a); break;
        case 4: p->gravity = a_u(a); break;
        case 6: p->ox = a_i(a); p->oy = a_i(a); break;
        default: break;
        }
        break;
    }
    case T_XDG_SURFACE: {
        struct wsurf *s = data;
        if (op == 0) {
            if (s) s->xdg_id = 0;
            obj_del(c, id);
            break;
        }
        if (!s) break;
        if (op == 1) {
            uint32_t nid = a_u(a);
            if (s->role != ROLE_NONE || !obj_add(c, nid, T_TOPLEVEL, version, s)) break;
            s->role = ROLE_TOPLEVEL;
            s->toplevel_id = nid;
            s->parent = NULL;
        } else if (op == 2) {
            uint32_t nid = a_u(a);
            struct wsurf *parent = obj_get(c, a_u(a), T_XDG_SURFACE);
            struct positioner *p = obj_get(c, a_u(a), T_POSITIONER);
            if (!p || !obj_add(c, nid, T_POPUP, version, s)) break;
            s->role = ROLE_POPUP;
            s->popup_id = nid;
            s->parent = parent;
            place_popup(s, p, parent);
        } else if (op == 4) {
            s->acked_serial = a_u(a);
        } else if (op == 3) {
            int x = a_i(a), y = a_i(a), w = a_i(a), h = a_i(a);
            if (w > 0 && h > 0) s->geometry = R(x, y, MIN(w, WL_MAX_SURFACE), MIN(h, WL_MAX_SURFACE));
        }
        break;
    }
    case T_TOPLEVEL:
        if (data) toplevel_request(c, id, data, op, a);
        break;
    case T_POPUP: {
        struct wsurf *s = data;
        if (op == 0) {
            if (s) {
                struct wl_window *w = window_of(s);
                if (w && w->pointer == s) w->pointer = NULL;
                s->role = ROLE_NONE;
                s->parent = NULL;
                s->popup_id = 0;
                s->configured = false;
                window_damaged(w);
            }
            obj_del(c, id);
        } else if (op == 2 && s) {                          /* reposition */
            struct positioner *p = obj_get(c, a_u(a), T_POSITIONER);
            uint32_t token = a_u(a);
            if (!p) break;
            place_popup(s, p, s->parent);
            if (version >= 3) event(c, id, 2, "u", token);
            event(c, id, 0, "iiii", s->x, s->y, p->w, p->h);
            send_configure(c, s, 0, 0);
        }
        break;
    }
    case T_DECO_MANAGER:
        if (op == 0) obj_del(c, id);
        else if (op == 1) {
            uint32_t nid = a_u(a);
            struct wsurf *s = obj_get(c, a_u(a), T_TOPLEVEL);
            if (!obj_add(c, nid, T_DECO, 1, s)) break;
            if (s) { s->deco_id = nid; s->server_decor = true; }
        }
        break;
    case T_DECO: {
        struct wsurf *s = data;
        if (op == 0) {
            if (s) { s->deco_id = 0; s->server_decor = false; }
            obj_del(c, id);
        } else if (s) {
            s->server_decor = op == 1 ? a_u(a) != 1 : true;    /* the program may insist on drawing its own frame */
            event(c, id, 0, "u", s->server_decor ? 2 : 1);
        }
        break;
    }
    default:
        break;
    }
}

/* complete messages in the input buffer */
static void process(struct wl_client *c)
{
    size_t at = 0;
    while (!c->dead && c->inlen - at >= 8) {
        uint32_t id, word;
        memcpy(&id, c->in + at, 4);
        memcpy(&word, c->in + at + 4, 4);
        size_t len = word >> 16;
        if (len < 8 || (len & 3) || len > WL_IN_BUF) { protocol_error(c, 1, 1, "malformed message"); break; }
        if (c->inlen - at < len) break;
        struct args a = { c->in + at + 8, c->in + at + len, false };
        uint8_t type = id < c->nobj ? c->obj[id].type : T_NONE;
        request(c, id, (int)(word & 0xFFFF), &a);
        if (a.bad) {
            klog("wayland: object %u of kind %u, request %u, %lu bytes", id, type, word & 0xFFFF, (unsigned long)len);
            protocol_error(c, id, 1, "message too short");
        }
        at += len;
    }
    memmove(c->in, c->in + at, c->inlen - at);
    c->inlen -= at;
}

/* ------------------------------------------------------------------------
 * one program
 * ---------------------------------------------------------------------- */

static int client_main(void *arg)
{
    struct wl_client *c = arg;
    mutex_lock(&c->lock);
    obj_add(c, 1, T_DISPLAY, 1, NULL);
    while (!c->dead) {
        uint64_t gen = sv_poll_gen();
        flush(c);
        struct sfile *fds[8];
        int nfds = 0;
        long n = sk_kernel_recv(c->sock, c->in + c->inlen, WL_IN_BUF - c->inlen, fds, 8, &nfds);
        for (int i = 0; i < nfds; i++) {
            if (c->nfds < WL_MAX_FDS) c->fds[c->nfds++] = fds[i];
            else sfile_put(fds[i]);
        }
        if (n > 0) {
            c->inlen += (size_t)n;
            process(c);
            continue;
        }
        if (n != -ERR_AGAIN) break;                          /* it hung up */
        mutex_unlock(&c->lock);
        sv_poll_wait_gen(gen, 500);
        mutex_lock(&c->lock);
    }
    /* take everything down: first the windows (their threads finish on their own), then the objects */
    c->dead = true;
    for (struct wsurf *s = c->surfaces; s; s = s->next) close_window(s);
    while (c->nwindows) {
        mutex_unlock(&c->lock);
        sched_sleep(20);
        mutex_lock(&c->lock);
    }
    while (c->surfaces) forget_surface(c, c->surfaces);
    for (uint32_t i = 0; i < c->nobj; i++) {
        if (c->obj[i].type == T_BUFFER) { struct buffer *b = c->obj[i].data; pool_put(b->pool); kfree(b); }
        if (c->obj[i].type == T_POSITIONER) kfree(c->obj[i].data);
    }
    for (uint32_t i = 0; i < c->nobj; i++)
        if (c->obj[i].type == T_POOL) pool_put(c->obj[i].data);
    for (int i = 0; i < c->nfds; i++) sfile_put(c->fds[i]);
    for (int i = 0; i < c->nout_fds; i++) sfile_put(c->out_fds[i]);
    mutex_unlock(&c->lock);
    sfile_put(c->sock);
    kfree(c->out.b);
    kfree(c->obj);
    kfree(c);
    return 0;
}

static int server_main(void *arg)
{
    struct sfile *listener = arg;
    for (;;) {
        uint64_t gen = sv_poll_gen();
        struct sfile *s = sk_kernel_accept(listener);
        if (!s) {
            sv_poll_wait_gen(gen, 1000);
            continue;
        }
        struct wl_client *c = kzalloc(sizeof(*c));
        if (!c) { sfile_put(s); continue; }
        c->lock = (mutex_t)MUTEX_INIT("wl-client");
        c->sock = s;
        c->pid = sk_kernel_peer_pid(s);
        if (!thread_create_ex("wl-client", client_main, c, 0, -1, NULL, 64 * 1024)) {
            sfile_put(s);
            kfree(c);
        }
    }
    return 0;
}

/* started with the first program that could want it */
void wayland_start(int uid)
{
    if (__atomic_exchange_n(&server_started, true, __ATOMIC_ACQ_REL)) return;
    char dir[64], path[80];
    snprintf(dir, sizeof(dir), "/run/user/%d", uid);
    vfs_mkdir("/run");
    vfs_mkdir("/run/user");
    vfs_mkdir(dir);
    snprintf(path, sizeof(path), "%s/wayland-0", dir);
    struct sfile *l = sk_kernel_listen(path);
    if (!l || !thread_create_ex("wayland", server_main, l, 0, -1, NULL, 32 * 1024)) {
        klog("wayland: cannot start the display server at %s", path);
        if (l) sfile_put(l);
        server_started = false;
        return;
    }
    klog("wayland: display server at %s", path);
}
