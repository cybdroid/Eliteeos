/*
 * The package lists of Debian-style archives: parsing "Packages" files into a compact in-memory table, searching it,
 * dpkg's version ordering, and working out what has to be installed together with a package.
 */
#include <kernel.h>
#include <mm.h>
#include <deb.h>

struct ipkg {
    uint32_t name, version, depends, provides, filename, desc, section;
    uint8_t sha[32];
    uint32_t size, installed_kb;
    uint16_t repo;
    uint8_t prio;                   /* 0 required .. 4 extra */
    uint8_t has_sha;
    uint8_t stub;                   /* only a placeholder that asks the snap service for the program */
};

static struct ipkg *P;
static int np, npcap;
static char *pool;
static size_t pool_len, pool_cap;
static uint32_t *htab;
static int hsize;
static char repo_names[16][24];

struct prov { uint32_t name, pkg; };
static struct prov *PV;
static int npv;
static bool prov_dirty;

static inline const char *S(uint32_t off) { return pool + off; }

/* ------------------------------------------------------------------------
 * versions (the dpkg order)
 * ---------------------------------------------------------------------- */

static int ver_order(int c)
{
    if (c >= '0' && c <= '9') return 0;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return c;
    if (c == '~') return -1;
    if (c) return c + 256;
    return 0;
}

static int ver_part_cmp(const char *a, const char *b)
{
    while (*a || *b) {
        int first_diff = 0;
        while ((*a && !(*a >= '0' && *a <= '9')) || (*b && !(*b >= '0' && *b <= '9'))) {
            int ac = ver_order(*a), bc = ver_order(*b);
            if (ac != bc) return ac - bc;
            a++;
            b++;
        }
        while (*a == '0') a++;
        while (*b == '0') b++;
        while ((*a >= '0' && *a <= '9') && (*b >= '0' && *b <= '9')) {
            if (!first_diff) first_diff = *a - *b;
            a++;
            b++;
        }
        if (*a >= '0' && *a <= '9') return 1;
        if (*b >= '0' && *b <= '9') return -1;
        if (first_diff) return first_diff;
    }
    return 0;
}

static void ver_split(const char *v, long *epoch, char *up, size_t un, char *rev, size_t rn)
{
    *epoch = 0;
    const char *colon = strchr(v, ':');
    if (colon) {
        *epoch = atoi(v);
        v = colon + 1;
    }
    const char *dash = strrchr(v, '-');
    if (dash) {
        size_t l = MIN((size_t)(dash - v), un - 1);
        memcpy(up, v, l);
        up[l] = 0;
        strlcpy(rev, dash + 1, rn);
    } else {
        strlcpy(up, v, un);
        rev[0] = 0;
    }
}

int deb_ver_cmp(const char *a, const char *b)
{
    long ea, eb;
    char ua[64], ub[64], ra[40], rb[40];
    ver_split(a, &ea, ua, sizeof(ua), ra, sizeof(ra));
    ver_split(b, &eb, ub, sizeof(ub), rb, sizeof(rb));
    if (ea != eb) return ea < eb ? -1 : 1;
    int c = ver_part_cmp(ua, ub);
    if (c) return c;
    return ver_part_cmp(ra, rb);
}

/* ------------------------------------------------------------------------
 * the table
 * ---------------------------------------------------------------------- */

static uint32_t pool_add(const char *s, size_t n)
{
    if (!n) return 0;
    if (pool_len + n + 2 > pool_cap) {
        size_t ncap = pool_cap ? pool_cap * 2 : 1 << 20;
        while (ncap < pool_len + n + 2) ncap *= 2;
        char *np_ = krealloc(pool, ncap);
        if (!np_) return 0;
        pool = np_;
        pool_cap = ncap;
    }
    if (!pool_len) pool[pool_len++] = 0;                         /* offset 0 is the empty string */
    uint32_t off = (uint32_t)pool_len;
    memcpy(pool + pool_len, s, n);
    pool[pool_len + n] = 0;
    pool_len += n + 1;
    return off;
}

static uint32_t name_hash(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

static void hash_rebuild(int size)
{
    kfree(htab);
    htab = kzalloc((size_t)size * sizeof(*htab));
    hsize = size;
    if (!htab) { hsize = 0; return; }
    for (int i = 0; i < np; i++) {
        uint32_t h = name_hash(S(P[i].name)) & (uint32_t)(hsize - 1);
        while (htab[h]) h = (h + 1) & (uint32_t)(hsize - 1);
        htab[h] = (uint32_t)i + 1;
    }
}

static int find_name(const char *name)
{
    if (!hsize) return -1;
    uint32_t h = name_hash(name) & (uint32_t)(hsize - 1);
    while (htab[h]) {
        int i = (int)htab[h] - 1;
        if (!strcmp(S(P[i].name), name)) return i;
        h = (h + 1) & (uint32_t)(hsize - 1);
    }
    return -1;
}

void deb_index_reset(void)
{
    kfree(P); kfree(pool); kfree(htab); kfree(PV);
    P = NULL; pool = NULL; htab = NULL; PV = NULL;
    np = npcap = 0;
    pool_len = pool_cap = 0;
    hsize = 0;
    npv = 0;
    prov_dirty = false;
}

int deb_index_count(void) { return np; }

void deb_index_set_repo_name(int repo, const char *name)
{
    if (repo >= 0 && repo < 16) strlcpy(repo_names[repo], name, sizeof(repo_names[repo]));
}

const char *deb_index_repo_of(uint32_t index) { return index < (uint32_t)np ? repo_names[P[index].repo & 15] : ""; }

/* ------------------------------------------------------------------------
 * reading a Packages file
 * ---------------------------------------------------------------------- */

struct stanza {
    char name[128], version[64], arch[24], filename[256], sha[80], size[24], instsize[24], section[48], priority[24];
    char desc[200];
    char depends[24576];
    char provides[4096];
    bool has_desc;
};

static void field_set(char *dst, size_t n, const char *val) { strlcpy(dst, val, n); }

static void field_append(char *dst, size_t n, const char *val)
{
    size_t l = strlen(dst);
    if (l && l + 2 < n) { dst[l++] = ' '; dst[l] = 0; }
    strlcat(dst, val, n);
}

static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* does a dependency list name the snap service? */
static bool wants_snap(const char *depends)
{
    for (const char *p = depends; *p; p++) {
        if (strncmp(p, "snapd", 5)) continue;
        bool starts = p == depends || p[-1] == ' ' || p[-1] == ',' || p[-1] == '|';
        char after = p[5];
        if (starts && (!after || after == ' ' || after == ',' || after == '(' || after == '|' || after == ':')) return true;
    }
    return false;
}

static void commit(struct stanza *st, int repo)
{
    if (!st->name[0] || !st->version[0] || !st->filename[0]) return;
    if (strcmp(st->arch, "amd64") && strcmp(st->arch, "all")) return;
    int idx = find_name(st->name);
    bool stub = wants_snap(st->depends);
    if (idx >= 0) {
        /* between sources the newest version wins, but any real program beats a placeholder */
        if (stub && !P[idx].stub) return;
        if (stub == (bool)P[idx].stub && deb_ver_cmp(S(P[idx].version), st->version) >= 0) return;
    }
    if (idx < 0) {
        if (np == npcap) {
            int ncap = npcap ? npcap * 2 : 4096;
            struct ipkg *nn = krealloc(P, (size_t)ncap * sizeof(*P));
            if (!nn) return;
            P = nn;
            npcap = ncap;
        }
        idx = np++;
        memset(&P[idx], 0, sizeof(P[idx]));
        P[idx].name = pool_add(st->name, strlen(st->name));
        if (np * 2 > hsize) hash_rebuild(hsize ? hsize * 2 : 8192);
        else {
            uint32_t h = name_hash(st->name) & (uint32_t)(hsize - 1);
            while (htab[h]) h = (h + 1) & (uint32_t)(hsize - 1);
            htab[h] = (uint32_t)idx + 1;
        }
    }
    struct ipkg *p = &P[idx];
    p->version = pool_add(st->version, strlen(st->version));
    p->depends = pool_add(st->depends, strlen(st->depends));
    p->provides = pool_add(st->provides, strlen(st->provides));
    p->filename = pool_add(st->filename, strlen(st->filename));
    p->desc = pool_add(st->desc, strlen(st->desc));
    p->section = pool_add(st->section, strlen(st->section));
    p->size = (uint32_t)atoi(st->size);
    p->installed_kb = (uint32_t)atoi(st->instsize);
    p->repo = (uint16_t)repo;
    p->prio = !strcmp(st->priority, "required") ? 0 : !strcmp(st->priority, "important") ? 1 : !strcmp(st->priority, "standard") ? 2 : !strcmp(st->priority, "optional") ? 3 : 4;
    p->stub = stub;
    p->has_sha = 0;
    if (strlen(st->sha) == 64) {
        bool ok = true;
        for (int i = 0; i < 32 && ok; i++) {
            int a = hexval(st->sha[2 * i]), b = hexval(st->sha[2 * i + 1]);
            if (a < 0 || b < 0) ok = false;
            else p->sha[i] = (uint8_t)(a * 16 + b);
        }
        p->has_sha = ok;
    }
    prov_dirty = true;
}

int deb_index_load(struct dsrc *src, int repo)
{
    struct stanza *st = kzalloc(sizeof(*st));
    char *buf = kmalloc(65536);
    char *line = kmalloc(32768);
    if (!st || !buf || !line) { kfree(st); kfree(buf); kfree(line); return -1; }
    size_t bl = 0, bp = 0, ll = 0;
    bool eof = false, overlong = false;
    int added0 = np, which = 0;               /* which: the field a continuation line belongs to */
    enum { F_NONE, F_DEPENDS, F_PROVIDES, F_DESC_SKIP };
    while (!eof || bp < bl || ll) {
        if (bp >= bl && !eof) {
            long n = src->read(src->ctx, buf, 65536);
            if (n <= 0) eof = true;
            else { bl = (size_t)n; bp = 0; }
        }
        bool have_line = false;
        if (bp < bl) {
            char c = buf[bp++];
            if (c == '\n') have_line = true;
            else if (ll < 32767) line[ll++] = c;
            else overlong = true;
        } else if (eof && ll) {
            have_line = true;                                  /* a last line without a newline */
        } else if (eof) {
            break;
        }
        if (!have_line) continue;
        line[ll] = 0;
        size_t len = ll;
        ll = 0;
        (void)overlong;
        overlong = false;
        if (len && line[len - 1] == '\r') line[--len] = 0;
        if (!len) {                                            /* the end of a stanza */
            commit(st, repo);
            memset(st->name, 0, 128);
            st->version[0] = st->arch[0] = st->filename[0] = st->sha[0] = st->size[0] = st->instsize[0] = 0;
            st->section[0] = st->priority[0] = st->desc[0] = st->depends[0] = st->provides[0] = 0;
            which = F_NONE;
            continue;
        }
        if (line[0] == ' ' || line[0] == '\t') {               /* a continuation */
            const char *t = line;
            while (*t == ' ' || *t == '\t') t++;
            if (which == F_DEPENDS) field_append(st->depends, sizeof(st->depends), t);
            else if (which == F_PROVIDES) field_append(st->provides, sizeof(st->provides), t);
            continue;
        }
        char *colon = strchr(line, ':');
        if (!colon) { which = F_NONE; continue; }
        *colon = 0;
        const char *key = line;
        const char *val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        which = F_NONE;
        if (!strcmp(key, "Package")) field_set(st->name, sizeof(st->name), val);
        else if (!strcmp(key, "Version")) field_set(st->version, sizeof(st->version), val);
        else if (!strcmp(key, "Architecture")) field_set(st->arch, sizeof(st->arch), val);
        else if (!strcmp(key, "Filename")) field_set(st->filename, sizeof(st->filename), val);
        else if (!strcmp(key, "SHA256")) field_set(st->sha, sizeof(st->sha), val);
        else if (!strcmp(key, "Size")) field_set(st->size, sizeof(st->size), val);
        else if (!strcmp(key, "Installed-Size")) field_set(st->instsize, sizeof(st->instsize), val);
        else if (!strcmp(key, "Section")) field_set(st->section, sizeof(st->section), val);
        else if (!strcmp(key, "Priority")) field_set(st->priority, sizeof(st->priority), val);
        else if (!strcmp(key, "Description")) field_set(st->desc, sizeof(st->desc), val);
        else if (!strcmp(key, "Depends") || !strcmp(key, "Pre-Depends")) {
            if (st->depends[0]) strlcat(st->depends, ", ", sizeof(st->depends));
            strlcat(st->depends, val, sizeof(st->depends));
            which = F_DEPENDS;
        } else if (!strcmp(key, "Provides")) {
            field_set(st->provides, sizeof(st->provides), val);
            which = F_PROVIDES;
        }
    }
    commit(st, repo);
    kfree(st);
    kfree(buf);
    kfree(line);
    return np - added0;
}

/* ------------------------------------------------------------------------
 * "Provides": virtual packages
 * ---------------------------------------------------------------------- */

static int prov_cmp_name(const struct prov *a, const char *name) { return strcmp(S(a->name), name); }

static void prov_build(void)
{
    if (!prov_dirty && PV) return;
    kfree(PV);
    PV = NULL;
    npv = 0;
    size_t cap = 0;
    for (int i = 0; i < np; i++) {
        const char *s = S(P[i].provides);
        if (!*s) continue;
        for (const char *c = s; *c; c++) if (*c == ',') cap++;
        cap++;
    }
    PV = kmalloc((cap + 1) * sizeof(*PV));
    if (!PV) return;
    for (int i = 0; i < np; i++) {
        const char *s = S(P[i].provides);
        while (*s) {
            while (*s == ' ' || *s == ',') s++;
            const char *e = s;
            while (*e && *e != ',' && *e != ' ' && *e != '(' && *e != ':') e++;
            if (e > s && npv < (int)cap) {
                PV[npv].name = pool_add(s, (size_t)(e - s));
                PV[npv].pkg = (uint32_t)i;
                npv++;
            }
            while (*e && *e != ',') e++;
            s = e;
        }
    }
    /* sort by name (insertion into a heap sort would do; the list is a few thousand entries) */
    for (int gap = npv / 2; gap > 0; gap /= 2)
        for (int i = gap; i < npv; i++) {
            struct prov t = PV[i];
            int j = i;
            while (j >= gap && strcmp(S(PV[j - gap].name), S(t.name)) > 0) { PV[j] = PV[j - gap]; j -= gap; }
            PV[j] = t;
        }
    prov_dirty = false;
}

/* the first entry of the provider list for `name`, or -1 */
static int prov_first(const char *name)
{
    prov_build();
    int lo = 0, hi = npv - 1, found = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int c = prov_cmp_name(&PV[mid], name);
        if (c == 0) { found = mid; hi = mid - 1; }
        else if (c < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return found;
}

/* ------------------------------------------------------------------------
 * search
 * ---------------------------------------------------------------------- */

static bool contains_ci(const char *h, const char *needle)
{
    size_t nl = strlen(needle);
    if (!nl) return true;
    for (; *h; h++)
        if (!strncasecmp(h, needle, nl)) return true;
    return false;
}

static void fill_brief(const struct ipkg *p, struct deb_brief *b, const struct deb_hooks *h)
{
    memset(b, 0, sizeof(*b));
    strlcpy(b->name, S(p->name), sizeof(b->name));
    strlcpy(b->version, S(p->version), sizeof(b->version));
    strlcpy(b->section, S(p->section), sizeof(b->section));
    strlcpy(b->desc, S(p->desc), sizeof(b->desc));
    strlcpy(b->repo, repo_names[p->repo & 15], sizeof(b->repo));
    b->size = p->size;
    b->installed_kb = p->installed_kb;
    if (h && h->installed) b->installed = h->installed(b->name, b->installed_version, sizeof(b->installed_version));
}

int deb_index_search(const char *query, struct deb_brief *out, int max, const struct deb_hooks *h)
{
    char toks[6][48];
    int nt = 0;
    const char *q = query;
    while (*q && nt < 6) {
        while (*q == ' ') q++;
        const char *e = q;
        while (*e && *e != ' ') e++;
        if (e > q) { size_t l = MIN((size_t)(e - q), sizeof(toks[0]) - 1); memcpy(toks[nt], q, l); toks[nt][l] = 0; nt++; }
        q = e;
    }
    if (!nt) return 0;
    int *top = kmalloc((size_t)max * sizeof(int));
    int *score = kmalloc((size_t)max * sizeof(int));
    if (!top || !score) { kfree(top); kfree(score); return 0; }
    int n = 0;
    for (int i = 0; i < np; i++) {
        const struct ipkg *p = &P[i];
        const char *name = S(p->name), *desc = S(p->desc);
        int sc = 0;
        bool ok = true;
        for (int t = 0; t < nt && ok; t++) {
            if (!strcasecmp(name, toks[t])) sc += 100;
            else if (!strncasecmp(name, toks[t], strlen(toks[t]))) sc += 60;
            else if (contains_ci(name, toks[t])) sc += 35;
            else if (contains_ci(desc, toks[t])) sc += 10;
            else ok = false;
        }
        if (!ok) continue;
        const char *sec = S(p->section);
        size_t nl = strlen(name);
        if (!strncmp(name, "lib", 3) && strcmp(name, "libreoffice") && strncmp(name, "libreoffice", 11)) sc -= 25;
        if ((nl > 4 && !strcmp(name + nl - 4, "-dev")) || (nl > 4 && !strcmp(name + nl - 4, "-dbg")) || strstr(sec, "devel")) sc -= 20;
        if (strstr(sec, "libs")) sc -= 10;
        if (strstr(name, "-doc") || strstr(name, "-data") || strstr(name, "-common")) sc -= 8;
        sc -= (int)MIN(nl, (size_t)40) / 4;                      /* shorter names are usually the program itself */
        int pos = n < max ? n : max;
        if (n == max && sc <= score[max - 1]) continue;
        if (n < max) n++;
        pos = n - 1;
        while (pos > 0 && score[pos - 1] < sc) { score[pos] = score[pos - 1]; top[pos] = top[pos - 1]; pos--; }
        score[pos] = sc;
        top[pos] = i;
    }
    for (int i = 0; i < n; i++) fill_brief(&P[top[i]], &out[i], h);
    kfree(top);
    kfree(score);
    return n;
}

bool deb_index_lookup(const char *name, struct deb_brief *out, char *depends, size_t dn, const struct deb_hooks *h)
{
    int i = find_name(name);
    if (i < 0) return false;
    if (out) fill_brief(&P[i], out, h);
    if (depends && dn) strlcpy(depends, S(P[i].depends), dn);
    return true;
}

bool deb_index_filename(uint32_t index, char *file, size_t fn, uint8_t sha256[32])
{
    if (index >= (uint32_t)np) return false;
    strlcpy(file, S(P[index].filename), fn);
    if (P[index].has_sha) memcpy(sha256, P[index].sha, 32);
    else memset(sha256, 0, 32);
    return P[index].has_sha;
}

/* ------------------------------------------------------------------------
 * dependencies
 * ---------------------------------------------------------------------- */

struct dep_alt {
    char name[96];
    char op;                        /* 0, '<' (<<), 'l' (<=), '=', 'g' (>=), '>' (>>) */
    char ver[64];
    bool skip;                      /* excluded by an architecture restriction */
};

/* the next alternative of a dependency list; *group_end is set when it is the last one of its group.
 * Returns false at the end of the list. */
static bool dep_next(const char **pp, struct dep_alt *a, bool *group_end)
{
    const char *p = *pp;
    while (*p == ' ' || *p == ',' || *p == '\n') p++;
    if (!*p) { *pp = p; return false; }
    memset(a, 0, sizeof(*a));
    size_t n = 0;
    while (*p && *p != ' ' && *p != ',' && *p != '|' && *p != '(' && *p != '[' && *p != '<') {
        if (*p == ':') { while (*p && *p != ' ' && *p != ',' && *p != '|' && *p != '(') p++; break; }
        if (n < sizeof(a->name) - 1) a->name[n++] = *p;
        p++;
    }
    while (*p == ' ') p++;
    if (*p == '(') {
        p++;
        while (*p == ' ') p++;
        if (p[0] == '<' && p[1] == '<') { a->op = '<'; p += 2; }
        else if (p[0] == '<' && p[1] == '=') { a->op = 'l'; p += 2; }
        else if (p[0] == '<') { a->op = 'l'; p += 1; }
        else if (p[0] == '>' && p[1] == '>') { a->op = '>'; p += 2; }
        else if (p[0] == '>' && p[1] == '=') { a->op = 'g'; p += 2; }
        else if (p[0] == '>') { a->op = 'g'; p += 1; }
        else if (p[0] == '=') { a->op = '='; p += 1; }
        while (*p == ' ') p++;
        size_t vn = 0;
        while (*p && *p != ')' && *p != ' ') { if (vn < sizeof(a->ver) - 1) a->ver[vn++] = *p; p++; }
        while (*p && *p != ')') p++;
        if (*p == ')') p++;
    }
    while (*p == ' ') p++;
    while (*p == '[' || *p == '<') {                           /* [arch list] and <build profile> */
        char close = *p == '[' ? ']' : '>';
        const char *e = strchr(p, close);
        if (!e) break;
        if (*p == '[') {
            bool listed = false, negated = false, mentions_amd64 = false;
            for (const char *w = p + 1; w < e;) {
                while (w < e && *w == ' ') w++;
                bool neg = *w == '!';
                if (neg) w++;
                const char *we = w;
                while (we < e && *we != ' ') we++;
                if ((size_t)(we - w) == 5 && !strncmp(w, "amd64", 5)) { mentions_amd64 = true; if (neg) negated = true; }
                if (!neg && we > w) listed = true;
                w = we;
            }
            if (negated) a->skip = true;
            else if (listed && !mentions_amd64) a->skip = true;
        }
        p = e + 1;
        while (*p == ' ') p++;
    }
    *group_end = true;
    if (*p == '|') { *group_end = false; p++; }
    while (*p == ' ') p++;
    if (*p == ',') p++;
    *pp = p;
    return a->name[0] != 0 || true;
}

static bool rel_ok(const char *have, char op, const char *want)
{
    if (!op) return true;
    int c = deb_ver_cmp(have, want);
    switch (op) {
    case '<': return c < 0;
    case 'l': return c <= 0;
    case '=': return c == 0;
    case 'g': return c >= 0;
    default: return c > 0;
    }
}

struct rctx {
    const struct deb_hooks *h;
    uint8_t *state;                 /* per package: 0 untouched, 1 being resolved, 2 planned */
    struct deb_plan *plan;
    int depth;
};

static bool plan_add(struct deb_plan *plan, int idx)
{
    if (plan->n == plan->cap) {
        int ncap = plan->cap ? plan->cap * 2 : 32;
        struct deb_step *ns = krealloc(plan->steps, (size_t)ncap * sizeof(*ns));
        if (!ns) return false;
        plan->steps = ns;
        plan->cap = ncap;
    }
    struct deb_step *s = &plan->steps[plan->n++];
    memset(s, 0, sizeof(*s));
    strlcpy(s->name, S(P[idx].name), sizeof(s->name));
    strlcpy(s->version, S(P[idx].version), sizeof(s->version));
    strlcpy(s->repo, repo_names[P[idx].repo & 15], sizeof(s->repo));
    s->index = (uint32_t)idx;
    s->size = P[idx].size;
    s->installed_kb = P[idx].installed_kb;
    plan->download += s->size;
    plan->installed_kb += s->installed_kb;
    return true;
}

static bool satisfied_already(struct rctx *rc, const struct dep_alt *a)
{
    if (rc->h && rc->h->assumed && rc->h->assumed(a->name)) return true;
    char iv[64];
    if (rc->h && rc->h->installed && rc->h->installed(a->name, iv, sizeof(iv)) && rel_ok(iv, a->op, a->ver)) return true;
    int i = find_name(a->name);
    if (i >= 0 && rc->state[i] && rel_ok(S(P[i].version), a->op, a->ver)) return true;
    /* a package already planned or installed that provides it */
    int f = prov_first(a->name);
    for (int k = f; f >= 0 && k < npv && !strcmp(S(PV[k].name), a->name); k++) {
        if (rc->state[PV[k].pkg]) return true;
        if (rc->h && rc->h->installed && rc->h->installed(S(P[PV[k].pkg].name), iv, sizeof(iv))) return true;
    }
    return false;
}

static int candidate_for(struct rctx *rc, const struct dep_alt *a)
{
    int i = find_name(a->name);
    if (i >= 0 && rel_ok(S(P[i].version), a->op, a->ver)) return i;
    int f = prov_first(a->name), best = -1;
    for (int k = f; f >= 0 && k < npv && !strcmp(S(PV[k].name), a->name); k++) {
        int c = (int)PV[k].pkg;
        if (best < 0 || P[c].prio < P[best].prio || (P[c].prio == P[best].prio && strcmp(S(P[c].name), S(P[best].name)) < 0)) best = c;
    }
    (void)rc;
    return best;
}

static bool resolve_pkg(struct rctx *rc, int idx);

static bool resolve_deps(struct rctx *rc, int idx)
{
    const char *p = S(P[idx].depends);
    /* dependency chains are long (a desktop program easily goes 40 packages deep): keep this off the stack */
    struct dep_alt *alts = kmalloc(16 * sizeof(struct dep_alt));
    if (!alts) return false;
    bool all_ok = true;
    for (;;) {
        int na = 0;
        bool end = false, any = false;
        while (!end) {
            struct dep_alt a;
            bool ge = true;
            if (!dep_next(&p, &a, &ge)) { end = true; break; }
            any = true;
            if (na < 16) alts[na++] = a;
            if (ge) break;
        }
        if (!any) break;
        /* satisfied by something we have already? */
        bool done = false;
        int usable = 0;
        for (int i = 0; i < na && !done; i++) {
            if (alts[i].skip) continue;
            usable++;
            if (satisfied_already(rc, &alts[i])) done = true;
        }
        if (!usable) { if (end) break; continue; }
        for (int i = 0; i < na && !done; i++) {
            if (alts[i].skip) continue;
            int c = candidate_for(rc, &alts[i]);
            if (c < 0) continue;
            if (rc->state[c] == 1) { done = true; break; }               /* a cycle: it will be there */
            if (resolve_pkg(rc, c)) done = true;
        }
        if (!done) {
            all_ok = false;
            rc->plan->missing++;
            if (!rc->plan->error[0]) {
                const struct dep_alt *a = &alts[0];
                for (int i = 0; i < na; i++) if (!alts[i].skip) { a = &alts[i]; break; }
                snprintf(rc->plan->error, sizeof(rc->plan->error), "%s needs %s%s%s%s%s, which no archive offers", S(P[idx].name), a->name,
                         a->op ? " (" : "", a->op ? (a->op == 'g' ? ">= " : a->op == 'l' ? "<= " : a->op == '=' ? "= " : a->op == '<' ? "<< " : ">> ") : "",
                         a->ver, a->op ? ")" : "");
            }
        }
        if (end) break;
    }
    kfree(alts);
    return all_ok;
}

static bool resolve_pkg(struct rctx *rc, int idx)
{
    if (rc->state[idx] == 2) return true;
    if (rc->state[idx] == 1) return true;
    if (++rc->depth > 200) { rc->depth--; return false; }
    rc->state[idx] = 1;
    bool ok = resolve_deps(rc, idx);
    rc->depth--;
    rc->state[idx] = 2;
    if (!plan_add(rc->plan, idx)) return false;
    return ok;
}

bool deb_resolve(const char *name, const struct deb_hooks *h, struct deb_plan *plan)
{
    memset(plan, 0, sizeof(*plan));
    int idx = find_name(name);
    if (idx < 0) {
        int f = prov_first(name);
        if (f >= 0) idx = (int)PV[f].pkg;
    }
    if (idx < 0) { snprintf(plan->error, sizeof(plan->error), "there is no package called \"%s\"", name); return false; }
    struct rctx rc = { h, kzalloc((size_t)np + 1), plan, 0 };
    if (!rc.state) { strlcpy(plan->error, "out of memory", sizeof(plan->error)); return false; }
    prov_build();
    char iv[64];
    bool top_installed = h && h->installed && h->installed(S(P[idx].name), iv, sizeof(iv)) && deb_ver_cmp(iv, S(P[idx].version)) >= 0;
    bool ok;
    if (top_installed) ok = true;
    else ok = resolve_pkg(&rc, idx);
    kfree(rc.state);
    if (!ok && !plan->error[0]) strlcpy(plan->error, "the dependencies could not be worked out", sizeof(plan->error));
    return ok;
}

void deb_plan_free(struct deb_plan *p)
{
    kfree(p->steps);
    memset(p, 0, sizeof(*p));
}

/* which packages of the lists depend directly on `name` (among those that are installed: the caller filters) */
int deb_reverse_deps(const char *name, char names[][64], int max)
{
    int n = 0;
    for (int i = 0; i < np && n < max; i++) {
        const char *p = S(P[i].depends);
        struct dep_alt a;
        bool ge;
        while (dep_next(&p, &a, &ge)) {
            if (!strcmp(a.name, name)) { strlcpy(names[n++], S(P[i].name), 64); break; }
        }
    }
    return n;
}

bool deb_depends_on(const char *package, const char *dep)
{
    int i = find_name(package);
    if (i < 0) return false;
    const char *p = S(P[i].depends);
    struct dep_alt a;
    bool ge;
    while (dep_next(&p, &a, &ge)) {
        if (!strcmp(a.name, dep)) return true;
        /* a package that provides the name counts, too */
        int j = find_name(a.name);
        if (j < 0) {
            int f = prov_first(a.name);
            for (int k = f; f >= 0 && k < npv && !strcmp(S(PV[k].name), a.name); k++)
                if (!strcmp(S(P[PV[k].pkg].name), dep)) return true;
        }
    }
    return false;
}
