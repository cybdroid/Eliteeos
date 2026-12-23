/*
 * Installed programs in the start menu: the ".desktop" files a package brings
 * become ZenithOS launchers ("<package>--<name>.zapp" in
 * /opt/share/applications), with the package's own icon when it has one.
 */
#include <kernel.h>
#include <mm.h>
#include <vfs.h>
#include <sys.h>
#include <deb.h>
#include <image.h>
#include <wm.h>
#include "deb_apps.h"

#define APPS_DIR "/opt/share/applications"

struct entry {
    char name[64], comment[128], exec[180], icon[128], category[24];
    bool terminal, hidden, application;
};

/* the value of "key=" in the [Desktop Entry] section, preferring "key[lang]=" */
static bool value(const char *text, const char *key, const char *lang, char *out, size_t n)
{
    bool in = false, have = false;
    size_t kl = strlen(key), ll = lang ? strlen(lang) : 0;
    for (const char *p = text; *p;) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (*p == '[') in = !strncmp(p, "[Desktop Entry]", 15);
        else if (in && len > kl && !strncmp(p, key, kl)) {
            const char *v = NULL;
            if (p[kl] == '=' && !have) v = p + kl + 1;
            else if (ll && p[kl] == '[' && !strncmp(p + kl + 1, lang, ll) && p[kl + 1 + ll] == ']' && p[kl + 2 + ll] == '=') {
                v = p + kl + 3 + ll;
                have = false;                                        /* the translation wins */
            }
            if (v) {
                size_t l = MIN(len - (size_t)(v - p), n - 1);
                memcpy(out, v, l);
                out[l] = 0;
                if (l && out[l - 1] == '\r') out[l - 1] = 0;
                have = true;
                if (v != p + kl + 1) return true;
            }
        }
        p += len + (e ? 1 : 0);
    }
    return have;
}

/* "%U", "%f" and friends stand for files the menu does not pass */
static void strip_fields(char *exec)
{
    char *w = exec;
    for (const char *r = exec; *r; r++) {
        if (*r == '%' && r[1]) {
            if (r[1] == '%') *w++ = '%';
            r++;
            continue;
        }
        if (*r != '"') *w++ = *r;
    }
    while (w > exec && w[-1] == ' ') w--;
    *w = 0;
}

static const char *category_of(const char *list)
{
    static const struct { const char *theirs, *ours; } map[] = {
        { "Game", "Games" }, { "Development", "Development" }, { "Network", "Internet" }, { "Office", "Office" },
        { "Graphics", "Graphics" }, { "AudioVideo", "Multimedia" }, { "Audio", "Multimedia" }, { "Video", "Multimedia" },
        { "Settings", "System" }, { "System", "System" }, { "Utility", "Tools" },
    };
    for (unsigned i = 0; i < ARRAY_SIZE(map); i++)
        if (strstr(list, map[i].theirs)) return map[i].ours;
    return "Other";
}

static bool find_icon(const char *name, char *out, size_t n)
{
    if (!name[0]) return false;
    if (name[0] == '/') {
        snprintf(out, n, DEB_COMPAT_ROOT "%s", name);
        return image_is_supported(out) && vfs_lookup(out);
    }
    static const char *sizes[] = { "48x48", "64x64", "128x128", "96x96", "256x256", "32x32" };
    for (unsigned i = 0; i < ARRAY_SIZE(sizes); i++) {
        snprintf(out, n, DEB_COMPAT_ROOT "/usr/share/icons/hicolor/%s/apps/%s.png", sizes[i], name);
        if (vfs_lookup(out)) return true;
    }
    snprintf(out, n, DEB_COMPAT_ROOT "/usr/share/pixmaps/%s.png", name);
    if (vfs_lookup(out)) return true;
    snprintf(out, n, DEB_COMPAT_ROOT "/usr/share/pixmaps/%s", name);
    return image_is_supported(out) && vfs_lookup(out);
}

static void convert(const char *pkg, const char *path, const char *file)
{
    size_t n;
    char *t = vfs_read_file(path, &n);
    if (!t) return;
    struct entry e;
    memset(&e, 0, sizeof(e));
    char v[16];
    const char *lang = i18n_current();
    e.application = value(t, "Type", NULL, v, sizeof(v)) && !strcmp(v, "Application");
    e.hidden = (value(t, "NoDisplay", NULL, v, sizeof(v)) && !strcmp(v, "true")) ||
               (value(t, "Hidden", NULL, v, sizeof(v)) && !strcmp(v, "true"));
    e.terminal = value(t, "Terminal", NULL, v, sizeof(v)) && !strcmp(v, "true");
    value(t, "Exec", NULL, e.exec, sizeof(e.exec));
    value(t, "Icon", NULL, e.icon, sizeof(e.icon));
    if (e.application && !e.hidden && e.exec[0] && value(t, "Name", NULL, e.name, sizeof(e.name))) {
        char local[64] = "", comment[128] = "", cats[160] = "", icon[VFS_PATH_MAX];
        value(t, "Name", lang, local, sizeof(local));
        value(t, "Comment", NULL, e.comment, sizeof(e.comment));
        value(t, "Comment", lang, comment, sizeof(comment));
        value(t, "Categories", NULL, cats, sizeof(cats));
        strip_fields(e.exec);
        char base[64];
        strlcpy(base, file, sizeof(base));
        char *dot = strstr(base, ".desktop");
        if (dot) *dot = 0;
        char *z = kmalloc(1024);
        if (z) {
            int len = snprintf(z, 1024, "name=%s\ncomment=%s\nexec=%s%s\ncategory=%s\nicon=%s\n", e.name, e.comment,
                               e.terminal ? "!" : "", e.exec, category_of(cats), find_icon(e.icon, icon, sizeof(icon)) ? icon : "app");
            if (strcmp(lang, "en") && (local[0] || comment[0]))
                len += snprintf(z + len, 1024 - (size_t)len, "name[%s]=%s\ncomment[%s]=%s\n", lang, local[0] ? local : e.name, lang,
                                comment[0] ? comment : e.comment);
            char dest[VFS_PATH_MAX];
            snprintf(dest, sizeof(dest), APPS_DIR "/%s--%s.zapp", pkg, base);
            vfs_write_file(dest, z, (size_t)MIN(len, 1023));
            kfree(z);
        }
    }
    kfree(t);
}

void deb_apps_register(const char *pkg)
{
    char lp[120];
    snprintf(lp, sizeof(lp), "/var/lib/zenith/deb/%s.list", pkg);
    size_t n;
    char *t = vfs_read_file(lp, &n);
    if (!t) return;
    for (char *p = t; *p;) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if ((p[0] == 'F' || p[0] == 'L') && !strncmp(p + 2, "usr/share/applications/", 23) && strstr(p + 2, ".desktop")) {
            char path[VFS_PATH_MAX];
            snprintf(path, sizeof(path), DEB_COMPAT_ROOT "/%s", p + 2);
            vfs_mkdir("/opt/share");
            vfs_mkdir(APPS_DIR);
            convert(pkg, path, strrchr(path, '/') + 1);
        }
        if (!e) break;
        p = e + 1;
    }
    kfree(t);
}

void deb_apps_unregister(const char *pkg)
{
    char prefix[80];
    snprintf(prefix, sizeof(prefix), "%s--", pkg);
    size_t pl = strlen(prefix);
    struct vfs_dirent de;
    for (int i = 0; vfs_readdir(APPS_DIR, i, &de) == 0;) {
        if (strncmp(de.name, prefix, pl)) { i++; continue; }
        char path[VFS_PATH_MAX];
        snprintf(path, sizeof(path), APPS_DIR "/%s", de.name);
        if (vfs_unlink(path, false)) i++;                       /* removing shifts the entries down */
    }
}
