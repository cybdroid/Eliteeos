/*
 * What the store offers: ZenithOS packages (pkg.c) and the programs of the Debian-style archives listed
 * in the sources (deb.c), behind one set of calls.
 */
#include <kernel.h>
#include <mm.h>
#include <vfs.h>
#include <sys.h>
#include <deb.h>
#include <catalog.h>

/* ---- searching ------------------------------------------------------- */

/* parts of a program rather than programs: not what somebody looks for in a store */
static bool is_part(const struct deb_brief *d)
{
    static const char *sections[] = { "libs", "libdevel", "debug", "doc", "localization", "translations", "oldlibs", "kernel",
                                      "introspection" };
    static const char *endings[] = { "-dev", "-dbg", "-dbgsym", "-doc", "-data", "-common", "-l10n", "-locales", "-bin-dbg" };
    const char *sec = strrchr(d->section, '/');
    sec = sec ? sec + 1 : d->section;
    for (unsigned i = 0; i < ARRAY_SIZE(sections); i++) if (!strcmp(sec, sections[i])) return true;
    size_t n = strlen(d->name);
    for (unsigned i = 0; i < ARRAY_SIZE(endings); i++) {
        size_t l = strlen(endings[i]);
        if (n > l && !strcmp(d->name + n - l, endings[i])) return true;
    }
    return !strncmp(d->name, "lib", 3) && strncmp(d->name, "libreoffice", 11);
}

static const char *category_of(const char *section)
{
    static const struct { const char *section, *category; } map[] = {
        { "games", "Games" }, { "net", "Internet" }, { "web", "Internet" }, { "mail", "Internet" }, { "comm", "Internet" },
        { "news", "Internet" }, { "graphics", "Graphics" }, { "sound", "Multimedia" }, { "video", "Multimedia" },
        { "editors", "Office" }, { "text", "Office" }, { "devel", "Development" }, { "vcs", "Development" },
        { "python", "Development" }, { "java", "Development" }, { "science", "Education" }, { "math", "Education" },
        { "education", "Education" }, { "admin", "System" },
    };
    const char *sec = strrchr(section, '/');
    sec = sec ? sec + 1 : section;
    for (unsigned i = 0; i < ARRAY_SIZE(map); i++) if (!strcmp(sec, map[i].section)) return map[i].category;
    return "Tools";
}

static void brief_of_deb(const struct deb_brief *d, struct pkg_brief *b)
{
    memset(b, 0, sizeof(*b));
    strlcpy(b->name, d->name, sizeof(b->name));
    strlcpy(b->title, d->name, sizeof(b->title));
    if (b->title[0] >= 'a' && b->title[0] <= 'z') b->title[0] = (char)(b->title[0] - 'a' + 'A');
    strlcpy(b->version, d->version, sizeof(b->version));
    strlcpy(b->installed_version, d->installed_version, sizeof(b->installed_version));
    strlcpy(b->type, "app", sizeof(b->type));
    strlcpy(b->category, category_of(d->section), sizeof(b->category));
    strlcpy(b->desc, d->desc, sizeof(b->desc));
    strlcpy(b->source, d->repo, sizeof(b->source));
    b->size = d->size;
    b->installed = d->installed;
    b->update = d->installed && d->installed_version[0] && d->version[0] && deb_ver_cmp(d->version, d->installed_version) > 0;
    b->deb = true;
}

static bool listed(const struct pkg_brief *out, int n, const char *name)
{
    for (int i = 0; i < n; i++) if (!strcmp(out[i].name, name)) return true;
    return false;
}

int catalog_search(const char *q, const char *category, bool installed_only, struct pkg_brief *out, int max)
{
    int n = pkg_search_brief(q, category, installed_only, out, max);
    if (!installed_only && !q[0]) return n;                     /* browsing shows the ZenithOS packages */
    int cap = installed_only ? 256 : 96;
    struct deb_brief *d = kmalloc((size_t)cap * sizeof(*d));
    if (!d) return n;
    int nd = installed_only ? deb_installed_apps(d, cap) : deb_search_packages(q, d, cap);
    for (int i = 0; i < nd && n < max; i++) {
        struct deb_brief full;
        if (installed_only) {
            /* the installed list only has names and versions: the package list knows the rest */
            if (deb_package_info(d[i].name, &full, NULL, 0)) {
                strlcpy(full.installed_version, d[i].installed_version, sizeof(full.installed_version));
                full.installed = true;
                d[i] = full;
            }
        } else if (is_part(&d[i]) && strcmp(d[i].name, q)) {
            continue;
        }
        if (strlen(d[i].name) >= sizeof(out[n].name) || listed(out, n, d[i].name)) continue;
        struct pkg_brief b;
        brief_of_deb(&d[i], &b);
        if (installed_only && q[0] && !strstr(b.name, q) && !strstr(b.desc, q)) continue;
        if (category && category[0] && strcasecmp(category, b.category)) continue;
        out[n++] = b;
    }
    kfree(d);
    return n;
}

/* ---- details ---------------------------------------------------------- */

bool catalog_full(const struct pkg_brief *b, struct pkg *out)
{
    if (!b->deb) return pkg_full(b->name, out);
    struct deb_brief d;
    char *deps = kmalloc(2048);
    memset(out, 0, sizeof(*out));
    if (!deps || !deb_package_info(b->name, &d, deps, 2048)) { kfree(deps); return false; }
    strlcpy(out->name, b->name, sizeof(out->name));
    strlcpy(out->desc, d.desc, sizeof(out->desc));
    out->verified = true;
    for (char *p = deps; *p && out->ndeps < PKG_MAX_DEPS;) {
        char *e = strchr(p, ',');
        if (e) *e = 0;
        while (*p == ' ') p++;
        size_t l = 0;
        while (p[l] && p[l] != ' ' && p[l] != '(' && p[l] != '|' && p[l] != ':') l++;
        if (l) strlcpy(out->depends[out->ndeps++], p, MIN(l + 1, sizeof(out->depends[0])));
        if (!e) break;
        p = e + 1;
    }
    kfree(deps);
    return true;
}

static uint64_t room_for_programs(void)
{
    uint64_t free = vfs_free_space(DEB_COMPAT_ROOT);
    return free ? free : vfs_free_space("/opt");
}

void catalog_verdict(const struct pkg_brief *b, struct pkg_verdict *v)
{
    if (!b->deb) { pkg_verdict_for(b->name, v); return; }
    memset(v, 0, sizeof(*v));
    struct deb_plan plan;
    if (!deb_plan_for(b->name, &plan)) {
        v->code = PV_MISSING_DEP;
        strlcpy(v->text, plan.error, sizeof(v->text));
        deb_plan_free(&plan);
        return;
    }
    for (int i = 0; i < plan.n; i++)
        if (!strcmp(plan.steps[i].name, "snapd")) {
            v->code = PV_MISSING_DEP;
            strlcpy(v->text, tr("This archive only has a placeholder for it (it wants the snap service of that system)."),
                    sizeof(v->text));
            deb_plan_free(&plan);
            return;
        }
    v->download = plan.download;
    v->installed = plan.installed_kb * 1024;
    v->extra_packages = plan.n > 1 ? plan.n - 1 : 0;
    uint64_t room = room_for_programs();
    uint64_t need = v->installed + v->download / 2;              /* the archives are deleted once unpacked */
    if (room && need > room) {
        v->code = PV_NO_FEATURE;
        snprintf(v->text, sizeof(v->text), tr("needs %lu MB of space, only %lu MB are free"),
                 (unsigned long)((need + 0xFFFFF) >> 20), (unsigned long)(room >> 20));
    } else if (plan.n > 1) {
        v->code = PV_NEEDS_DEPS;
        snprintf(v->text, sizeof(v->text), trn(plan.n - 1, "installs %d more package it needs, then checks that it can run",
                                               "installs %d more packages it needs, then checks that it can run"), plan.n - 1);
    } else {
        v->code = PV_OK;
        strlcpy(v->text, plan.n ? tr("ready to install") : tr("already installed"), sizeof(v->text));
    }
    deb_plan_free(&plan);
}

/* ---- changing what is installed --------------------------------------- */

int catalog_update(struct pkg_job *job, bool force)
{
    int n = pkg_update(job);
    const struct deb_repo *r;
    if (deb_repos(&r) > 0 && (force || !deb_index_size())) {
        int d = deb_update(job);
        if (d > 0) n += d;
    }
    return n;
}

int catalog_count(void) { return pkg_count() + deb_index_size(); }

int catalog_install(const struct pkg_brief *b, struct pkg_job *job)
{
    return b->deb ? deb_install(b->name, job) : pkg_install(b->name, job);
}

int catalog_remove(const struct pkg_brief *b, struct pkg_job *job)
{
    return b->deb ? deb_remove(b->name, job) : pkg_remove(b->name, job);
}
