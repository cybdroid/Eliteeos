/*
 * Terminal line discipline. The terminal window feeds key events in; the
 * shell reads raw keys, user programs read cooked lines.
 */
void proc_interrupt(int pid);
#include <tty.h>
#include <sched.h>
#include <mm.h>
#include <dev.h>

void tty_init(struct tty *t, void (*out)(void *, const char *, size_t), void *term)
{
    memset(t, 0, sizeof(*t));
    spin_init(&t->lock, "tty");
    t->out = out;
    t->term = term;
    t->raw = true;
    t->cols = 80;
    t->rows = 25;
    t->refs = 1;
    tty_mode_reset(t);
}

void tty_mode_reset(struct tty *t)
{
    static const uint8_t cc[19] = { 3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26, 0, 18, 15, 23, 22, 0, 0, 0 };
    t->iflag = TTY_ICRNL | 0x400 | 0x4000;               /* IXON, IUTF8 */
    t->oflag = TTY_OPOST | TTY_ONLCR;
    t->cflag = 0xBF;
    t->lflag = 0x8A3B;                                   /* ISIG ICANON ECHO ECHOE ECHOK ECHOCTL ECHOKE IEXTEN */
    memcpy(t->cc, cc, sizeof(cc));
    t->app_cursor = false;
    t->bracketed_paste = false;
}

void tty_write_raw(struct tty *t, const char *s, size_t n)
{
    if (t->closed || !t->out || !n) return;
    t->out(t->term, s, n);
}

/* text from the system: a new line also returns to the left edge */
void tty_write(struct tty *t, const char *s, size_t n)
{
    size_t start = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] != '\n') continue;
        tty_write_raw(t, s + start, i - start);
        tty_write_raw(t, "\r\n", 2);
        start = i + 1;
    }
    tty_write_raw(t, s + start, n - start);
}

void tty_printf(struct tty *t, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    tty_write(t, buf, (size_t)MIN(n, (int)sizeof(buf) - 1));
}

static void push_bytes(struct tty *t, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (t->rhead - t->rtail >= TTY_RBUF) break;
        t->rbuf[t->rhead++ % TTY_RBUF] = s[i];
    }
}

/* the byte sequence an xterm sends for a key; returns its length, 0 for keys that send nothing */
static int key_bytes(const struct tty *t, const struct gui_event *ev, char *out)
{
    bool ctrl = ev->mods & MOD_CTRL, alt = ev->mods & MOD_ALT, shift = ev->mods & MOD_SHIFT;
    const char *seq = NULL;
    switch (ev->key) {
    case KEY_UP:    seq = t->app_cursor ? "\x1bOA" : "\x1b[A"; break;
    case KEY_DOWN:  seq = t->app_cursor ? "\x1bOB" : "\x1b[B"; break;
    case KEY_RIGHT: seq = t->app_cursor ? "\x1bOC" : "\x1b[C"; break;
    case KEY_LEFT:  seq = t->app_cursor ? "\x1bOD" : "\x1b[D"; break;
    case KEY_HOME:  seq = t->app_cursor ? "\x1bOH" : "\x1b[H"; break;
    case KEY_END:   seq = t->app_cursor ? "\x1bOF" : "\x1b[F"; break;
    case KEY_INSERT: seq = "\x1b[2~"; break;
    case KEY_DELETE: seq = "\x1b[3~"; break;
    case KEY_PAGEUP: seq = "\x1b[5~"; break;
    case KEY_PAGEDOWN: seq = "\x1b[6~"; break;
    case KEY_F1: seq = "\x1bOP"; break;
    case KEY_F2: seq = "\x1bOQ"; break;
    case KEY_F3: seq = "\x1bOR"; break;
    case KEY_F4: seq = "\x1bOS"; break;
    case KEY_F5: seq = "\x1b[15~"; break;
    case KEY_F6: seq = "\x1b[17~"; break;
    case KEY_F7: seq = "\x1b[18~"; break;
    case KEY_F8: seq = "\x1b[19~"; break;
    case KEY_F9: seq = "\x1b[20~"; break;
    case KEY_F10: seq = "\x1b[21~"; break;
    case KEY_F11: seq = "\x1b[23~"; break;
    case KEY_F12: seq = "\x1b[24~"; break;
    case KEY_ENTER: case KEY_KPENTER: seq = "\r"; break;
    case KEY_BACKSPACE: seq = ctrl ? "\x08" : "\x7f"; break;
    case KEY_TAB: seq = shift ? "\x1b[Z" : "\t"; break;
    case KEY_ESC: seq = "\x1b"; break;
    default: break;
    }
    int n = 0;
    if (seq) {
        while (seq[n]) { out[n] = seq[n]; n++; }
        return n;
    }
    if (alt && !(ev->mods & MOD_ALTGR)) out[n++] = 0x1B;
    if (ctrl && !(ev->mods & MOD_ALTGR)) {
        uint32_t c = keymap_char(ev->key, false);
        if (c >= 'a' && c <= 'z') out[n++] = (char)(c - 'a' + 1);
        else if (c == ' ' || ev->key == KEY_SPACE) out[n++] = 0;
        else if (c == '[') out[n++] = 27;
        else if (c == '\\') out[n++] = 28;
        else if (c == ']') out[n++] = 29;
        else return 0;
        return n;
    }
    uint32_t c = ev->ch ? ev->ch : alt ? keymap_char(ev->key, shift) : 0;
    if (c < 32) return 0;
    return n + utf8_encode(c, out + n);
}

/* a program reads byte by byte: hand the keys over at once, echo only when it asks for that */
static void input_unbuffered(struct tty *t, const struct gui_event *ev)
{
    char b[12];
    int n = key_bytes(t, ev, b);
    if (!n) return;
    if (n == 1 && (t->lflag & TTY_ISIG) && (uint8_t)b[0] == t->cc[TTY_VINTR]) {
        t->interrupt = true;
        if (t->fg_pid) proc_interrupt(t->fg_pid);
        return;
    }
    if (n == 1 && b[0] == '\r' && (t->iflag & TTY_ICRNL)) b[0] = '\n';
    spin_lock(&t->lock);
    push_bytes(t, b, (size_t)n);
    spin_unlock(&t->lock);
    if (t->lflag & TTY_ECHO) tty_write(t, b, (size_t)n);
    sched_wake(&t->rbuf);
}

void tty_input(struct tty *t, const struct gui_event *ev)
{
    if (ev->type != EV_KEY_DOWN) return;
    bool ctrl = ev->mods & MOD_CTRL;
    if (!t->raw && !(t->lflag & TTY_ICANON)) { input_unbuffered(t, ev); return; }
    if (ctrl && (ev->key == KEY_C) && (t->raw || (t->lflag & TTY_ISIG))) {
        t->interrupt = true;
        if (t->fg_pid) proc_interrupt(t->fg_pid);
    }
    spin_lock(&t->lock);
    if (t->raw) {
        if (t->khead - t->ktail < TTY_KEYS) {
            t->keys[t->khead % TTY_KEYS] = *ev;
            t->khead++;
        }
        spin_unlock(&t->lock);
        sched_wake(&t->keys);
        return;
    }
    /* cooked mode: line editing with echo */
    char echo[8];
    size_t elen = 0;
    if (ctrl && ev->key == KEY_D) {
        t->eof = true;
    } else if (ev->key == KEY_ENTER || ev->key == KEY_KPENTER) {
        push_bytes(t, t->line, t->linelen);
        push_bytes(t, "\n", 1);
        t->linelen = 0;
        echo[elen++] = '\n';
    } else if (ev->key == KEY_BACKSPACE) {
        if (t->linelen) {
            t->linelen -= (size_t)utf8_prev_len(t->line, t->line + t->linelen);
            memcpy(echo, "\b \b", 3);
            elen = 3;
        }
    } else if (ev->ch >= 32 && !ctrl) {
        char enc[4];
        int n = utf8_encode(ev->ch, enc);
        if (t->linelen + (size_t)n < sizeof(t->line)) {
            memcpy(t->line + t->linelen, enc, (size_t)n);
            t->linelen += (size_t)n;
            memcpy(echo, enc, (size_t)n);
            elen = (size_t)n;
        }
    }
    spin_unlock(&t->lock);
    if (elen && (t->lflag & TTY_ECHO)) tty_write(t, echo, elen);          /* off while a password is typed */
    sched_wake(&t->rbuf);
}

void tty_paste(struct tty *t, const char *s)
{
    struct gui_event ev = { 0 };
    ev.type = EV_KEY_DOWN;
    bool bracket = t->bracketed_paste && !t->raw && !(t->lflag & TTY_ICANON);
    if (bracket) { spin_lock(&t->lock); push_bytes(t, "\x1b[200~", 6); spin_unlock(&t->lock); }
    while (*s) {
        uint32_t cp = utf8_next(&s);
        ev.ch = cp;
        ev.key = cp == '\n' ? KEY_ENTER : cp == '\t' ? KEY_TAB : 0;
        if (cp == '\n') ev.ch = '\n';
        tty_input(t, &ev);
    }
    if (bracket) {
        spin_lock(&t->lock);
        push_bytes(t, "\x1b[201~", 6);
        spin_unlock(&t->lock);
        sched_wake(&t->rbuf);
    }
}

/* the terminal answering a question of the program (cursor position, device kind) */
void tty_reply(struct tty *t, const char *s, size_t n)
{
    spin_lock(&t->lock);
    push_bytes(t, s, n);
    spin_unlock(&t->lock);
    sched_wake(&t->rbuf);
}

long tty_read(struct tty *t, char *buf, size_t n)
{
    spin_lock(&t->lock);
    bool canon = t->raw || (t->lflag & TTY_ICANON);
    /* without line editing VMIN says how many bytes to wait for and VTIME for how long (tenths of a second) */
    size_t want = canon ? 1 : MIN((size_t)t->cc[TTY_VMIN], n);
    uint64_t deadline = !canon && t->cc[TTY_VTIME] ? uptime_ms() + (uint64_t)t->cc[TTY_VTIME] * 100 : 0;
    while (!t->eof && !t->closed && !t->interrupt) {
        size_t have = t->rhead - t->rtail;
        if (have >= MAX(want, 1)) break;
        if (!canon && !want && (!deadline || uptime_ms() >= deadline)) break;
        if (deadline && uptime_ms() >= deadline && (have || !want)) break;
        sched_wait(&t->rbuf, &t->lock, deadline ? 20 : 100);
    }
    size_t c = 0;
    while (c < n && t->rtail != t->rhead) {
        buf[c++] = t->rbuf[t->rtail++ % TTY_RBUF];
        if (canon && buf[c - 1] == '\n') break;
    }
    if (!c && t->eof) t->eof = false;
    spin_unlock(&t->lock);
    return (long)c;
}

bool tty_getkey(struct tty *t, struct gui_event *ev, int timeout_ms)
{
    uint64_t deadline = timeout_ms > 0 ? uptime_ms() + (uint64_t)timeout_ms : 0;
    spin_lock(&t->lock);
    while (t->khead == t->ktail) {
        if (t->closed || timeout_ms == 0) { spin_unlock(&t->lock); return false; }
        uint64_t now = uptime_ms();
        if (deadline && now >= deadline) { spin_unlock(&t->lock); return false; }
        sched_wait(&t->keys, &t->lock, deadline ? deadline - now : 200);
    }
    *ev = t->keys[t->ktail++ % TTY_KEYS];
    spin_unlock(&t->lock);
    return true;
}

void tty_close(struct tty *t)
{
    spin_lock(&t->lock);
    t->closed = true;
    spin_unlock(&t->lock);
    sched_wake(&t->keys);
    sched_wake(&t->rbuf);
}

void tty_get(struct tty *t)
{
    __atomic_add_fetch(&t->refs, 1, __ATOMIC_ACQ_REL);
}

void tty_put(struct tty *t)
{
    if (__atomic_sub_fetch(&t->refs, 1, __ATOMIC_ACQ_REL) == 0 && t->release)
        t->release(t->term);
}

/* ------------------------------------------------------------------------
 * clipboard
 * ---------------------------------------------------------------------- */

static spinlock_t clip_lock = SPINLOCK_INIT("clipboard");
static char *clip;

void clipboard_set(const char *s, size_t n)
{
    char *c = kmalloc(n + 1);
    if (!c) return;
    memcpy(c, s, n);
    c[n] = 0;
    spin_lock(&clip_lock);
    char *old = clip;
    clip = c;
    spin_unlock(&clip_lock);
    kfree(old);
}

char *clipboard_get(void)
{
    spin_lock(&clip_lock);
    char *r = clip ? strdup(clip) : NULL;
    spin_unlock(&clip_lock);
    return r;
}
