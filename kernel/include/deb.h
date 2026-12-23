#ifndef ZENITH_DEB_H
#define ZENITH_DEB_H

/*
 * Software from Debian-style archives (.deb), for programs that were built for other systems. A "deb" line in
 * /etc/zenith/sources.list names an archive, e.g.
 *
 *     deb ubuntu https://archive.ubuntu.com/ubuntu noble main universe
 *
 * The package lists are read from the archive, the dependencies of a package are worked out, everything that is
 * needed is downloaded, checked against the hashes in the lists and unpacked into the compatibility root
 * (/opt/compat), where programs for the System V interface find their libraries.
 */
#include <kernel.h>
#include <pkg.h>
#include <compat.h>
#include <decomp.h>

#define DEB_COMPAT_ROOT COMPAT_ROOT

struct deb_repo {
    char name[24];
    char url[160];
    char suite[32];
    char comps[4][24];
    int ncomps;
    bool ok;
    char error[100];
    int count;
};

struct deb_brief {
    char name[64], version[40], section[24], desc[160], repo[24];
    char installed_version[40];
    uint64_t size;                  /* download */
    uint64_t installed_kb;          /* when unpacked */
    bool installed;
};

/* what the resolver needs to know about this system; the installer provides it */
struct deb_hooks {
    bool (*installed)(const char *name, char *version, size_t vn);     /* is it installed here? */
    bool (*assumed)(const char *name);                                  /* the system provides it without a package */
};

struct deb_step {
    char name[64], version[40], repo[24];
    uint32_t index;                 /* into the package list */
    uint64_t size, installed_kb;
};

struct deb_plan {
    struct deb_step *steps;         /* in the order they have to be installed: dependencies first */
    int n, cap;
    uint64_t download, installed_kb;
    char error[200];                /* why a plan could not be made */
    int missing;                    /* dependencies nobody offers */
};

/* ---- the package lists (deb_index.c) ---- */
void deb_index_reset(void);
int  deb_index_count(void);
/* read one Packages file from a stream (plain text after decompression); returns the packages added */
int  deb_index_load(struct dsrc *src, int repo);
int  deb_index_search(const char *query, struct deb_brief *out, int max, const struct deb_hooks *h);
bool deb_index_lookup(const char *name, struct deb_brief *out, char *depends, size_t dn, const struct deb_hooks *h);
bool deb_index_filename(uint32_t index, char *file, size_t fn, uint8_t sha256[32]);
bool deb_resolve(const char *name, const struct deb_hooks *h, struct deb_plan *plan);
void deb_plan_free(struct deb_plan *p);
void deb_index_set_repo_name(int repo, const char *name);
int  deb_ver_cmp(const char *a, const char *b);                        /* dpkg's version order */
const char *deb_index_repo_of(uint32_t index);
/* the packages that depend (directly) on `name` among the given names */
int  deb_reverse_deps(const char *name, char names[][64], int max);
/* does `package`'s dependency list name `dep` (used to find what an installed package still needs) */
bool deb_depends_on(const char *package, const char *dep);

/* ---- archives, packages, install (deb.c) ---- */
int  deb_repos(const struct deb_repo **out);
int  deb_update(struct pkg_job *job);                                  /* refresh every deb source; returns the number of packages */
int  deb_index_size(void);
int  deb_search_packages(const char *query, struct deb_brief *out, int max);
bool deb_package_info(const char *name, struct deb_brief *out, char *depends, size_t dn);
bool deb_plan_for(const char *name, struct deb_plan *plan);
int  deb_install(const char *name, struct pkg_job *job);               /* with everything it needs; all or nothing */
int  deb_remove(const char *name, struct pkg_job *job);                /* and what only it needed */
int  deb_installed_list(struct deb_brief *out, int max);               /* everything that is installed */
int  deb_installed_apps(struct deb_brief *out, int max);               /* only what somebody asked for */
bool deb_is_installed(const char *name);

#endif
