/*
 * Pseudo terminals: /dev/ptmx hands out a new pair, the program that opened it
 * (a terminal emulator, ssh, script ...) holds the "master" side, and the
 * programs on it see an ordinary terminal at /dev/pts/N. The line editing,
 * echo and signal keys between the two sides happen here.
 */
#include <kernel.h>
#include <mm.h>
#include <vfs.h>
#include <sched.h>
#include <tty.h>
#include <umm.h>
#include <abierr.h>
#include "sv.h"
#include "svcalls.h"

#define PTY_OUT   (64 * 1024)
#define PTY_MAX   64
#define O_NONBLOCK 04000
#define O_CLOEXEC 02000000

struct pty {
    struct tty tty;                 /* must be first: the terminal as the programs on it see it */
    int index;
    spinlock_t lock;                /* out, hung_up, slaves */
    uint8_t *out;                   /* what the programs wrote, waiting for the master */
    size_t head, count;
    int slaves;                     /* open descriptions of /dev/pts/N */
    bool had_slave, hung_up;        /* hung_up: the master is closed */
};

static struct pty *table[PTY_MAX];
static spinlock_t table_lock = SPINLOCK_INIT("ptys");

static const struct sfile_ops master_ops, slave_ops;
static void pty_out(void *term, const char *s, size_t n);

static void dev_path(int index, char *out, size_t n) { snprintf(out, n, "/dev/pts/%d", index); }

static void wake_all(struct pty *p)
{
    sched_wake(&p->count);          /* the master reading */
    sched_wake(&p->head);           /* programs waiting for room to write */
    sched_wake(&p->tty.rbuf);       /* programs reading */
    sv_poll_wake();
}

/* the terminal's way out: everything goes to the master */
static void pty_out(void *term, const char *s, size_t n)
{
    struct pty *p = term;
    spin_lock(&p->lock);
    for (size_t i = 0; i < n && p->count < PTY_OUT; i++) p->out[(p->head + p->count++) % PTY_OUT] = (uint8_t)s[i];
    spin_unlock(&p->lock);
    sched_wake(&p->count);
    sv_poll_wake();
}

/* the last user of the terminal is gone */
static void pty_release(void *term)
{
    struct pty *p = term;
    spin_lock(&table_lock);
    table[p->index] = NULL;
    spin_unlock(&table_lock);
    char path[24];
    dev_path(p->index, path, sizeof(path));
    vfs_unlink(path, false);
    kfree(p->out);
    kfree(p);
}

/* ---- from the master to the programs: the line discipline -------------- */

static void give(struct tty *t, const char *s, size_t n)
{
    spin_lock(&t->lock);
    for (size_t i = 0; i < n && t->rhead - t->rtail < TTY_RBUF; i++) t->rbuf[t->rhead++ % TTY_RBUF] = s[i];
    spin_unlock(&t->lock);
    sched_wake(&t->rbuf);
    sv_poll_wake();
}

static void echo_char(struct tty *t, uint8_t c)
{
    if (c == '\n') tty_write(t, "\n", 1);
    else if (c < 32 && c != '\t' && (t->lflag & TTY_ECHOCTL)) {
        char s[2] = { '^', (char)(c + 64) };
        tty_write_raw(t, s, 2);
    } else tty_write_raw(t, (char *)&c, 1);
}

static void erase_one(struct tty *t)
{
    if (!t->linelen) return;
    bool control = (uint8_t)t->line[t->linelen - 1] < 32;
    t->linelen -= (size_t)utf8_prev_len(t->line, t->line + t->linelen);
    if (t->lflag & TTY_ECHO) tty_write_raw(t, control ? "\b\b  \b\b" : "\b \b", control ? 6 : 3);
}

static void input_byte(struct tty *t, uint8_t c)
{
    if (c == '\r') {
        if (t->iflag & 0x80) return;                                    /* IGNCR */
        if (t->iflag & TTY_ICRNL) c = '\n';
    } else if (c == '\n' && (t->iflag & 0x40)) {                        /* INLCR */
        c = '\r';
    }
    if (t->lflag & TTY_ISIG) {
        int sig = c && c == t->cc[TTY_VINTR] ? SIGINT : c && c == t->cc[TTY_VQUIT] ? SIGQUIT : c && c == t->cc[10] ? SIGTSTP : 0;
        if (sig) {
            if (t->lflag & TTY_ECHO) echo_char(t, c);
            t->linelen = 0;
            if (t->fg_pid) sv_signal_pgrp(t->fg_pid, sig);
            return;
        }
    }
    if (!(t->lflag & TTY_ICANON)) {
        give(t, (char *)&c, 1);
        if (t->lflag & TTY_ECHO) echo_char(t, c);
        return;
    }
    if (c && (c == t->cc[TTY_VERASE] || c == '\b')) {
        erase_one(t);
    } else if (c && c == t->cc[TTY_VKILL]) {
        while (t->linelen) erase_one(t);
    } else if (c && c == t->cc[TTY_VEOF]) {                             /* ends the line without a newline */
        if (t->linelen) give(t, t->line, t->linelen);
        else { t->eof = true; sched_wake(&t->rbuf); sv_poll_wake(); }
        t->linelen = 0;
    } else if (c == '\n') {
        if (t->linelen < sizeof(t->line)) t->line[t->linelen++] = '\n';
        give(t, t->line, t->linelen);
        t->linelen = 0;
        if (t->lflag & (TTY_ECHO | 0x40)) tty_write(t, "\n", 1);        /* ECHONL */
    } else if (t->linelen + 1 < sizeof(t->line)) {
        t->line[t->linelen++] = (char)c;
        if (t->lflag & TTY_ECHO) echo_char(t, c);
    }
}

/* ---- the master side -------------------------------------------------- */

static long master_read(struct sfile *f, void *buf, size_t n, uint64_t *off)
{
    UNUSED(off);
    struct pty *p = f->priv;
    spin_lock(&p->lock);
    while (!p->count) {
        if (p->had_slave && !p->slaves) { spin_unlock(&p->lock); return -ERR_IO; }   /* everything on it has ended */
        if (f->flags & O_NONBLOCK) { spin_unlock(&p->lock); return -ERR_AGAIN; }
        int w = sv_wait_chan(&p->count, &p->lock, 100);
        if (w < 0) { spin_unlock(&p->lock); return w; }
    }
    size_t c = MIN(n, p->count);
    for (size_t i = 0; i < c; i++) ((uint8_t *)buf)[i] = p->out[(p->head + i) % PTY_OUT];
    p->head = (p->head + c) % PTY_OUT;
    p->count -= c;
    spin_unlock(&p->lock);
    sched_wake(&p->head);
    sv_poll_wake();
    return (long)c;
}

static long master_write(struct sfile *f, const void *buf, size_t n, uint64_t *off)
{
    UNUSED(off);
    struct pty *p = f->priv;
    for (size_t i = 0; i < n; i++) input_byte(&p->tty, ((const uint8_t *)buf)[i]);
    return (long)n;
}

static uint32_t master_poll(struct sfile *f, uint32_t ev)
{
    struct pty *p = f->priv;
    uint32_t r = ev & 4;
    spin_lock(&p->lock);
    if (p->count) r |= ev & 1;
    if (p->had_slave && !p->slaves) r |= 0x10;                          /* POLLHUP */
    spin_unlock(&p->lock);
    return r;
}

static long set_size(struct tty *t, uint64_t arg)
{
    uint16_t ws[4];
    if (copy_from_user(ws, arg, sizeof(ws))) return -ERR_FAULT;
    bool changed = t->rows != ws[0] || t->cols != ws[1];
    t->rows = ws[0];
    t->cols = ws[1];
    if (changed && t->fg_pid) sv_signal_pgrp(t->fg_pid, SIGWINCH);
    return 0;
}

static struct sfile *open_slave(struct pty *p, int flags);

static long master_ioctl(struct sfile *f, unsigned long cmd, uint64_t arg)
{
    struct pty *p = f->priv;
    switch (cmd) {
    case 0x80045430: {                                                  /* TIOCGPTN */
        uint32_t i = (uint32_t)p->index;
        return copy_to_user(arg, &i, 4) ? -ERR_FAULT : 0;
    }
    case 0x40045431: return 0;                                          /* TIOCSPTLCK: there is nothing to unlock */
    case 0x5441: {                                                      /* TIOCGPTPEER */
        struct sfile *s = open_slave(p, (int)arg);
        if (!s) return -ERR_NOMEM;
        struct sv_group *g = sv_curgrp();
        int fd = sv_fd_alloc(g, s, 0, (int)arg & O_CLOEXEC);
        if (fd < 0) sfile_put(s);
        return fd;
    }
    case 0x5414: return set_size(&p->tty, arg);                         /* TIOCSWINSZ */
    case 0x5420: {                                                      /* TIOCPKT: only "off" */
        int on;
        if (copy_from_user(&on, arg, 4)) return -ERR_FAULT;
        return on ? -ERR_INVAL : 0;
    }
    case 0x541B: {                                                      /* FIONREAD */
        int v = (int)p->count;
        return copy_to_user(arg, &v, 4) ? -ERR_FAULT : 0;
    }
    default: return sv_tty_ioctl(&p->tty, cmd, arg);
    }
}

static void master_close(struct sfile *f)
{
    struct pty *p = f->priv;
    spin_lock(&p->lock);
    p->hung_up = true;
    spin_unlock(&p->lock);
    p->tty.closed = true;
    if (p->tty.fg_pid) sv_signal_pgrp(p->tty.fg_pid, SIGHUP);
    wake_all(p);
    tty_put(&p->tty);
}

static int chardev_stat(struct sfile *f, struct vfs_stat *st, uint32_t *mode, uint64_t *ino)
{
    /* the same numbers as stat() of the path gives, which is how ttyname() finds the name */
    vnode_t *vn = vfs_lookup(f->path);
    memset(st, 0, sizeof(*st));
    st->type = VN_DEV;
    *mode = 0020620;                                                    /* S_IFCHR */
    *ino = vn ? (uint64_t)(uintptr_t)vn >> 4 : (uint64_t)(uintptr_t)f->priv >> 4;
    return 0;
}

static const struct sfile_ops master_ops = {
    .read = master_read, .write = master_write, .ioctl = master_ioctl, .poll = master_poll, .close = master_close,
    .stat = chardev_stat, .name = "ptmx",
};

/* ---- the side the programs see ---------------------------------------- */

static struct pty *pty_of(struct sfile *f) { return (struct pty *)((struct tty_priv *)f->priv)->tty; }

static long slave_read(struct sfile *f, void *buf, size_t n, uint64_t *off)
{
    UNUSED(off);
    struct tty *t = &pty_of(f)->tty;
    spin_lock(&t->lock);
    bool canon = t->lflag & TTY_ICANON;
    /* without line editing VMIN says how many bytes to wait for and VTIME for how long (tenths of a second) */
    size_t want = canon ? 1 : MIN((size_t)t->cc[TTY_VMIN], n);
    uint64_t deadline = !canon && t->cc[TTY_VTIME] ? uptime_ms() + (uint64_t)t->cc[TTY_VTIME] * 100 : 0;
    while (!t->eof && !t->closed) {
        size_t have = t->rhead - t->rtail;
        if (have >= MAX(want, 1)) break;
        if (!canon && !want && (!deadline || uptime_ms() >= deadline)) break;
        if (deadline && uptime_ms() >= deadline && (have || !want)) break;
        if (f->flags & O_NONBLOCK) {
            if (have) break;
            spin_unlock(&t->lock);
            return -ERR_AGAIN;
        }
        int w = sv_wait_chan(&t->rbuf, &t->lock, deadline ? 20 : 100);
        if (w < 0) { spin_unlock(&t->lock); return w; }
    }
    size_t c = 0;
    while (c < n && t->rtail != t->rhead) {
        char ch = t->rbuf[t->rtail++ % TTY_RBUF];
        ((char *)buf)[c++] = ch;
        if (canon && ch == '\n') break;
    }
    if (!c && t->eof) t->eof = false;
    spin_unlock(&t->lock);
    return (long)c;
}

static long slave_write(struct sfile *f, const void *buf, size_t n, uint64_t *off)
{
    UNUSED(off);
    struct pty *p = pty_of(f);
    struct tty *t = &p->tty;
    size_t done = 0;
    bool crlf = (t->oflag & (TTY_OPOST | TTY_ONLCR)) == (TTY_OPOST | TTY_ONLCR);
    while (done < n) {
        spin_lock(&p->lock);
        while (!p->hung_up && PTY_OUT - p->count < 512) {
            if (f->flags & O_NONBLOCK) { spin_unlock(&p->lock); return done ? (long)done : -ERR_AGAIN; }
            int w = sv_wait_chan(&p->head, &p->lock, 100);
            if (w < 0) { spin_unlock(&p->lock); return done ? (long)done : w; }
        }
        bool gone = p->hung_up;
        size_t room = (PTY_OUT - p->count) / 2;                         /* a newline may become two bytes */
        spin_unlock(&p->lock);
        if (gone) return done ? (long)done : -ERR_IO;
        size_t c = MIN(n - done, room);
        if (crlf) tty_write(t, (const char *)buf + done, c);
        else tty_write_raw(t, (const char *)buf + done, c);
        done += c;
    }
    return (long)done;
}

static uint32_t slave_poll(struct sfile *f, uint32_t ev)
{
    struct pty *p = pty_of(f);
    uint32_t r = 0;
    spin_lock(&p->lock);
    if (p->count < PTY_OUT) r |= ev & 4;
    if (p->hung_up) r |= 0x10;
    spin_unlock(&p->lock);
    spin_lock(&p->tty.lock);
    if (p->tty.rhead != p->tty.rtail || p->tty.eof || p->tty.closed) r |= ev & 1;
    spin_unlock(&p->tty.lock);
    return r;
}

static long slave_ioctl(struct sfile *f, unsigned long cmd, uint64_t arg)
{
    struct pty *p = pty_of(f);
    if (cmd == 0x5414) return set_size(&p->tty, arg);
    return sv_tty_ioctl(&p->tty, cmd, arg);
}

static void slave_close(struct sfile *f)
{
    struct tty_priv *tp = f->priv;
    struct pty *p = pty_of(f);
    spin_lock(&p->lock);
    p->slaves--;
    spin_unlock(&p->lock);
    wake_all(p);
    kfree(tp);
    tty_put(&p->tty);
}

static const struct sfile_ops slave_ops = {
    .read = slave_read, .write = slave_write, .ioctl = slave_ioctl, .poll = slave_poll, .close = slave_close,
    .stat = chardev_stat, .name = "pts",
};

static struct sfile *open_slave(struct pty *p, int flags)
{
    struct sfile *f = sfile_new(&slave_ops, flags);
    struct tty_priv *tp = kzalloc(sizeof(*tp));
    if (!f || !tp) { kfree(tp); if (f) { f->ops = &null_ops; sfile_put(f); } return NULL; }
    tp->tty = &p->tty;
    tty_get(&p->tty);
    f->priv = tp;
    dev_path(p->index, f->path, sizeof(f->path));
    spin_lock(&p->lock);
    p->slaves++;
    p->had_slave = true;
    spin_unlock(&p->lock);
    return f;
}

bool sv_tty_is_pty(const struct tty *t) { return t->out == pty_out; }

struct sfile *sv_pty_reopen(struct tty *t, int flags) { return open_slave((struct pty *)t, flags); }

/* ---- opening by name -------------------------------------------------- */

static long ptmx_read(vnode_t *vn, void *b, size_t n, uint64_t off) { UNUSED(vn); UNUSED(b); UNUSED(n); UNUSED(off); return 0; }
static long ptmx_write(vnode_t *vn, const void *b, size_t n, uint64_t off) { UNUSED(vn); UNUSED(b); UNUSED(off); return (long)n; }

struct sfile *sv_pty_open_master(int flags, int *err)
{
    struct pty *p = kzalloc(sizeof(*p));
    if (p) p->out = kmalloc(PTY_OUT);
    struct sfile *f = p && p->out ? sfile_new(&master_ops, flags) : NULL;
    if (!f) { if (p) kfree(p->out); kfree(p); *err = -ERR_NOMEM; return NULL; }
    tty_init(&p->tty, pty_out, p);
    p->tty.raw = false;
    p->tty.release = pty_release;
    p->tty.cols = 80;
    p->tty.rows = 24;
    spin_init(&p->lock, "pty");
    p->index = -1;
    spin_lock(&table_lock);
    for (int i = 0; i < PTY_MAX && p->index < 0; i++)
        if (!table[i]) { table[i] = p; p->index = i; }
    spin_unlock(&table_lock);
    if (p->index < 0) {
        f->ops = &null_ops;
        sfile_put(f);
        kfree(p->out);
        kfree(p);
        *err = -ERR_NOSPC;
        return NULL;
    }
    char path[24];
    dev_path(p->index, path, sizeof(path));
    vfs_register_dev(path, ptmx_read, ptmx_write, NULL);
    f->priv = p;
    strlcpy(f->path, "/dev/ptmx", sizeof(f->path));
    return f;
}

struct sfile *sv_pty_open_slave(int index, int flags, int *err)
{
    spin_lock(&table_lock);
    struct pty *p = index >= 0 && index < PTY_MAX ? table[index] : NULL;
    if (p) tty_get(&p->tty);
    spin_unlock(&table_lock);
    if (!p || p->hung_up) { if (p) tty_put(&p->tty); *err = -ERR_NOENT; return NULL; }
    struct sfile *f = open_slave(p, flags);
    tty_put(&p->tty);
    if (!f) *err = -ERR_NOMEM;
    return f;
}

void sv_pty_init(void)
{
    vfs_mkdir("/dev/pts");
    vfs_register_dev("/dev/ptmx", ptmx_read, ptmx_write, NULL);
}
