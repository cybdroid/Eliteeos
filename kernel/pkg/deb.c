/*
 * Software from Debian-style archives: reading the sources, downloading and checking the package lists and the
 * packages, unpacking them into the compatibility root, and remembering what was installed so that it can be
 * removed again. The lists themselves are handled in deb_index.c.
 */
#include <kernel.h>
#include <mm.h>
#include <vfs.h>
#include <net.h>
#include <crypto.h>
#include <sys.h>
#include <sched.h>
#include <deb.h>
#include <abi.h>
#include "deb_apps.h"
#include "deb_probe.h"

#define MAX_REPOS 8
#define CACHE_DIR "/var/cache/zenith/deb"
#define DB_DIR "/var/lib/zenith/deb"
#define SOURCES_FILE "/etc/zenith/sources.list"

/* Three locks, taken in this order. An installation holds the first one for minutes; the other two are only
 * held for moments, so that the store can keep searching meanwhile. */
static mutex_t deb_mtx = MUTEX_INIT("deb");         /* installing, removing, refreshing the lists */
static mutex_t idx_mtx = MUTEX_INIT("deb-index");   /* the package lists in memory */
static mutex_t db_mtx = MUTEX_INIT("deb-db");       /* the list of installed packages */
static struct deb_repo repos[MAX_REPOS];
static int nrepos;
static bool index_ready;

struct inst {
    char name[64];
    char version[40];
    int why;                        /* WHY_*: who wanted it here */
};
enum { WHY_USER, WHY_NEEDED, WHY_KEPT };   /* asked for; only needed by another package; part of the setup */
static struct inst *inst;
static int ninst, instcap;
static bool db_loaded;

/* ------------------------------------------------------------------------
 * job reporting (the same record the native package manager fills in)
 * ---------------------------------------------------------------------- */

static void stage(struct pkg_job *job, int percent, const char *fmt, ...)
{
    if (!job) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(job->stage, sizeof(job->stage), fmt, ap);
    va_end(ap);
    if (percent >= 0) job->percent = percent;
}

/* ------------------------------------------------------------------------
 * sources
 * ---------------------------------------------------------------------- */

static void load_repos(void)
{
    nrepos = 0;
    size_t n;
    char *t = vfs_read_file(SOURCES_FILE, &n);
    if (!t) return;
    for (char *line = t; line && *line && nrepos < MAX_REPOS;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *w[10];
        int nw = 0;
        for (char *p = line; *p && nw < 10;) {
            while (*p == ' ' || *p == '\t' || *p == '\r') p++;
            if (!*p || *p == '#') break;
            w[nw++] = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\r') p++;
            if (*p) *p++ = 0;
        }
        if (nw >= 5 && !strcmp(w[0], "deb")) {
            struct deb_repo *r = &repos[nrepos++];
            memset(r, 0, sizeof(*r));
            strlcpy(r->name, w[1], sizeof(r->name));
            strlcpy(r->url, w[2], sizeof(r->url));
            size_t l = strlen(r->url);
            while (l && r->url[l - 1] == '/') r->url[--l] = 0;
            strlcpy(r->suite, w[3], sizeof(r->suite));
            for (int i = 4; i < nw && r->ncomps < 4; i++) strlcpy(r->comps[r->ncomps++], w[i], sizeof(r->comps[0]));
        }
        line = next;
    }
    kfree(t);
    /* a mounted volume can bring its own archives: <volume>/zenith/sources.list */
    for (struct fs_mount *m = vfs_mounts(); m && nrepos < MAX_REPOS; m = m->next) {
        char path[96];
        snprintf(path, sizeof(path), "%s/zenith/sources.list", m->path);
        t = vfs_read_file(path, &n);
        if (!t) continue;
        for (char *line = t; line && *line && nrepos < MAX_REPOS;) {
            char *next = strchr(line, '\n');
            if (next) *next++ = 0;
            char *w[10];
            int nw = 0;
            for (char *p = line; *p && nw < 10;) {
                while (*p == ' ' || *p == '\t' || *p == '\r') p++;
                if (!*p || *p == '#') break;
                w[nw++] = p;
                while (*p && *p != ' ' && *p != '\t' && *p != '\r') p++;
                if (*p) *p++ = 0;
            }
            if (nw >= 5 && !strcmp(w[0], "deb")) {
                struct deb_repo *r = &repos[nrepos++];
                memset(r, 0, sizeof(*r));
                snprintf(r->name, sizeof(r->name), "vol-%s", w[1]);
                strlcpy(r->url, w[2], sizeof(r->url));
                size_t l = strlen(r->url);
                while (l && r->url[l - 1] == '/') r->url[--l] = 0;
                strlcpy(r->suite, w[3], sizeof(r->suite));
                for (int i = 4; i < nw && r->ncomps < 4; i++) strlcpy(r->comps[r->ncomps++], w[i], sizeof(r->comps[0]));
            }
            line = next;
        }
        kfree(t);
    }
}

int deb_repos(const struct deb_repo **out)
{
    if (!nrepos) load_repos();
    *out = repos;
    return nrepos;
}

/* ------------------------------------------------------------------------
 * the list of installed packages
 * ---------------------------------------------------------------------- */

static void db_load_locked(void)
{
    if (db_loaded) return;
    db_loaded = true;
    ninst = 0;
    size_t n;
    char *t = vfs_read_file(DB_DIR "/status", &n);
    if (!t) return;
    for (char *line = t; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *f1 = strchr(line, '\t');
        char *f2 = f1 ? strchr(f1 + 1, '\t') : NULL;
        if (f1 && f2) {
            *f1 = 0;
            *f2 = 0;
            if (ninst == instcap) {
                int ncap = instcap ? instcap * 2 : 64;
                struct inst *ni = krealloc(inst, (size_t)ncap * sizeof(*ni));
                if (!ni) break;
                inst = ni;
                instcap = ncap;
            }
            struct inst *e = &inst[ninst++];
            strlcpy(e->name, line, sizeof(e->name));
            strlcpy(e->version, f1 + 1, sizeof(e->version));
            e->why = f2[1] == '1' ? WHY_NEEDED : f2[1] == '2' ? WHY_KEPT : WHY_USER;
        }
        line = next;
    }
    kfree(t);
}

static void db_load(void)
{
    mutex_lock(&db_mtx);
    db_load_locked();
    mutex_unlock(&db_mtx);
}

static void db_save(void)
{
    sys_mkdir_p(DB_DIR);
    size_t cap = (size_t)ninst * 120 + 16;
    char *b = kmalloc(cap);
    if (!b) return;
    size_t o = 0;
    for (int i = 0; i < ninst; i++) o += (size_t)snprintf(b + o, cap - o, "%s\t%s\t%d\n", inst[i].name, inst[i].version, inst[i].why);
    vfs_write_file(DB_DIR "/status", b, o);
    kfree(b);
}

static struct inst *db_find(const char *name)
{
    db_load();
    for (int i = 0; i < ninst; i++) if (!strcmp(inst[i].name, name)) return &inst[i];
    return NULL;
}

/* db_find and the changes below are for the thread that holds deb_mtx; everybody else takes db_mtx */
static void db_set(const char *name, const char *version, int why)
{
    struct inst *e = db_find(name);
    mutex_lock(&db_mtx);
    if (!e) {
        if (ninst == instcap) {
            int ncap = instcap ? instcap * 2 : 64;
            struct inst *ni = krealloc(inst, (size_t)ncap * sizeof(*ni));
            if (!ni) { mutex_unlock(&db_mtx); return; }
            inst = ni;
            instcap = ncap;
        }
        e = &inst[ninst++];
        memset(e, 0, sizeof(*e));
        strlcpy(e->name, name, sizeof(e->name));
        e->why = why;
    } else if (why == WHY_USER || (why == WHY_KEPT && e->why == WHY_NEEDED)) {
        e->why = why;                                           /* a stronger reason to stay than before */
    }
    strlcpy(e->version, version, sizeof(e->version));
    mutex_unlock(&db_mtx);
}

static void db_del(const char *name)
{
    db_load();
    mutex_lock(&db_mtx);
    for (int i = 0; i < ninst; i++)
        if (!strcmp(inst[i].name, name)) { inst[i] = inst[--ninst]; break; }
    mutex_unlock(&db_mtx);
}

/* the names the system provides without a package: the base that a normal installation has already */
static bool assumed_name(const char *name)
{
    static const char *base[] = {
        /* what manages the system itself; programs that only want to run do not need it here */
        "dpkg", "debconf", "debconf-2.0", "base-files", "base-passwd", "login", "passwd", "adduser", "init-system-helpers",
        "lsb-base", "lsb-release", "ucf", "systemd", "systemd-sysv", "udev", "dbus", "dbus-bin", "dbus-daemon",
        "dbus-session-bus-common", "dbus-system-bus-common", "dbus-user-session", "dbus-x11", "ifupdown", "tzdata",
        "sysvinit-utils", "mount", "multiarch-support", NULL };
    for (int i = 0; base[i]; i++) if (!strcmp(name, base[i])) return true;
    /* the user can add more in /etc/zenith/compat.assume, one name per line */
    static char *extra;
    static bool tried;
    if (!tried) {
        tried = true;
        size_t n;
        extra = vfs_read_file("/etc/zenith/compat.assume", &n);
    }
    if (extra) {
        size_t nl = strlen(name);
        for (const char *p = extra; *p;) {
            const char *e = strchr(p, '\n');
            size_t l = e ? (size_t)(e - p) : strlen(p);
            if (l == nl && !strncmp(p, name, nl)) return true;
            p += l + (e ? 1 : 0);
            if (!e) break;
        }
    }
    return false;
}

static bool hook_installed(const char *name, char *version, size_t vn)
{
    db_load();
    mutex_lock(&db_mtx);
    bool found = false;
    for (int i = 0; i < ninst && !found; i++) {
        if (strcmp(inst[i].name, name)) continue;
        if (version) strlcpy(version, inst[i].version, vn);
        found = true;
    }
    mutex_unlock(&db_mtx);
    return found;
}

static const struct deb_hooks hooks = { hook_installed, assumed_name };

bool deb_is_installed(const char *name) { return hook_installed(name, NULL, 0); }

/* ------------------------------------------------------------------------
 * hashes
 * ---------------------------------------------------------------------- */

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static bool hex_to_bytes(const char *s, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int a = hexv(s[2 * i]), b = hexv(s[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)(a * 16 + b);
    }
    return true;
}

/* the SHA-256 of a file in the VFS */
static bool file_sha256(const char *path, uint8_t out[32], uint64_t *size)
{
    vnode_t *vn = vfs_open(path, false);
    if (!vn) return false;
    struct sha256 c;
    sha256_init(&c);
    uint8_t *buf = kmalloc(65536);
    uint64_t off = 0;
    bool ok = buf != NULL;
    while (ok) {
        long n = vfs_read(vn, off, buf, 65536);
        if (n < 0) { ok = false; break; }
        if (n == 0) break;
        sha256_update(&c, buf, (size_t)n);
        off += (uint64_t)n;
    }
    kfree(buf);
    vfs_close(vn);
    if (!ok) return false;
    sha256_final(&c, out);
    if (size) *size = off;
    return true;
}

/* ------------------------------------------------------------------------
 * streams out of files
 * ---------------------------------------------------------------------- */

struct vsrc {
    vnode_t *vn;
    uint64_t pos, end;
};

static long vsrc_read(void *ctx, void *buf, size_t n)
{
    struct vsrc *s = ctx;
    if (s->pos >= s->end) return 0;
    size_t c = (size_t)MIN((uint64_t)n, s->end - s->pos);
    long r = vfs_read(s->vn, s->pos, buf, c);
    if (r > 0) s->pos += (uint64_t)r;
    return r;
}

struct dec_src {
    struct decoder *d;
};

static long dec_src_read(void *ctx, void *buf, size_t n)
{
    struct dec_src *s = ctx;
    return decoder_read(s->d, buf, n);
}

/* ------------------------------------------------------------------------
 * the package lists
 * ---------------------------------------------------------------------- */

static void cache_name(const struct deb_repo *r, const char *comp, const char *ext, char *out, size_t n)
{
    snprintf(out, n, CACHE_DIR "/%s_%s.%s", r->name, comp, ext);
}

/* the entry for `path` in a Release file's SHA256 block: its size and hash */
static bool release_find(const char *rel, const char *path, uint64_t *size, uint8_t sha[32])
{
    const char *p = strstr(rel, "\nSHA256:");
    if (!p) return false;
    p += 8;
    size_t pl = strlen(path);
    while (*p) {
        const char *e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        if (*p != ' ') {
            if (*p == '\n') { p++; continue; }
            break;                                                  /* the next field */
        }
        char hash[72], rest[160];
        const char *q = p + 1;
        size_t hl = 0;
        while (q < e && *q != ' ' && hl < sizeof(hash) - 1) hash[hl++] = *q++;
        hash[hl] = 0;
        while (q < e && *q == ' ') q++;
        char sz[24];
        size_t sl = 0;
        while (q < e && *q != ' ' && sl < sizeof(sz) - 1) sz[sl++] = *q++;
        sz[sl] = 0;
        while (q < e && *q == ' ') q++;
        size_t rl = (size_t)MIN((size_t)(e - q), sizeof(rest) - 1);
        memcpy(rest, q, rl);
        rest[rl] = 0;
        if (rl == pl && !strcmp(rest, path) && hl == 64) {
            *size = (uint64_t)atoi(sz);
            return hex_to_bytes(hash, sha, 32);
        }
        p = *e ? e + 1 : e;
    }
    return false;
}

static void download_progress(void *ctx, uint64_t done, uint64_t total)
{
    struct pkg_job *job = ctx;
    UNUSED(done);
    UNUSED(total);
    if (job && job->cancel) { /* the downloader has no way to be stopped from here; the next step notices */ }
}

/* parse a cached Packages file into the table */
static int load_packages_file(const char *path, int repo)
{
    vnode_t *vn = vfs_open(path, false);
    if (!vn) return -1;
    struct vsrc vs = { vn, 0, ~0ull };
    struct dsrc raw = { vsrc_read, &vs };
    struct decoder *d = decoder_open(DEC_AUTO, &raw);
    int n = -1;
    if (d) {
        struct dec_src ds = { d };
        struct dsrc plain = { dec_src_read, &ds };
        n = deb_index_load(&plain, repo);
        if (decoder_error(d)[0]) klog("deb: %s: %s", path, decoder_error(d));
        decoder_close(d);
    }
    vfs_close(vn);
    return n;
}

/* read every cached list (what an earlier refresh left behind) */
static void load_cached_index(void)
{
    if (!nrepos) load_repos();
    deb_index_reset();
    for (int i = 0; i < nrepos; i++) {
        deb_index_set_repo_name(i, repos[i].name);
        repos[i].count = 0;
        for (int c = 0; c < repos[i].ncomps; c++) {
            static const char *exts[] = { "xz", "gz", "zst", "plain" };
            for (int e = 0; e < 4; e++) {
                char path[160];
                cache_name(&repos[i], repos[i].comps[c], exts[e], path, sizeof(path));
                if (!vfs_lookup(path)) continue;
                int n = load_packages_file(path, i);
                if (n >= 0) { repos[i].count += n; repos[i].ok = true; break; }
            }
        }
    }
    index_ready = true;
    klog("deb: %d package(s) from %d archive(s)", deb_index_count(), nrepos);
}

static void ensure_index(void)
{
    mutex_lock(&idx_mtx);
    if (!index_ready) load_cached_index();
    mutex_unlock(&idx_mtx);
}

int deb_update(struct pkg_job *job)
{
    mutex_lock(&deb_mtx);
    load_repos();
    sys_mkdir_p(CACHE_DIR);
    for (int i = 0; i < nrepos; i++) {
        struct deb_repo *r = &repos[i];
        r->ok = false;
        r->error[0] = 0;
        stage(job, 100 * i / MAX(1, nrepos), "Reading the package lists of %s", r->name);
        char url[300], rel_path[160], err[120] = "";
        snprintf(rel_path, sizeof(rel_path), CACHE_DIR "/%s.Release", r->name);
        snprintf(url, sizeof(url), "%s/dists/%s/Release", r->url, r->suite);
        if (net_http_download(url, rel_path, 4u << 20, download_progress, job, err, sizeof(err))) {
            strlcpy(r->error, err, sizeof(r->error));
            pkg_log(job, "%s: %s", r->name, err);
            continue;
        }
        size_t rn;
        char *rel = vfs_read_file(rel_path, &rn);
        if (!rel) { strlcpy(r->error, "the Release file could not be read", sizeof(r->error)); continue; }
        char *relp = kmalloc(rn + 2);
        if (relp) { relp[0] = '\n'; memcpy(relp + 1, rel, rn + 1); }
        kfree(rel);
        if (!relp) { strlcpy(r->error, "out of memory", sizeof(r->error)); continue; }
        int got_comps = 0;
        for (int c = 0; c < r->ncomps; c++) {
            static const char *exts[] = { "xz", "gz", "" };
            bool done = false;
            for (int e = 0; e < 3 && !done; e++) {
                char rp[120], dest[160], sub[64];
                snprintf(rp, sizeof(rp), "%s/binary-amd64/Packages%s%s", r->comps[c], exts[e][0] ? "." : "", exts[e]);
                uint64_t want_size;
                uint8_t want[32];
                if (!release_find(relp, rp, &want_size, want)) continue;
                cache_name(r, r->comps[c], exts[e][0] ? exts[e] : "plain", dest, sizeof(dest));
                snprintf(url, sizeof(url), "%s/dists/%s/%s", r->url, r->suite, rp);
                snprintf(sub, sizeof(sub), "%s %s", r->name, r->comps[c]);
                stage(job, 100 * i / MAX(1, nrepos), "Downloading the package list of %s (%s)", r->name, r->comps[c]);
                err[0] = 0;
                if (net_http_download(url, dest, 256u << 20, download_progress, job, err, sizeof(err))) {
                    strlcpy(r->error, err, sizeof(r->error));
                    pkg_log(job, "%s: %s", sub, err);
                    break;
                }
                uint8_t got[32];
                if (!file_sha256(dest, got, NULL) || memcmp(got, want, 32)) {
                    strlcpy(r->error, "a package list does not match the hash in the Release file", sizeof(r->error));
                    pkg_log(job, "%s: the hash does not match, the list is discarded", sub);
                    vfs_unlink(dest, false);
                    break;
                }
                got_comps++;
                done = true;
            }
        }
        kfree(relp);
        vfs_unlink(rel_path, false);
        r->ok = got_comps > 0;
        if (!r->ok && !r->error[0]) strlcpy(r->error, "the archive has no package list for this suite and component", sizeof(r->error));
    }
    mutex_lock(&idx_mtx);
    load_cached_index();
    mutex_unlock(&idx_mtx);
    int total = deb_index_count();
    for (int i = 0; i < nrepos; i++)
        if (repos[i].ok) pkg_log(job, "%s: %d package(s)", repos[i].name, repos[i].count);
        else if (repos[i].error[0]) pkg_log(job, "%s: %s", repos[i].name, repos[i].error);
    mutex_unlock(&deb_mtx);
    return total;
}

int deb_search_packages(const char *query, struct deb_brief *out, int max)
{
    ensure_index();
    mutex_lock(&idx_mtx);
    int n = deb_index_search(query, out, max, &hooks);
    mutex_unlock(&idx_mtx);
    return n;
}

bool deb_package_info(const char *name, struct deb_brief *out, char *depends, size_t dn)
{
    ensure_index();
    mutex_lock(&idx_mtx);
    bool ok = deb_index_lookup(name, out, depends, dn, &hooks);
    mutex_unlock(&idx_mtx);
    return ok;
}

bool deb_plan_for(const char *name, struct deb_plan *plan)
{
    ensure_index();
    mutex_lock(&idx_mtx);
    bool ok = deb_resolve(name, &hooks, plan);
    mutex_unlock(&idx_mtx);
    return ok;
}

static void ensure_index(void);
int deb_index_size(void) { ensure_index(); return deb_index_count(); }

/* ------------------------------------------------------------------------
 * unpacking
 * ---------------------------------------------------------------------- */

static void note_triggers(const char *rel);

struct extract {
    struct decoder *dec;
    vnode_t *list;                   /* the file list of the package, appended to */
    uint64_t list_off;
    uint64_t files, bytes;
    char err[160];
    bool keep_locales;
};

static bool read_exact(struct decoder *d, void *buf, size_t n)
{
    uint8_t *o = buf;
    size_t done = 0;
    while (done < n) {
        long r = decoder_read(d, o + done, n - done);
        if (r <= 0) return false;
        done += (size_t)r;
    }
    return true;
}

static bool skip_bytes(struct decoder *d, uint64_t n)
{
    uint8_t *buf = kmalloc(8192);
    if (!buf) return false;
    bool ok = true;
    while (n && ok) {
        size_t c = (size_t)MIN(n, 8192ull);
        ok = read_exact(d, buf, c);
        n -= c;
    }
    kfree(buf);
    return ok;
}

static uint64_t tar_octal(const char *s, int n)
{
    if ((uint8_t)s[0] & 0x80) {                                     /* base-256 for big sizes */
        uint64_t v = (uint8_t)s[0] & 0x7F;
        for (int i = 1; i < n; i++) v = (v << 8) | (uint8_t)s[i];
        return v;
    }
    uint64_t v = 0;
    for (int i = 0; i < n && s[i] >= '0' && s[i] <= '7'; i++) v = v * 8 + (uint64_t)(s[i] - '0');
    return v;
}

/* where a name from the archive lands; false if it must not be unpacked at all */
static bool target_path(const char *name, char *out, size_t n, bool keep_locales, bool *excluded)
{
    *excluded = false;
    while (name[0] == '.' && name[1] == '/') name += 2;
    while (*name == '/') name++;
    if (!*name || !strcmp(name, ".")) return false;
    for (const char *p = name; *p;) {
        const char *e = strchr(p, '/');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == 2 && p[0] == '.' && p[1] == '.') return false;       /* never leave the compatibility root */
        p += l + (e ? 1 : 0);
        if (!e) break;
    }
    static const char *skip[] = { "usr/share/doc/", "usr/share/man/", "usr/share/info/", "usr/share/lintian/", "usr/share/bug/",
                                  "usr/share/doc-base/", "usr/share/bash-completion/", "usr/share/gdb/", "var/lib/dpkg/", "var/cache/", NULL };
    for (int i = 0; skip[i]; i++) if (!strncmp(name, skip[i], strlen(skip[i]))) *excluded = true;
    if (!keep_locales && !strncmp(name, "usr/share/locale/", 17) && strlen(name) > 17) *excluded = true;
    snprintf(out, n, DEB_COMPAT_ROOT "/%s", name);
    size_t l = strlen(out);
    while (l > 1 && out[l - 1] == '/') out[--l] = 0;
    return true;
}

static void mkdir_parents(const char *path)
{
    char tmp[VFS_PATH_MAX];
    strlcpy(tmp, path, sizeof(tmp));
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        vfs_mkdir(tmp);
        *p = '/';
    }
}

static void list_add(struct extract *x, char kind, const char *rel)
{
    if (!x->list) return;
    char line[VFS_PATH_MAX + 4];
    int n = snprintf(line, sizeof(line), "%c %s\n", kind, rel);
    long w = vfs_write(x->list, x->list_off, line, (size_t)n);
    if (w > 0) x->list_off += (uint64_t)w;
}

/* reads a tar stream and writes what is in it below the compatibility root */
static bool extract_tar(struct extract *x, struct pkg_job *job)
{
    uint8_t *hdr = kmalloc(512);
    uint8_t *buf = kmalloc(65536);
    char *longname = kmalloc(VFS_PATH_MAX), *longlink = kmalloc(VFS_PATH_MAX);
    if (!hdr || !buf || !longname || !longlink) { strlcpy(x->err, "out of memory", sizeof(x->err)); goto fail; }
    longname[0] = longlink[0] = 0;
    for (;;) {
        if (job && job->cancel) { strlcpy(x->err, "cancelled", sizeof(x->err)); goto fail; }
        if (!read_exact(x->dec, hdr, 512)) {
            if (decoder_error(x->dec)[0]) { snprintf(x->err, sizeof(x->err), "%s", decoder_error(x->dec)); goto fail; }
            break;                                                      /* a stream that just ends */
        }
        bool zero = true;
        for (int i = 0; i < 512 && zero; i++) if (hdr[i]) zero = false;
        if (zero) {
            /* the end of the archive is two zero blocks; anything after is padding */
            while (decoder_read(x->dec, buf, 65536) > 0) { }
            break;
        }
        char name[VFS_PATH_MAX], linkname[VFS_PATH_MAX];
        char field[160];
        memcpy(field, hdr, 100);
        field[100] = 0;
        char prefix[160];
        memcpy(prefix, hdr + 345, 155);
        prefix[155] = 0;
        bool ustar = !memcmp(hdr + 257, "ustar", 5);
        if (ustar && prefix[0]) snprintf(name, sizeof(name), "%s/%s", prefix, field);
        else strlcpy(name, field, sizeof(name));
        memcpy(field, hdr + 157, 100);
        field[100] = 0;
        strlcpy(linkname, field, sizeof(linkname));
        uint64_t size = tar_octal((char *)hdr + 124, 12);
        char type = (char)hdr[156];
        uint64_t padded = (size + 511) & ~511ull;
        if (type == 'L' || type == 'K') {                               /* GNU long name / link target */
            if (size >= VFS_PATH_MAX) { strlcpy(x->err, "a name in the archive is too long", sizeof(x->err)); goto fail; }
            char *dst = type == 'L' ? longname : longlink;
            if (!read_exact(x->dec, dst, (size_t)size)) goto short_read;
            dst[size] = 0;
            if (!skip_bytes(x->dec, padded - size)) goto short_read;
            continue;
        }
        if (type == 'x' || type == 'g') {                               /* pax headers: path= and linkpath= */
            if (size > 65536) { if (!skip_bytes(x->dec, padded)) goto short_read; continue; }
            if (!read_exact(x->dec, buf, (size_t)size)) goto short_read;
            if (!skip_bytes(x->dec, padded - size)) goto short_read;
            if (type == 'x') {
                buf[size] = 0;
                for (char *p = (char *)buf; *p;) {
                    char *sp = strchr(p, ' ');
                    char *nl = strchr(p, '\n');
                    if (!sp || !nl || nl < sp) break;
                    if (!strncmp(sp + 1, "path=", 5)) { size_t l = (size_t)(nl - sp - 6); if (l < VFS_PATH_MAX) { memcpy(longname, sp + 6, l); longname[l] = 0; } }
                    else if (!strncmp(sp + 1, "linkpath=", 9)) { size_t l = (size_t)(nl - sp - 10); if (l < VFS_PATH_MAX) { memcpy(longlink, sp + 10, l); longlink[l] = 0; } }
                    p = nl + 1;
                }
            }
            continue;
        }
        if (longname[0]) { strlcpy(name, longname, sizeof(name)); longname[0] = 0; }
        if (longlink[0]) { strlcpy(linkname, longlink, sizeof(linkname)); longlink[0] = 0; }

        char path[VFS_PATH_MAX];
        bool excluded;
        if (!target_path(name, path, sizeof(path), x->keep_locales, &excluded)) {
            if (!skip_bytes(x->dec, padded)) goto short_read;
            continue;
        }
        const char *rel = path + strlen(DEB_COMPAT_ROOT) + 1;
        note_triggers(rel);
        if (excluded && type != '5') {
            if (!skip_bytes(x->dec, padded)) goto short_read;
            continue;
        }
        if (type == '5') {                                              /* a directory */
            if (!excluded) {
                mkdir_parents(path);
                vfs_mkdir(path);
                list_add(x, 'D', rel);
            }
        } else if (type == '2') {                                       /* a symbolic link */
            mkdir_parents(path);
            if (vfs_lookup_nofollow(path)) vfs_unlink(path, true);
            int r = vfs_symlink(linkname, path);
            if (r) { snprintf(x->err, sizeof(x->err), "cannot create the link %s (error %d)", rel, r); goto fail; }
            list_add(x, 'L', rel);
            x->files++;
        } else if (type == '1') {                                       /* a hard link: a copy of the earlier file */
            char src[VFS_PATH_MAX];
            bool ex2;
            if (target_path(linkname, src, sizeof(src), x->keep_locales, &ex2) && !ex2) {
                mkdir_parents(path);
                if (vfs_lookup_nofollow(path)) vfs_unlink(path, true);
                if (vfs_copy(src, path) == 0) { list_add(x, 'F', rel); x->files++; }
            }
        } else if (type == '0' || type == 0 || type == '7') {           /* a regular file */
            mkdir_parents(path);
            if (vfs_lookup_nofollow(path)) vfs_unlink(path, true);
            vnode_t *vn = vfs_open(path, true);
            if (!vn) { snprintf(x->err, sizeof(x->err), "cannot create %s", rel); goto fail; }
            uint64_t left = size, off = 0;
            bool werr = false;
            while (left) {
                size_t c = (size_t)MIN(left, 65536ull);
                if (!read_exact(x->dec, buf, c)) { vfs_close(vn); goto short_read; }
                if (!werr && vfs_write(vn, off, buf, c) != (long)c) werr = true;
                off += c;
                left -= c;
            }
            vfs_close(vn);
            if (werr) { snprintf(x->err, sizeof(x->err), "no room to write %s", rel); goto fail; }
            if (!skip_bytes(x->dec, padded - size)) goto short_read;
            list_add(x, 'F', rel);
            x->files++;
            x->bytes += size;
            continue;
        } else {
            /* devices, fifos: not unpacked */
        }
        if (padded && !skip_bytes(x->dec, padded)) goto short_read;
    }
    kfree(hdr); kfree(buf); kfree(longname); kfree(longlink);
    return true;
short_read:
    if (!x->err[0]) snprintf(x->err, sizeof(x->err), "the archive ends unexpectedly%s%s", decoder_error(x->dec)[0] ? ": " : "", decoder_error(x->dec));
fail:
    kfree(hdr); kfree(buf); kfree(longname); kfree(longlink);
    return false;
}

/* a .deb is an "ar" archive: debian-binary, control.tar.*, data.tar.* */
static bool extract_deb(const char *debpath, const char *pkg, struct pkg_job *job, uint64_t *files, char *err, size_t errn)
{
    vnode_t *vn = vfs_open(debpath, false);
    if (!vn) { snprintf(err, errn, "the downloaded file is gone"); return false; }
    uint8_t h[60];
    uint64_t pos = 8;
    char magic[8];
    bool ok = false;
    struct decoder *dec = NULL;
    vnode_t *list = NULL;
    if (vfs_read(vn, 0, magic, 8) != 8 || memcmp(magic, "!<arch>\n", 8)) { snprintf(err, errn, "that is not a .deb file"); goto out; }
    uint64_t data_off = 0, data_size = 0;
    char data_name[20] = "";
    while (vfs_read(vn, pos, h, 60) == 60) {
        char nm[17], sz[11];
        memcpy(nm, h, 16);
        nm[16] = 0;
        for (int i = 15; i >= 0 && (nm[i] == ' ' || nm[i] == '/'); i--) nm[i] = 0;
        memcpy(sz, h + 48, 10);
        sz[10] = 0;
        uint64_t size = (uint64_t)atoi(sz);
        if (!strncmp(nm, "data.tar", 8)) {
            data_off = pos + 60;
            data_size = size;
            strlcpy(data_name, nm, sizeof(data_name));
            break;
        }
        pos += 60 + size + (size & 1);
    }
    if (!data_off) { snprintf(err, errn, "the package has no data part"); goto out; }
    struct vsrc vs = { vn, data_off, data_off + data_size };
    struct dsrc raw = { vsrc_read, &vs };
    int kind = DEC_NONE;
    size_t nl = strlen(data_name);
    if (nl > 3 && !strcmp(data_name + nl - 3, ".xz")) kind = DEC_XZ;
    else if (nl > 4 && !strcmp(data_name + nl - 4, ".zst")) kind = DEC_ZSTD;
    else if (nl > 3 && !strcmp(data_name + nl - 3, ".gz")) kind = DEC_GZIP;
    else if (strcmp(data_name, "data.tar")) { snprintf(err, errn, "the package uses a compression this system cannot read (%s)", data_name); goto out; }
    if (kind != DEC_NONE) {
        dec = decoder_open(kind, &raw);
        if (!dec) { snprintf(err, errn, "out of memory"); goto out; }
    }
    sys_mkdir_p(DB_DIR);
    char lp[120];
    snprintf(lp, sizeof(lp), DB_DIR "/%s.list", pkg);
    vfs_unlink(lp, false);
    list = vfs_open(lp, true);
    struct extract x;
    memset(&x, 0, sizeof(x));
    x.dec = dec;
    x.list = list;
    if (!dec) { snprintf(err, errn, "uncompressed data parts are not supported"); goto out; }
    sys_mkdir_p(DEB_COMPAT_ROOT);
    ok = extract_tar(&x, job);
    if (!ok) strlcpy(err, x.err, errn);
    if (files) *files = x.files;
out:
    if (list) vfs_close(list);
    decoder_close(dec);
    vfs_close(vn);
    return ok;
}

/* ------------------------------------------------------------------------
 * work that has to follow an installation: caches that programs expect to find, made with the tools the
 * packages bring themselves (what maintainer scripts would do; those are not run)
 * ---------------------------------------------------------------------- */

static const struct {
    const char *files;          /* installing a file below this ... */
    const char *tool[2];        /* ... calls for this program (where it may be) */
    const char *arg;
} triggers[] = {
    { "/glib-2.0/schemas/", { "/usr/lib/x86_64-linux-gnu/glib-2.0/glib-compile-schemas", "/usr/bin/glib-compile-schemas" },
      "/usr/share/glib-2.0/schemas" },
    { "/gdk-pixbuf-2.0/", { "/usr/lib/x86_64-linux-gnu/gdk-pixbuf-2.0/gdk-pixbuf-query-loaders", NULL }, "--update-cache" },
    { "share/mime/", { "/usr/bin/update-mime-database", NULL }, "/usr/share/mime" },
    { "share/fonts/", { "/usr/bin/fc-cache", NULL }, "-s" },
};

static uint32_t pending_triggers;

static void note_triggers(const char *rel)
{
    for (unsigned i = 0; i < ARRAY_SIZE(triggers); i++)
        if (strstr(rel, triggers[i].files)) pending_triggers |= 1u << i;
}

static void run_triggers(struct pkg_job *job)
{
    for (unsigned i = 0; i < ARRAY_SIZE(triggers); i++) {
        if (!(pending_triggers & (1u << i))) continue;
        for (int k = 0; k < 2 && triggers[i].tool[k]; k++) {
            char path[VFS_PATH_MAX], arg[128];
            snprintf(path, sizeof(path), DEB_COMPAT_ROOT "%s", triggers[i].tool[k]);
            if (!vfs_lookup(path)) continue;
            strlcpy(arg, triggers[i].arg, sizeof(arg));
            char *argv[] = { path, arg, NULL };
            struct abi_proc ap;
            stage(job, 100, "Setting up (%s)", strrchr(path, '/') + 1);
            if (!abi_exec(path, 2, argv, NULL, "/", &ap)) {
                int code = abi_wait(&ap);
                if (code) klog("deb: %s ended with %d", path, code);
            }
            break;
        }
    }
    pending_triggers = 0;
}

/* ------------------------------------------------------------------------
 * remove
 * ---------------------------------------------------------------------- */

static void remove_files(const char *pkg)
{
    char lp[120];
    snprintf(lp, sizeof(lp), DB_DIR "/%s.list", pkg);
    size_t n;
    char *t = vfs_read_file(lp, &n);
    if (!t) return;
    /* files and links first; the folders afterwards, deepest first, and only if nothing else lives there */
    int ndirs = 0;
    for (char *p = t; *p;) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if (p[0] == 'F' || p[0] == 'L') {
            char path[VFS_PATH_MAX];
            snprintf(path, sizeof(path), DEB_COMPAT_ROOT "/%s", p + 2);
            vfs_unlink(path, false);
        } else if (p[0] == 'D') {
            ndirs++;
        }
        if (!e) break;
        p = e + 1;
    }
    if (ndirs) {
        char **dirs = kmalloc((size_t)ndirs * sizeof(char *));
        int k = 0;
        for (char *p = t; dirs && *p && k < ndirs;) {
            if (p[0] == 'D') dirs[k++] = p + 2;
            char *e = strchr(p, '\0');
            p = e + 1;
            if (p >= t + n) break;
        }
        for (int i = k - 1; i >= 0; i--) {
            char path[VFS_PATH_MAX];
            snprintf(path, sizeof(path), DEB_COMPAT_ROOT "/%s", dirs[i]);
            vfs_unlink(path, false);                                    /* refuses a folder that is not empty */
        }
        kfree(dirs);
    }
    kfree(t);
    vfs_unlink(lp, false);
}

/* ------------------------------------------------------------------------
 * install and remove
 * ---------------------------------------------------------------------- */

static bool already_here(const struct deb_step *s)
{
    struct inst *e = db_find(s->name);
    return e && deb_ver_cmp(e->version, s->version) >= 0;
}

static void job_fail(struct pkg_job *job, const char *fmt, ...)
{
    if (!job) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(job->error, sizeof(job->error), fmt, ap);
    va_end(ap);
    job->result = -1;
}

/* everything one installation has put in place, so that all of it can be taken away again */
struct txn { char (*names)[64]; int n, cap; };

static void txn_add(struct txn *t, const char *name)
{
    if (t->n == t->cap) {
        int cap = t->cap ? t->cap * 2 : 64;
        char (*g)[64] = kmalloc((size_t)cap * 64);
        if (!g) return;
        memcpy(g, t->names, (size_t)t->n * 64);
        kfree(t->names);
        t->names = g;
        t->cap = cap;
    }
    strlcpy(t->names[t->n++], name, 64);
}

static void txn_undo(struct txn *t, int from)
{
    for (int i = t->n - 1; i >= from; i--) {
        deb_apps_unregister(t->names[i]);
        remove_files(t->names[i]);
        db_del(t->names[i]);
    }
    t->n = from;
    db_save();
}

/* install one package and everything it needs; the caller holds the lock and has loaded the database */
static int install_locked(const char *name, struct pkg_job *job, struct txn *tx, int why)
{
    struct deb_plan plan;
    mutex_lock(&idx_mtx);
    bool planned = deb_resolve(name, &hooks, &plan);
    mutex_unlock(&idx_mtx);
    if (!planned) {
        job_fail(job, "%s", plan.error);
        pkg_log(job, "%s", plan.error);
        deb_plan_free(&plan);
        return -1;
    }
    int todo = 0;
    for (int i = 0; i < plan.n; i++) if (!already_here(&plan.steps[i])) todo++;
    pkg_log(job, "%d package(s) to install, %.1f MB to download", todo, (double)plan.download / 1048576.0);
    int before = tx->n, rc = 0;
    int step = 0;
    sys_mkdir_p(CACHE_DIR);
    for (int i = 0; i < plan.n && rc == 0; i++) {
        struct deb_step *s = &plan.steps[i];
        if (already_here(s)) continue;
        if (job && job->cancel) { job_fail(job, "cancelled"); rc = -1; break; }
        int base = 100 * step / MAX(1, todo), span = 100 / MAX(1, todo);
        step++;
        char file[200];
        uint8_t want[32];
        mutex_lock(&idx_mtx);
        bool have_hash = deb_index_filename(s->index, file, sizeof(file), want);
        mutex_unlock(&idx_mtx);
        const struct deb_repo *r = NULL;
        for (int k = 0; k < nrepos; k++) if (!strcmp(repos[k].name, s->repo)) r = &repos[k];
        if (!r) { job_fail(job, "the archive of %s is not configured any more", s->name); rc = -1; break; }
        char url[400], dest[160], err[160] = "";
        snprintf(url, sizeof(url), "%s/%s", r->url, file);
        snprintf(dest, sizeof(dest), CACHE_DIR "/%s_%u.deb", s->name, s->index);
        stage(job, base, "Downloading %s (%s)", s->name, s->version);
        if (net_http_download(url, dest, 600u << 20, download_progress, job, err, sizeof(err))) {
            job_fail(job, "%s: %s", s->name, err);
            pkg_log(job, "%s: %s", s->name, err);
            rc = -1;
            break;
        }
        if (have_hash) {
            uint8_t got[32];
            if (!file_sha256(dest, got, NULL) || memcmp(got, want, 32)) {
                job_fail(job, "%s was damaged on the way (its hash does not match the package list)", s->name);
                pkg_log(job, "%s: wrong hash, the download is discarded", s->name);
                vfs_unlink(dest, false);
                rc = -1;
                break;
            }
        }
        stage(job, base + span / 2, "Installing %s", s->name);
        uint64_t files = 0;
        if (!extract_deb(dest, s->name, job, &files, err, sizeof(err))) {
            job_fail(job, "%s: %s", s->name, err);
            pkg_log(job, "%s: %s", s->name, err);
            remove_files(s->name);
            vfs_unlink(dest, false);
            rc = -1;
            break;
        }
        vfs_unlink(dest, false);                                        /* the unpacked files are what counts now */
        db_set(s->name, s->version, !strcmp(s->name, name) ? why : WHY_NEEDED);
        db_save();
        txn_add(tx, s->name);
        pkg_log(job, "%s %s: %lu file(s)", s->name, s->version, (unsigned long)files);
    }
    if (rc != 0) {
        /* all or nothing: take everything this install put in place away again */
        pkg_log(job, "Undoing the installation ...");
        txn_undo(tx, before);
    }
    deb_plan_free(&plan);
    return rc;
}

/* What every program from these archives takes for granted: the C library, a POSIX shell and the basic
 * commands. The archives mark them "essential", so packages do not list them as dependencies. */
static const char *base_set[] = { "libc6", "libc-bin", "dash", "bash", "coreutils", "sed", "grep", "debianutils",
                                  "findutils", "tar", "gzip", "ncurses-base" };

/* What archives only "recommend" but programs visibly miss without: installed along with the first */
static const char *companions[][2] = {
    { "libgtk-3-0t64", "librsvg2-common" }, { "libgtk-4-1", "librsvg2-common" },       /* icons drawn from SVG */
    { "libfontconfig1", "fonts-dejavu-core" },                                        /* some font to draw text with */
};

/* Ubuntu ships some programs only as a stub that asks the "snap" service of that system to fetch the real
 * thing. Installing the stub would give the user nothing, so say so before downloading anything. */
static bool needs_snap(const char *name)
{
    struct deb_plan plan;
    bool snap = false;
    if (deb_plan_for(name, &plan))
        for (int i = 0; i < plan.n; i++)
            if (!strcmp(plan.steps[i].name, "snapd")) snap = true;
    deb_plan_free(&plan);
    return snap;
}

/* After unpacking: are all libraries there that the programs need? Packages usually say so themselves; when
 * one does not, look for the package that ships the missing library and add it. */
static int check_runs(struct pkg_job *job, struct txn *tx, char *err, size_t errn)
{
    struct probe *pr = kmalloc(sizeof(*pr));
    const char **names = NULL;
    int rc = 0;
    if (!pr) return 0;
    for (int round = 0; round < 4; round++) {
        kfree(names);
        names = kmalloc((size_t)(tx->n + 1) * sizeof(*names));
        if (!names) break;
        for (int i = 0; i < tx->n; i++) names[i] = tx->names[i];
        stage(job, 100, "Checking that the program can run");
        deb_probe(names, tx->n, pr);
        if (!pr->nmissing) { rc = 0; goto out; }
        int added = 0;
        for (int i = 0; i < pr->nmissing; i++) {
            char cand[4][64];
            int n = deb_packages_for_library(pr->missing[i], cand, 4);
            for (int k = 0; k < n; k++) {
                if (db_find(cand[k]) || !deb_package_info(cand[k], NULL, NULL, 0)) continue;
                pkg_log(job, "%s is missing, adding %s", pr->missing[i], cand[k]);
                if (!install_locked(cand[k], job, tx, WHY_KEPT)) added++;
                if (job) job->error[0] = 0, job->result = 0;
                break;
            }
        }
        rc = -1;
        if (!added) break;
    }
    if (rc) snprintf(err, errn, "it does not work here: nobody offers %s%s", pr->missing[0], pr->nmissing > 1 ? " and more" : "");
out:
    kfree(names);
    kfree(pr);
    return rc;
}

int deb_install(const char *name, struct pkg_job *job)
{
    ensure_index();
    mutex_lock(&deb_mtx);
    db_load();
    int rc = 0;
    struct txn base = { 0 }, tx = { 0 };
    if (compat_prepare()) {
        job_fail(job, "cannot set up the folder for programs (" DEB_COMPAT_ROOT ")");
        rc = -1;
    }
    for (unsigned i = 0; !rc && i < ARRAY_SIZE(base_set); i++) {
        if (db_find(base_set[i])) continue;
        pkg_log(job, "Setting up the base programs (%s)", base_set[i]);
        rc = install_locked(base_set[i], job, &base, WHY_KEPT);     /* stays, whatever becomes of the program */
    }
    if (!rc && needs_snap(name)) {
        job_fail(job, "this archive only has a placeholder for %s (it wants the \"snap\" service of that system); "
                      "add a source that ships the program itself", name);
        rc = -1;
    }
    if (!rc) rc = install_locked(name, job, &tx, WHY_USER);
    for (unsigned i = 0; !rc && i < ARRAY_SIZE(companions); i++) {
        if (!db_find(companions[i][0]) || db_find(companions[i][1])) continue;
        if (install_locked(companions[i][1], job, &tx, WHY_KEPT)) {
            pkg_log(job, "%s is not available, continuing without it", companions[i][1]);
            if (job) job->error[0] = 0, job->result = 0;
        }
    }
    if (!rc) {
        char err[160];
        if (check_runs(job, &tx, err, sizeof(err))) {
            job_fail(job, "%s", err);
            pkg_log(job, "%s", err);
            pkg_log(job, "Undoing the installation ...");
            txn_undo(&tx, 0);
            rc = -1;
        }
    }
    if (!rc) {
        run_triggers(job);
        for (int i = 0; i < tx.n; i++) deb_apps_register(tx.names[i]);
        /* asked for by name, even if it had been here as something another program needed */
        struct inst *e = db_find(name);
        if (e) { e->why = WHY_USER; db_save(); }
        stage(job, 100, "Done");
        if (job) job->result = 0;
    }
    pending_triggers = 0;
    kfree(base.names);
    kfree(tx.names);
    mutex_unlock(&deb_mtx);
    return rc;
}

/* auto-installed packages that nothing still needs */
static int orphans(char names[][64], int max)
{
    int n = 0;
    uint8_t *keep = kzalloc((size_t)ninst + 1);
    if (!keep) return 0;
    /* everything reachable from a package somebody asked for stays */
    bool changed = true;
    for (int i = 0; i < ninst; i++) if (inst[i].why != WHY_NEEDED) keep[i] = 1;
    while (changed) {
        changed = false;
        for (int i = 0; i < ninst; i++) {
            if (!keep[i]) continue;
            for (int k = 0; k < ninst; k++) {
                if (keep[k] || i == k) continue;
                if (deb_depends_on(inst[i].name, inst[k].name)) { keep[k] = 2; changed = true; }
            }
        }
        for (int i = 0; i < ninst; i++) if (keep[i] == 2) keep[i] = 1;
    }
    for (int i = 0; i < ninst && n < max; i++) if (!keep[i]) strlcpy(names[n++], inst[i].name, 64);
    kfree(keep);
    return n;
}

int deb_remove(const char *name, struct pkg_job *job)
{
    ensure_index();
    mutex_lock(&deb_mtx);
    db_load();
    if (!db_find(name)) {
        job_fail(job, "%s is not installed", name);
        mutex_unlock(&deb_mtx);
        return -1;
    }
    stage(job, 10, "Removing %s", name);
    deb_apps_unregister(name);
    remove_files(name);
    db_del(name);
    int removed = 1;
    /* what only this package needed goes with it */
    char (*orph)[64] = kmalloc(64 * 64);
    if (orph) {
        for (;;) {
            int n = orphans(orph, 64);
            if (!n) break;
            for (int i = 0; i < n; i++) {
                stage(job, 50, "Removing %s (no longer needed)", orph[i]);
                deb_apps_unregister(orph[i]);
                remove_files(orph[i]);
                db_del(orph[i]);
                removed++;
            }
        }
        kfree(orph);
    }
    db_save();
    pkg_log(job, "%d package(s) removed", removed);
    stage(job, 100, "Done");
    if (job) job->result = 0;
    mutex_unlock(&deb_mtx);
    return 0;
}

static int list_installed(struct deb_brief *out, int max, bool apps_only)
{
    db_load();
    mutex_lock(&db_mtx);
    int n = 0;
    for (int i = 0; i < ninst && n < max; i++) {
        if (apps_only && inst[i].why != WHY_USER) continue;
        memset(&out[n], 0, sizeof(out[n]));
        strlcpy(out[n].name, inst[i].name, sizeof(out[n].name));
        strlcpy(out[n].version, inst[i].version, sizeof(out[n].version));
        strlcpy(out[n].installed_version, inst[i].version, sizeof(out[n].installed_version));
        out[n].installed = true;
        n++;
    }
    mutex_unlock(&db_mtx);
    return n;
}

int deb_installed_list(struct deb_brief *out, int max) { return list_installed(out, max, false); }
int deb_installed_apps(struct deb_brief *out, int max) { return list_installed(out, max, true); }
