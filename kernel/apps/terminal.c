/*
 * Terminal emulator, compatible with what programs expect of an "xterm":
 * UTF-8, 256 and true colours, scroll regions, insert/delete of lines and
 * characters, the second (full screen) buffer, line drawing characters, window
 * titles and answers to status requests. Lines leaving the main screen go into
 * a scrollback; text is selected with the mouse and copied. The shell runs on
 * its own thread and talks through a tty.
 */
#include <sys.h>
#include <wm.h>
#include <tty.h>
#include <sched.h>
#include <mm.h>
#include <abi.h>


#define TCOLS 200
#define TLINES 1200
#define ALT_ROWS 256
#define DEF_FG 0xFFD7DBEEu
#define DEF_BG 0x00000000u      /* alpha 0 = default background */
#define SOLID_BG 0xFF0E1120u    /* the background colour, where reverse video needs it as a text colour */
#define MAX_PARAMS 16

enum { ATTR_BOLD = 1, ATTR_DIM = 2, ATTR_UNDERLINE = 4, ATTR_REVERSE = 8 };
enum { ST_TEXT, ST_ESC, ST_CSI, ST_OSC, ST_STRING, ST_CHARSET0, ST_CHARSET1, ST_SKIP };

struct tcell {
    uint32_t ch;
    uint32_t fg;
    uint32_t bg;
    uint32_t flags;
};

struct cursor_state {
    int cx, cy;
    uint32_t fg, bg;
    uint8_t attr;
    bool g0_lines, g1_lines, shift;
};

struct term {
    spinlock_t lock;
    struct tcell *buf;          /* main screen and scrollback: TLINES x TCOLS ring */
    struct tcell *alt;          /* second screen: ALT_ROWS x TCOLS */
    uint64_t total;             /* lines ever created */
    uint64_t base;              /* absolute number of the screen's first line */
    bool alt_on;
    int cx, cy;                 /* cursor, relative to the screen */
    bool wrap_next;             /* the last column is written: the next character starts a new line */
    int top, bot;               /* scroll region */
    int cols, rows;
    int cw, chh;                /* cell size */
    uint32_t fg, bg;
    uint8_t attr;
    bool g0_lines, g1_lines, shift;     /* character sets */
    bool autowrap, insert, origin;
    uint32_t last_ch;
    struct cursor_state saved, saved_alt;
    int scroll;                 /* lines scrolled back by the user */
    /* escape parser */
    int st;
    int params[MAX_PARAMS], nparams;
    char prefix, inter;
    char osc[128];
    int osclen;
    char title[96];
    bool title_dirty;
    uint8_t utf[4];
    int utflen, utfneed;
    /* selection */
    bool selecting, has_sel;
    uint64_t sl0, sl1;
    int sc0, sc1;
    volatile bool repaint_posted;
    bool win_gone;
    bool cursor_on;
    window_t *win;
    struct tty tty;
    uint8_t opacity;
};

static const uint32_t ansi16[16] = {
    0xFF1C1F2E, 0xFFFF5C7A, 0xFF35D69A, 0xFFFFC233, 0xFF5B9BFF, 0xFFB06BFF, 0xFF2BD4E6, 0xFFD7DBEE,
    0xFF646B90, 0xFFFF8AA0, 0xFF6BF0B8, 0xFFFFDA70, 0xFF8AB8FF, 0xFFCD9CFF, 0xFF70ECF7, 0xFFFFFFFF,
};

/* ------------------------------------------------------------------------
 * the screen
 * ---------------------------------------------------------------------- */

static struct tcell *line_ptr(struct term *t, uint64_t l)
{
    return &t->buf[(l % TLINES) * TCOLS];
}

/* the cells of screen row r */
static struct tcell *row_ptr(struct term *t, int r)
{
    return t->alt_on ? &t->alt[r * TCOLS] : line_ptr(t, t->base + (uint64_t)r);
}

static void erase(struct tcell *c, int from, int to, uint32_t bg)
{
    for (int i = MAX(from, 0); i < to && i < TCOLS; i++) { c[i].ch = ' '; c[i].fg = DEF_FG; c[i].bg = bg; c[i].flags = 0; }
}

static void erase_row(struct term *t, int r)
{
    erase(row_ptr(t, r), 0, TCOLS, t->bg);
}

/* make sure every screen line of the ring exists */
static void ensure_lines(struct term *t)
{
    while (t->total < t->base + (uint64_t)t->rows) erase(line_ptr(t, t->total++), 0, TCOLS, DEF_BG);
}

static void copy_row(struct term *t, int to, int from)
{
    memcpy(row_ptr(t, to), row_ptr(t, from), sizeof(struct tcell) * TCOLS);
}

static void scroll_up(struct term *t, int from, int n)
{
    n = CLAMP(n, 0, t->bot - from + 1);
    if (!t->alt_on && from == 0 && t->bot == t->rows - 1) {
        /* the whole main screen moves: its first line becomes history */
        while (n--) {
            t->base++;
            ensure_lines(t);
            erase_row(t, t->rows - 1);
        }
        return;
    }
    for (int r = from; r + n <= t->bot; r++) copy_row(t, r, r + n);
    for (int r = t->bot - n + 1; r <= t->bot; r++) erase_row(t, r);
}

static void scroll_down(struct term *t, int from, int n)
{
    n = CLAMP(n, 0, t->bot - from + 1);
    for (int r = t->bot; r - n >= from; r--) copy_row(t, r, r - n);
    for (int r = from; r < from + n; r++) erase_row(t, r);
}

static void line_feed(struct term *t)
{
    t->wrap_next = false;
    if (t->cy == t->bot) scroll_up(t, t->top, 1);
    else if (t->cy < t->rows - 1) t->cy++;
}

static void reverse_index(struct term *t)
{
    t->wrap_next = false;
    if (t->cy == t->top) scroll_down(t, t->top, 1);
    else if (t->cy > 0) t->cy--;
}

/* the DEC "special graphics" set: programs draw frames with these letters */
static uint32_t line_drawing(uint32_t ch)
{
    static const uint16_t map[31] = {
        0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C,
        0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534, 0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3,
        0x00B7,
    };
    return ch >= 0x60 && ch <= 0x7E ? map[ch - 0x60] : ch;
}

static void put_char(struct term *t, uint32_t ch)
{
    if (t->shift ? t->g1_lines : t->g0_lines) ch = line_drawing(ch);
    if (t->wrap_next && t->autowrap) {
        t->cx = 0;
        line_feed(t);
    }
    t->wrap_next = false;
    struct tcell *row = row_ptr(t, t->cy);
    if (t->insert) for (int i = t->cols - 1; i > t->cx; i--) row[i] = row[i - 1];
    struct tcell *c = &row[t->cx];
    uint32_t fg = (t->attr & ATTR_BOLD) && t->fg == DEF_FG ? 0xFFFFFFFFu : t->fg, bg = t->bg;
    if (t->attr & ATTR_DIM) fg = (fg & 0xFF000000u) | ((fg >> 1) & 0x007F7F7Fu) | 0x00202028u;
    if (t->attr & ATTR_REVERSE) {
        uint32_t x = C_A(bg) ? bg : SOLID_BG;
        bg = fg;
        fg = x;
    }
    c->ch = ch;
    c->fg = fg;
    c->bg = bg;
    c->flags = t->attr & ATTR_UNDERLINE;
    t->last_ch = ch;
    if (t->cx >= t->cols - 1) t->wrap_next = true;
    else t->cx++;
}

static void move_to(struct term *t, int r, int c)
{
    int lo = t->origin ? t->top : 0, hi = t->origin ? t->bot : t->rows - 1;
    t->cy = CLAMP(r + lo, lo, hi);
    t->cx = CLAMP(c, 0, t->cols - 1);
    t->wrap_next = false;
}

static void save_cursor(struct term *t)
{
    struct cursor_state *s = t->alt_on ? &t->saved_alt : &t->saved;
    *s = (struct cursor_state){ t->cx, t->cy, t->fg, t->bg, t->attr, t->g0_lines, t->g1_lines, t->shift };
}

static void restore_cursor(struct term *t)
{
    struct cursor_state *s = t->alt_on ? &t->saved_alt : &t->saved;
    t->cx = CLAMP(s->cx, 0, t->cols - 1);
    t->cy = CLAMP(s->cy, 0, t->rows - 1);
    t->fg = s->fg;
    t->bg = s->bg;
    t->attr = s->attr;
    t->g0_lines = s->g0_lines;
    t->g1_lines = s->g1_lines;
    t->shift = s->shift;
    t->wrap_next = false;
}

static void set_alt(struct term *t, bool on)
{
    if (t->alt_on == on) return;
    t->alt_on = on;
    t->has_sel = t->selecting = false;
    t->scroll = 0;
    t->top = 0;
    t->bot = t->rows - 1;
    if (on) for (int r = 0; r < t->rows; r++) erase_row(t, r);
}

static void reset_state(struct term *t)
{
    t->fg = DEF_FG;
    t->bg = DEF_BG;
    t->attr = 0;
    t->g0_lines = t->g1_lines = t->shift = false;
    t->autowrap = true;
    t->insert = t->origin = false;
    t->cursor_on = true;
    t->top = 0;
    t->bot = t->rows - 1;
    t->wrap_next = false;
    t->saved = t->saved_alt = (struct cursor_state){ 0, 0, DEF_FG, DEF_BG, 0, false, false, false };
}

/* ------------------------------------------------------------------------
 * control sequences
 * ---------------------------------------------------------------------- */

static int arg(struct term *t, int i, int def)
{
    return i < t->nparams && t->params[i] >= 0 ? t->params[i] : def;
}

/* a count: missing and zero both mean one */
static int count(struct term *t)
{
    return MAX(arg(t, 0, 1), 1);
}

static uint32_t colour256(int idx)
{
    if (idx < 16) return ansi16[idx & 15];
    if (idx < 232) {
        static const uint8_t v[6] = { 0, 95, 135, 175, 215, 255 };
        idx -= 16;
        return RGB(v[(idx / 36) % 6], v[(idx / 6) % 6], v[idx % 6]);
    }
    int g = 8 + (idx - 232) * 10;
    return RGB(g, g, g);
}

static void sgr(struct term *t)
{
    if (!t->nparams) { t->fg = DEF_FG; t->bg = DEF_BG; t->attr = 0; return; }
    for (int i = 0; i < t->nparams; i++) {
        int a = arg(t, i, 0);
        if (a == 0) { t->fg = DEF_FG; t->bg = DEF_BG; t->attr = 0; }
        else if (a == 1) t->attr |= ATTR_BOLD;
        else if (a == 2) t->attr |= ATTR_DIM;
        else if (a == 4) t->attr |= ATTR_UNDERLINE;
        else if (a == 7) t->attr |= ATTR_REVERSE;
        else if (a == 22) t->attr &= (uint8_t)~(ATTR_BOLD | ATTR_DIM);
        else if (a == 24) t->attr &= (uint8_t)~ATTR_UNDERLINE;
        else if (a == 27) t->attr &= (uint8_t)~ATTR_REVERSE;
        else if (a >= 30 && a <= 37) t->fg = ansi16[a - 30 + (t->attr & ATTR_BOLD ? 8 : 0)];
        else if (a == 39) t->fg = DEF_FG;
        else if (a >= 40 && a <= 47) t->bg = ansi16[a - 40];
        else if (a == 49) t->bg = DEF_BG;
        else if (a >= 90 && a <= 97) t->fg = ansi16[a - 90 + 8];
        else if (a >= 100 && a <= 107) t->bg = ansi16[a - 100 + 8];
        else if (a == 38 || a == 48) {
            uint32_t c;
            if (arg(t, i + 1, 0) == 2) { c = RGB(arg(t, i + 2, 0) & 255, arg(t, i + 3, 0) & 255, arg(t, i + 4, 0) & 255); i += 4; }
            else if (arg(t, i + 1, 0) == 5) { c = colour256(arg(t, i + 2, 0) & 255); i += 2; }
            else break;
            if (a == 38) t->fg = c; else t->bg = c;
        }
    }
}

static void set_mode(struct term *t, bool on)
{
    for (int i = 0; i < t->nparams; i++) {
        int m = arg(t, i, 0);
        if (t->prefix != '?') {
            if (m == 4) t->insert = on;
            continue;
        }
        switch (m) {
        case 1: t->tty.app_cursor = on; break;
        case 6: t->origin = on; move_to(t, 0, 0); break;
        case 7: t->autowrap = on; break;
        case 25: t->cursor_on = on; break;
        case 47: case 1047: set_alt(t, on); break;
        case 1048: if (on) save_cursor(t); else restore_cursor(t); break;
        case 1049:
            if (on) { if (!t->alt_on) { save_cursor(t); set_alt(t, true); move_to(t, 0, 0); } }
            else if (t->alt_on) { set_alt(t, false); restore_cursor(t); }
            break;
        case 2004: t->tty.bracketed_paste = on; break;
        }
    }
}

static void report(struct term *t, const char *fmt, int a, int b)
{
    char r[32];
    int n = snprintf(r, sizeof(r), fmt, a, b);
    tty_reply(&t->tty, r, (size_t)n);
}

static void erase_display(struct term *t, int mode)
{
    if (mode == 0) {
        erase(row_ptr(t, t->cy), t->cx, TCOLS, t->bg);
        for (int r = t->cy + 1; r < t->rows; r++) erase_row(t, r);
    } else if (mode == 1) {
        for (int r = 0; r < t->cy; r++) erase_row(t, r);
        erase(row_ptr(t, t->cy), 0, t->cx + 1, t->bg);
    } else if (mode == 2 && !t->alt_on) {
        /* clearing the main screen keeps what was on it in the scrollback */
        int top = t->top, bot = t->bot, used = 0;
        for (int r = 0; r < t->rows; r++) {
            struct tcell *c = row_ptr(t, r);
            for (int i = 0; i < t->cols; i++) if (c[i].ch != ' ') { used = r + 1; break; }
        }
        t->top = 0;
        t->bot = t->rows - 1;
        scroll_up(t, 0, used);
        t->top = top;
        t->bot = bot;
        for (int r = 0; r < t->rows; r++) erase_row(t, r);
    } else {
        for (int r = 0; r < t->rows; r++) erase_row(t, r);
    }
}

static void do_csi(struct term *t, char final)
{
    if (t->inter) return;                                   /* cursor shapes and the like */
    if (t->prefix && final != 'h' && final != 'l' && final != 'J' && final != 'K' && !(t->prefix == '>' && final == 'c')) return;
    struct tcell *row = row_ptr(t, t->cy);
    switch (final) {
    case 'm': sgr(t); break;
    case 'A': { int lim = t->cy >= t->top ? t->top : 0; t->cy = MAX(lim, t->cy - count(t)); t->wrap_next = false; break; }
    case 'B': case 'e': { int lim = t->cy <= t->bot ? t->bot : t->rows - 1; t->cy = MIN(lim, t->cy + count(t)); t->wrap_next = false; break; }
    case 'C': case 'a': t->cx = MIN(t->cols - 1, t->cx + count(t)); t->wrap_next = false; break;
    case 'D': t->cx = MAX(0, t->cx - count(t)); t->wrap_next = false; break;
    case 'E': t->cx = 0; t->cy = MIN(t->rows - 1, t->cy + count(t)); t->wrap_next = false; break;
    case 'F': t->cx = 0; t->cy = MAX(0, t->cy - count(t)); t->wrap_next = false; break;
    case 'G': case '`': t->cx = CLAMP(arg(t, 0, 1) - 1, 0, t->cols - 1); t->wrap_next = false; break;
    case 'd': move_to(t, arg(t, 0, 1) - 1, t->cx); break;
    case 'H': case 'f': move_to(t, arg(t, 0, 1) - 1, arg(t, 1, 1) - 1); break;
    case 'J': erase_display(t, arg(t, 0, 0)); break;
    case 'K': {
        int mode = arg(t, 0, 0);
        erase(row, mode == 0 ? t->cx : 0, mode == 1 ? t->cx + 1 : TCOLS, t->bg);
        break;
    }
    case 'X': erase(row, t->cx, t->cx + count(t), t->bg); break;
    case 'P': {
        int n = MIN(count(t), t->cols - t->cx);
        for (int i = t->cx; i + n < t->cols; i++) row[i] = row[i + n];
        erase(row, t->cols - n, t->cols, t->bg);
        break;
    }
    case '@': {
        int n = MIN(count(t), t->cols - t->cx);
        for (int i = t->cols - 1; i >= t->cx + n; i--) row[i] = row[i - n];
        erase(row, t->cx, t->cx + n, t->bg);
        break;
    }
    case 'L': if (t->cy >= t->top && t->cy <= t->bot) scroll_down(t, t->cy, count(t)); break;
    case 'M':
        if (t->cy >= t->top && t->cy <= t->bot) {
            if (t->cy == 0) {
                /* deleting at the very top must not feed the scrollback */
                int n = MIN(count(t), t->bot + 1);
                for (int r = 0; r + n <= t->bot; r++) copy_row(t, r, r + n);
                for (int r = t->bot - n + 1; r <= t->bot; r++) erase_row(t, r);
            } else scroll_up(t, t->cy, count(t));
        }
        break;
    case 'S': scroll_up(t, t->top, count(t)); break;
    case 'T': scroll_down(t, t->top, count(t)); break;
    case 'b': { int n = MIN(count(t), t->cols * t->rows); while (n-- && t->last_ch) put_char(t, t->last_ch); break; }
    case 'r': {
        int top = arg(t, 0, 1) - 1, bot = arg(t, 1, t->rows) - 1;
        if (top >= 0 && bot < t->rows && top < bot) { t->top = top; t->bot = bot; }
        else { t->top = 0; t->bot = t->rows - 1; }
        move_to(t, 0, 0);
        break;
    }
    case 's': save_cursor(t); break;
    case 'u': restore_cursor(t); break;
    case 'h': set_mode(t, true); break;
    case 'l': set_mode(t, false); break;
    case 'n':
        if (arg(t, 0, 0) == 5) tty_reply(&t->tty, "\x1b[0n", 4);
        else if (arg(t, 0, 0) == 6) report(t, "\x1b[%d;%dR", t->cy + 1 - (t->origin ? t->top : 0), t->cx + 1);
        break;
    case 'c':
        if (t->prefix == '>') tty_reply(&t->tty, "\x1b[>0;10;0c", 10);
        else tty_reply(&t->tty, "\x1b[?1;2c", 7);
        break;
    }
}

static void control(struct term *t, uint32_t ch)
{
    switch (ch) {
    case '\n': case 11: case 12: line_feed(t); break;
    case '\r': t->cx = 0; t->wrap_next = false; break;
    case '\b': if (t->cx > 0) t->cx--; t->wrap_next = false; break;
    case '\t': t->cx = MIN(t->cols - 1, (t->cx / 8 + 1) * 8); break;
    case 14: t->shift = true; break;
    case 15: t->shift = false; break;
    }
}

static void term_feed(struct term *t, uint32_t ch)
{
    /* control characters work even in the middle of a sequence */
    if (ch < 32 && ch != 27 && t->st != ST_OSC && t->st != ST_STRING) { control(t, ch); return; }
    switch (t->st) {
    case ST_TEXT:
        if (ch == 27) t->st = ST_ESC;
        else if (ch != 127) put_char(t, ch);
        break;
    case ST_ESC:
        t->st = ST_TEXT;
        switch (ch) {
        case '[': t->st = ST_CSI; t->nparams = 0; t->prefix = t->inter = 0; break;
        case ']': t->st = ST_OSC; t->osclen = 0; break;
        case 'P': case '_': case '^': case 'X': t->st = ST_STRING; t->osclen = 0; break;
        case '(': t->st = ST_CHARSET0; break;
        case ')': t->st = ST_CHARSET1; break;
        case '*': case '+': case '#': case '%': case ' ': t->st = ST_SKIP; break;
        case '7': save_cursor(t); break;
        case '8': restore_cursor(t); break;
        case 'D': line_feed(t); break;
        case 'E': t->cx = 0; line_feed(t); break;
        case 'M': reverse_index(t); break;
        case 'c':
            set_alt(t, false);
            reset_state(t);
            erase_display(t, 2);
            move_to(t, 0, 0);
            break;
        case 27: t->st = ST_ESC; break;
        }
        break;
    case ST_CSI:
        if (ch >= '0' && ch <= '9') {
            if (!t->nparams) { t->nparams = 1; t->params[0] = -1; }
            int *v = &t->params[t->nparams - 1];
            *v = MIN((*v < 0 ? 0 : *v) * 10 + (int)(ch - '0'), 99999);
        } else if (ch == ';' || ch == ':') {
            if (!t->nparams) { t->nparams = 1; t->params[0] = -1; }
            if (t->nparams < MAX_PARAMS) t->params[t->nparams++] = -1;
        } else if (ch >= '<' && ch <= '?') {
            t->prefix = (char)ch;
        } else if (ch >= 32 && ch < 48) {
            t->inter = (char)ch;
        } else if (ch >= 64 && ch < 127) {
            t->st = ST_TEXT;
            do_csi(t, (char)ch);
        } else {
            t->st = ch == 27 ? ST_ESC : ST_TEXT;
        }
        break;
    case ST_OSC: case ST_STRING:
        /* ends with BEL or ESC \ (the ESC is taken here, the backslash by ST_SKIP) */
        if (ch == 7 || ch == 27) {
            if (t->st == ST_OSC && t->osclen > 2 && (t->osc[0] == '0' || t->osc[0] == '2') && t->osc[1] == ';') {
                t->osc[t->osclen] = 0;
                strlcpy(t->title, t->osc + 2, sizeof(t->title));
                t->title_dirty = true;
            }
            t->st = ch == 27 ? ST_SKIP : ST_TEXT;
        } else if (t->st == ST_OSC && ch >= 32 && t->osclen < (int)sizeof(t->osc) - 5) {
            t->osclen += utf8_encode(ch, t->osc + t->osclen);
        }
        break;
    case ST_CHARSET0: t->g0_lines = ch == '0'; t->st = ST_TEXT; break;
    case ST_CHARSET1: t->g1_lines = ch == '0'; t->st = ST_TEXT; break;
    default: t->st = ST_TEXT; break;
    }
}

static void term_write(void *ctx, const char *s, size_t n)
{
    struct term *t = ctx;
    spin_lock(&t->lock);
    for (size_t i = 0; i < n; i++) {
        uint8_t b = (uint8_t)s[i];
        if (t->utfneed) {
            if ((b & 0xC0) == 0x80) {
                t->utf[t->utflen++] = b;
                if (t->utflen == t->utfneed) {
                    char tmp[5] = { 0 };
                    memcpy(tmp, t->utf, (size_t)t->utflen);
                    const char *p = tmp;
                    term_feed(t, utf8_next(&p));
                    t->utfneed = 0;
                }
                continue;
            }
            t->utfneed = 0;                                 /* a broken sequence: drop it */
        }
        if (b >= 0xC0) {
            t->utf[0] = b;
            t->utflen = 1;
            t->utfneed = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : 2;
            continue;
        }
        term_feed(t, b);
    }
    t->scroll = 0;
    if (!t->repaint_posted && !t->win_gone) {
        t->repaint_posted = true;
        struct gui_event ev = { 0 };
        ev.type = EV_TIMER;
        wm_post_event(t->win, &ev);
    }
    spin_unlock(&t->lock);
}

static void term_hangup(void *ctx)
{
    struct term *t = ctx;
    spin_lock(&t->lock);
    if (!t->win_gone) {
        struct gui_event ev = { 0 };
        ev.type = EV_CLOSE;
        wm_post_event(t->win, &ev);
    }
    spin_unlock(&t->lock);
}

static void term_release(void *ctx)
{
    struct term *t = ctx;
    kfree(t->buf);
    kfree(t->alt);
    kfree(t);
}

/* the oldest line still in the scrollback */
static uint64_t oldest_line(const struct term *t)
{
    return t->total > TLINES ? t->total - TLINES : 0;
}

static int max_scroll(const struct term *t)
{
    return t->alt_on ? 0 : (int)(t->base - MIN(t->base, oldest_line(t)));
}

/* the line shown in window row r, and the number the selection knows it by */
static struct tcell *view_line(struct term *t, int r, uint64_t *number)
{
    *number = t->base + (uint64_t)r - (uint64_t)(t->alt_on ? 0 : t->scroll);
    return t->alt_on ? &t->alt[r * TCOLS] : line_ptr(t, *number);
}

/* ------------------------------------------------------------------------
 * painting
 * ---------------------------------------------------------------------- */

#define PAD 8

static bool in_sel(struct term *t, uint64_t l, int c)
{
    if (!t->has_sel && !t->selecting) return false;
    uint64_t a = t->sl0, b = t->sl1;
    int ca = t->sc0, cb = t->sc1;
    if (a > b || (a == b && ca > cb)) { uint64_t x = a; a = b; b = x; int y = ca; ca = cb; cb = y; }
    if (l < a || l > b) return false;
    if (l == a && c < ca) return false;
    if (l == b && c >= cb) return false;
    return true;
}

static void term_paint(struct term *t, surface_t *s)
{
    uint32_t bgc = ALPHA(0x0E1120, t->opacity);
    memset32(s->px, bgc, (size_t)s->stride * s->h);
    spin_lock(&t->lock);
    t->repaint_posted = false;
    int asc_off = 1;
    for (int r = 0; r < t->rows; r++) {
        uint64_t l;
        struct tcell *line = view_line(t, r, &l);
        int y = PAD + r * t->chh;
        for (int c = 0; c < t->cols; c++) {
            struct tcell *cell = &line[c];
            int x = PAD + c * t->cw;
            bool sel = in_sel(t, l, c);
            if (sel) gfx_fill(s, x, y, t->cw, t->chh, ALPHA(theme.accent, 120));
            else if (C_A(cell->bg)) gfx_fill(s, x, y, t->cw, t->chh, cell->bg);
            if (cell->ch != ' ' && cell->ch) {
                uint32_t ch = cell->ch;
                /* box drawing and block characters fill the whole cell */
                if (ch == 0x2588) gfx_fill(s, x, y, t->cw, t->chh, cell->fg);
                else if (ch == 0x2580) gfx_fill(s, x, y, t->cw, t->chh / 2, cell->fg);
                else if (ch == 0x2584) gfx_fill(s, x, y + t->chh / 2, t->cw, t->chh - t->chh / 2, cell->fg);
                else gfx_char(s, font_mono, x, y + asc_off, ch, cell->fg);
            }
            if (cell->flags & ATTR_UNDERLINE) gfx_fill(s, x, y + t->chh - 2, t->cw, 1, cell->fg);
        }
    }
    /* cursor */
    if (t->cursor_on && !t->scroll) {
        int x = PAD + t->cx * t->cw, y = PAD + t->cy * t->chh;
        gfx_fill(s, x, y + 1, 2, t->chh - 2, theme.accent2);
    }
    /* scrollback indicator */
    if (t->scroll) {
        int history = max_scroll(t);
        int h = s->h - 8;
        int th = MAX(20, (int)((int64_t)h * t->rows / (history + t->rows)));
        int ty = 4 + (int)((int64_t)(h - th) * (history - t->scroll) / MAX(history, 1));
        gfx_round_rect(s, s->w - 8, ty, 4, th, 2, ALPHA(0xFFFFFF, 90));
    }
    spin_unlock(&t->lock);
}

static void term_resize(struct term *t, int w, int h)
{
    spin_lock(&t->lock);
    int cols = CLAMP((w - 2 * PAD) / t->cw, 10, TCOLS);
    int rows = CLAMP((h - 2 * PAD) / t->chh, 3, ALT_ROWS);
    bool changed = cols != t->cols || rows != t->rows;
    bool alt = t->alt_on;
    t->alt_on = false;                                      /* adjust the main screen first */
    int old = t->rows;
    /* the cursor line stays visible; a taller window shows more history */
    int cy = alt ? t->saved.cy : t->cy;
    uint64_t base = t->base;
    if (cy >= rows) base += (uint64_t)(cy - rows + 1);
    else if (rows > old) {
        uint64_t take = MIN((uint64_t)(rows - old), t->base - MIN(t->base, oldest_line(t)));
        base -= take;
    }
    cy = CLAMP(cy + (int)(t->base - base), 0, rows - 1);
    t->base = base;
    t->rows = rows;
    t->cols = cols;
    ensure_lines(t);
    if (alt) {
        t->saved.cy = cy;
        t->alt_on = true;
        for (int r = old; r < rows; r++) erase(row_ptr(t, r), 0, TCOLS, DEF_BG);
        t->cy = MIN(t->cy, rows - 1);
    } else {
        t->cy = cy;
    }
    t->cx = MIN(t->cx, cols - 1);
    t->top = 0;
    t->bot = rows - 1;
    t->scroll = MIN(t->scroll, max_scroll(t));
    t->tty.cols = cols;
    t->tty.rows = rows;
    int fg = t->tty.fg_pid;
    spin_unlock(&t->lock);
    if (changed && fg) proc_winch(fg);
}

static void cell_at(struct term *t, int x, int y, uint64_t *l, int *c)
{
    int r = CLAMP((y - PAD) / t->chh, 0, t->rows - 1);
    *c = CLAMP((x - PAD + t->cw / 2) / t->cw, 0, t->cols);
    view_line(t, r, l);
}

static void copy_selection(struct term *t)
{
    uint64_t a = t->sl0, b = t->sl1;
    int ca = t->sc0, cb = t->sc1;
    if (a > b || (a == b && ca > cb)) { uint64_t x = a; a = b; b = x; int y = ca; ca = cb; cb = y; }
    size_t cap = (size_t)(b - a + 1) * (TCOLS * 4 + 1) + 1;
    char *out = kmalloc(cap);
    if (!out) return;
    size_t n = 0;
    for (uint64_t l = a; l <= b; l++) {
        if (t->alt_on && (l < t->base || l >= t->base + (uint64_t)t->rows)) continue;
        struct tcell *line = t->alt_on ? &t->alt[(l - t->base) * TCOLS] : line_ptr(t, l);
        int from = l == a ? ca : 0, to = l == b ? cb : t->cols;
        int last = to;
        while (last > from && line[last - 1].ch == ' ') last--;
        for (int c = from; c < last; c++) n += (size_t)utf8_encode(line[c].ch, out + n);
        if (l != b) out[n++] = '\n';
    }
    clipboard_set(out, n);
    kfree(out);
}

int terminal_main(void *arg)
{
    const char *start_cmd = arg;
    struct term *t = kzalloc(sizeof(*t));
    if (!t) return 1;
    t->buf = kmalloc(sizeof(struct tcell) * TCOLS * TLINES);
    t->alt = kmalloc(sizeof(struct tcell) * TCOLS * ALT_ROWS);
    if (!t->buf || !t->alt) { kfree(t->buf); kfree(t->alt); kfree(t); return 1; }
    spin_init(&t->lock, "term");
    t->cw = font_char_width(font_mono, 'M');
    t->chh = font_height(font_mono) + 1;
    t->opacity = 242;
    t->cols = 92;
    t->rows = 28;
    reset_state(t);
    ensure_lines(t);
    int W = t->cw * 92 + 2 * PAD, H = t->chh * 28 + 2 * PAD;
    t->win = wm_create(N_("Terminal"), W, H, WF_RESIZABLE | WF_TRANSLUCENT);
    if (!t->win) { kfree(t->buf); kfree(t->alt); kfree(t); return 1; }
    wm_set_icon(t->win, ICON_TERMINAL);
    wm_set_min_size(t->win, 320, 160);
    tty_init(&t->tty, term_write, t);
    term_resize(t, W, H);
    t->tty.hangup = term_hangup;
    t->tty.release = term_release;
    tty_get(&t->tty);                 /* one reference for the shell */
    t->tty.cols = t->cols;
    t->tty.rows = t->rows;
    if (start_cmd) {
        strlcpy(t->tty.line, start_cmd, sizeof(t->tty.line));
        kfree((void *)start_cmd);
    }
    thread_t *sh = thread_create_ex("shell", shell_main, &t->tty, 0, -1, NULL, 64 * 1024);
    UNUSED(sh);

    bool dirty = true;
    struct gui_event ev;
    for (;;) {
        if (dirty) {
            surface_t *s = wm_begin(t->win);
            term_paint(t, s);
            wm_present(t->win);
            dirty = false;
        }
        if (!wm_wait_event(t->win, &ev, dirty ? 0 : -1)) continue;
        if (ev.type == EV_CLOSE) break;
        switch (ev.type) {
        case EV_RESIZE:
            term_resize(t, ev.x, ev.y);
            dirty = true;
            break;
        case EV_TIMER:
            if (t->title_dirty) {
                char title[128];
                spin_lock(&t->lock);
                if (t->title[0]) snprintf(title, sizeof(title), "Terminal - %s", t->title);
                else strlcpy(title, "Terminal", sizeof(title));
                t->title_dirty = false;
                spin_unlock(&t->lock);
                wm_set_title(t->win, title);
            }
            dirty = true;
            break;
        case EV_KEY_DOWN:
            if ((ev.mods & MOD_CTRL) && (ev.mods & MOD_SHIFT) && ev.key == KEY_V) {
                char *c = clipboard_get();
                if (c) { tty_paste(&t->tty, c); kfree(c); }
                break;
            }
            if ((ev.mods & MOD_CTRL) && (ev.mods & MOD_SHIFT) && ev.key == KEY_C) {
                if (t->has_sel) copy_selection(t);
                break;
            }
            if ((ev.mods & MOD_SHIFT) && ev.key == KEY_PAGEUP) {
                spin_lock(&t->lock);
                t->scroll = MIN(t->scroll + t->rows / 2, max_scroll(t));
                spin_unlock(&t->lock);
                dirty = true;
                break;
            }
            if ((ev.mods & MOD_SHIFT) && ev.key == KEY_PAGEDOWN) {
                t->scroll = MAX(0, t->scroll - t->rows / 2);
                dirty = true;
                break;
            }
            if (t->scroll) { t->scroll = 0; dirty = true; }
            if (t->has_sel) { t->has_sel = false; dirty = true; }
            tty_input(&t->tty, &ev);
            break;
        case EV_MOUSE_WHEEL:
            if (t->alt_on && !t->tty.raw) {
                /* a full screen program has no scrollback: the wheel moves its cursor keys */
                struct gui_event k = { 0 };
                k.type = EV_KEY_DOWN;
                k.key = ev.wheel < 0 ? KEY_UP : KEY_DOWN;
                for (int i = 0; i < 3; i++) tty_input(&t->tty, &k);
                break;
            }
            spin_lock(&t->lock);
            t->scroll = CLAMP(t->scroll - ev.wheel * 3, 0, max_scroll(t));
            spin_unlock(&t->lock);
            dirty = true;
            break;
        case EV_MOUSE_DOWN:
            if (ev.button == BTN_LEFT) {
                cell_at(t, ev.x, ev.y, &t->sl0, &t->sc0);
                t->sl1 = t->sl0;
                t->sc1 = t->sc0;
                t->selecting = true;
                t->has_sel = false;
                dirty = true;
            } else if (ev.button == BTN_MIDDLE || ev.button == BTN_RIGHT) {
                char *c = clipboard_get();
                if (c) { tty_paste(&t->tty, c); kfree(c); }
            }
            break;
        case EV_MOUSE_MOVE:
            if (t->selecting) {
                cell_at(t, ev.x, ev.y, &t->sl1, &t->sc1);
                dirty = true;
            }
            break;
        case EV_MOUSE_UP:
            if (t->selecting && ev.button == BTN_LEFT) {
                t->selecting = false;
                cell_at(t, ev.x, ev.y, &t->sl1, &t->sc1);
                t->has_sel = t->sl0 != t->sl1 || t->sc0 != t->sc1;
                if (t->has_sel) copy_selection(t);
                dirty = true;
            }
            break;
        }
    }
    spin_lock(&t->lock);
    t->win_gone = true;
    spin_unlock(&t->lock);
    tty_close(&t->tty);
    wm_destroy(t->win);
    tty_put(&t->tty);
    return 0;
}
