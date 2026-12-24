/*
 * Will a freshly installed program run? Follow the shared libraries its
 * executables need (and the libraries those need) through the compatibility
 * root, the way the program loader will, and report what is missing. Modules a
 * program only loads when it wants to (plug-ins) are left alone.
 */
#include <kernel.h>
#include <mm.h>
#include <vfs.h>
#include <deb.h>
#include "deb_probe.h"

#define MAX_QUEUE 512
#define DYN_MAX   (64 * 1024)

struct elf_hdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf_phdr { uint32_t type, flags; uint64_t offset, vaddr, paddr, filesz, memsz, align; };
struct elf_dyn { int64_t tag; uint64_t val; };

struct walk {
    char (*seen)[64];                   /* library names already dealt with */
    int nseen;
    char (*queue)[VFS_PATH_MAX];        /* files still to read */
    int head, tail;
    struct probe *out;
};

static bool add_name(struct walk *w, const char *name)
{
    for (int i = 0; i < w->nseen; i++) if (!strcmp(w->seen[i], name)) return false;
    if (w->nseen >= MAX_QUEUE) return false;
    strlcpy(w->seen[w->nseen++], name, 64);
    return true;
}

static bool file_exists(const char *path)
{
    vnode_t *vn = vfs_lookup(path);
    return vn && vn->type == VN_FILE;
}

/* where the loader would find a library; runpath may name more places ($ORIGIN = the file's own folder) */
static bool find_library(const char *name, const char *runpath, const char *origin, char *out, size_t n)
{
    static const char *dirs[] = { "/usr/lib/x86_64-linux-gnu", "/usr/local/lib", "/usr/lib", "/usr/lib64" };
    for (const char *p = runpath; p && *p;) {
        const char *e = strchr(p, ':');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        char dir[VFS_PATH_MAX];
        strlcpy(dir, p, MIN(l + 1, sizeof(dir)));
        if (!strncmp(dir, "$ORIGIN", 7)) snprintf(out, n, "%s%s/%s", origin, dir + 7, name);
        else snprintf(out, n, DEB_COMPAT_ROOT "%s/%s", dir, name);
        if (file_exists(out)) return true;
        p += l + (e ? 1 : 0);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(dirs); i++) {
        snprintf(out, n, DEB_COMPAT_ROOT "%s/%s", dirs[i], name);
        if (file_exists(out)) return true;
    }
    return false;
}

/* read one ELF file and queue what it needs; false if it is not a program or library */
static bool scan_file(struct walk *w, const char *path)
{
    vnode_t *vn = vfs_open(path, false);
    if (!vn || vn->type != VN_FILE) { if (vn) vfs_close(vn); return false; }
    struct elf_hdr h;
    struct elf_phdr *ph = NULL;
    struct elf_dyn *dyn = NULL;
    char *strs = NULL;
    bool elf = false;
    if (vfs_read(vn, 0, &h, sizeof(h)) != (long)sizeof(h) || memcmp(h.ident, "\x7F" "ELF", 4) || h.ident[4] != 2 ||
        h.phentsize != sizeof(*ph) || !h.phnum || h.phnum > 128)
        goto out;
    elf = true;
    ph = kmalloc((size_t)h.phnum * sizeof(*ph));
    if (!ph || vfs_read(vn, h.phoff, ph, (size_t)h.phnum * sizeof(*ph)) != (long)((size_t)h.phnum * sizeof(*ph))) goto out;
    size_t ndyn = 0;
    for (int i = 0; i < h.phnum; i++) {
        if (ph[i].type != 2 || !ph[i].filesz || ph[i].filesz > DYN_MAX) continue;              /* PT_DYNAMIC */
        dyn = kmalloc(ph[i].filesz);
        if (dyn && vfs_read(vn, ph[i].offset, dyn, ph[i].filesz) == (long)ph[i].filesz) ndyn = ph[i].filesz / sizeof(*dyn);
    }
    uint64_t strtab = 0, strsz = 0;
    for (size_t i = 0; i < ndyn && dyn[i].tag; i++) {
        if (dyn[i].tag == 5) strtab = dyn[i].val;
        if (dyn[i].tag == 10) strsz = dyn[i].val;
    }
    if (!strtab || !strsz || strsz > 4u << 20) goto out;
    uint64_t off = 0;
    for (int i = 0; i < h.phnum; i++)
        if (ph[i].type == 1 && strtab >= ph[i].vaddr && strtab < ph[i].vaddr + ph[i].filesz) off = strtab - ph[i].vaddr + ph[i].offset;
    strs = kmalloc(strsz + 1);
    if (!off || !strs || vfs_read(vn, off, strs, strsz) != (long)strsz) goto out;
    strs[strsz] = 0;
    const char *runpath = NULL;
    for (size_t i = 0; i < ndyn && dyn[i].tag; i++)
        if ((dyn[i].tag == 29 || (dyn[i].tag == 15 && !runpath)) && dyn[i].val < strsz) runpath = strs + dyn[i].val;
    char origin[VFS_PATH_MAX];
    strlcpy(origin, path, sizeof(origin));
    char *slash = strrchr(origin, '/');
    if (slash) *slash = 0;
    for (size_t i = 0; i < ndyn && dyn[i].tag; i++) {
        if (dyn[i].tag != 1 || dyn[i].val >= strsz) continue;                               /* DT_NEEDED */
        const char *name = strs + dyn[i].val;
        if (!strncmp(name, "ld-linux", 8) || strchr(name, '/') || !add_name(w, name)) continue;
        if (!strncmp(name, "libX11.so", 9)) w->out->x11 = true;
        if (!strncmp(name, "libwayland-client.so", 20) || !strncmp(name, "libSDL2", 7)) w->out->wayland = true;
        char found[VFS_PATH_MAX];
        if (find_library(name, runpath, origin, found, sizeof(found))) {
            if (w->tail < MAX_QUEUE) strlcpy(w->queue[w->tail++], found, VFS_PATH_MAX);
        } else if (w->out->nmissing < PROBE_MAX) {
            strlcpy(w->out->missing[w->out->nmissing++], name, sizeof(w->out->missing[0]));
        }
    }
out:
    kfree(strs);
    kfree(dyn);
    kfree(ph);
    vfs_close(vn);
    return elf;
}

/* the programs of one package: what its file list puts into the program folders */
static void queue_programs(struct walk *w, const char *pkg)
{
    char lp[120];
    snprintf(lp, sizeof(lp), "/var/lib/zenith/deb/%s.list", pkg);
    size_t n;
    char *t = vfs_read_file(lp, &n);
    if (!t) return;
    for (char *p = t; *p;) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if (p[0] == 'F' && p[1] == ' ') {
            const char *rel = p + 2;
            /* programs; libraries are reached through what needs them (many in opt/ are optional plug-ins) */
            const char *base = strrchr(rel, '/');
            bool library = base && strstr(base, ".so");
            if (!strncmp(rel, "usr/bin/", 8) || !strncmp(rel, "usr/games/", 10) || !strncmp(rel, "usr/sbin/", 9) ||
                (!library && (!strncmp(rel, "opt/", 4) || (!strncmp(rel, "usr/lib/", 8) && strstr(rel, "/bin/"))))) {
                char path[VFS_PATH_MAX];
                snprintf(path, sizeof(path), DEB_COMPAT_ROOT "/%s", rel);
                if (w->tail < MAX_QUEUE) strlcpy(w->queue[w->tail++], path, VFS_PATH_MAX);
            }
        }
        if (!e) break;
        p = e + 1;
    }
    kfree(t);
}

void deb_probe(const char *const *packages, int n, struct probe *out)
{
    memset(out, 0, sizeof(*out));
    struct walk w = { 0 };
    w.seen = kmalloc(MAX_QUEUE * sizeof(*w.seen));
    w.queue = kmalloc(MAX_QUEUE * sizeof(*w.queue));
    w.out = out;
    if (w.seen && w.queue) {
        for (int i = 0; i < n; i++) queue_programs(&w, packages[i]);
        while (w.head < w.tail) {
            char path[VFS_PATH_MAX];
            strlcpy(path, w.queue[w.head++], sizeof(path));
            scan_file(&w, path);
        }
    }
    kfree(w.seen);
    kfree(w.queue);
}

/* "libfoo-2.0.so.0" is shipped by "libfoo-2.0-0", "libbar.so.3" by "libbar3": the archives' naming rule */
int deb_packages_for_library(const char *soname, char names[][64], int max)
{
    char base[64];
    const char *so = strstr(soname, ".so");
    if (!so) return 0;
    strlcpy(base, soname, MIN((size_t)(so - soname) + 1, sizeof(base)));
    const char *ver = so[3] == '.' ? so + 4 : "";
    for (char *p = base; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        if (*p == '_') *p = '-';
    }
    size_t bl = strlen(base);
    bool digit = bl && base[bl - 1] >= '0' && base[bl - 1] <= '9';
    char major[16];
    strlcpy(major, ver, sizeof(major));
    char *dot = strchr(major, '.');
    if (dot) *dot = 0;
    int n = 0;
    const char *versions[2] = { major, ver };
    for (int v = 0; v < 2; v++) {
        if (v && !strcmp(major, ver)) break;
        static const char *suffix[] = { "", "t64" };
        for (int s = 0; s < 2 && n < max; s++)
            snprintf(names[n++], 64, "%s%s%s%s", base, digit && versions[v][0] ? "-" : "", versions[v], suffix[s]);
    }
    return n;
}
