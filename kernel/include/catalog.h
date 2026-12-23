#ifndef ZENITH_CATALOG_H
#define ZENITH_CATALOG_H

/* everything the store can offer: ZenithOS packages and programs from Debian-style archives */
#include <pkg.h>

int  catalog_search(const char *query, const char *category, bool installed_only, struct pkg_brief *out, int max);
bool catalog_full(const struct pkg_brief *b, struct pkg *out);
void catalog_verdict(const struct pkg_brief *b, struct pkg_verdict *v);
int  catalog_update(struct pkg_job *job, bool force);    /* force: read the archive lists again, not only the first time */
int  catalog_count(void);
int  catalog_install(const struct pkg_brief *b, struct pkg_job *job);
int  catalog_remove(const struct pkg_brief *b, struct pkg_job *job);

#endif
