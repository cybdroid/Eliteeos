/*
 * Style sheets: the selectors and properties that decide what a page looks
 * like (type, class, id and attribute selectors, descendants and children,
 * the box model, colours, fonts, display, simple flex), custom properties,
 * and the built-in style of every element. Rules with selectors that are not
 * understood are left out.
 */
#include <gfx.h>
#include "internal.h"

/* ---------------------------------------------------------------- colours */

static const struct { const char *n; color_t c; } named[] = {
    { "black", 0x000000 }, { "white", 0xFFFFFF }, { "red", 0xFF0000 }, { "green", 0x008000 }, { "blue", 0x0000FF },
    { "yellow", 0xFFFF00 }, { "orange", 0xFFA500 }, { "purple", 0x800080 }, { "gray", 0x808080 }, { "grey", 0x808080 },
    { "silver", 0xC0C0C0 }, { "maroon", 0x800000 }, { "olive", 0x808000 }, { "lime", 0x00FF00 }, { "aqua", 0x00FFFF },
    { "cyan", 0x00FFFF }, { "teal", 0x008080 }, { "navy", 0x000080 }, { "fuchsia", 0xFF00FF }, { "magenta", 0xFF00FF },
    { "darkgray", 0xA9A9A9 }, { "darkgrey", 0xA9A9A9 }, { "lightgray", 0xD3D3D3 }, { "lightgrey", 0xD3D3D3 },
    { "dimgray", 0x696969 }, { "whitesmoke", 0xF5F5F5 }, { "gainsboro", 0xDCDCDC }, { "darkblue", 0x00008B },
    { "darkred", 0x8B0000 }, { "darkgreen", 0x006400 }, { "lightblue", 0xADD8E6 }, { "lightgreen", 0x90EE90 },
    { "lightyellow", 0xFFFFE0 }, { "pink", 0xFFC0CB }, { "brown", 0xA52A2A }, { "gold", 0xFFD700 },
    { "indigo", 0x4B0082 }, { "violet", 0xEE82EE }, { "crimson", 0xDC143C }, { "coral", 0xFF7F50 },
    { "tomato", 0xFF6347 }, { "beige", 0xF5F5DC }, { "ivory", 0xFFFFF0 }, { "khaki", 0xF0E68C },
    { "steelblue", 0x4682B4 }, { "royalblue", 0x4169E1 }, { "slategray", 0x708090 }, { "darkorange", 0xFF8C00 },
};

static int hexv(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* a number with an optional fraction, times 100; returns the characters read */
static int number100(const char *s, long *out)
{
    int i = 0;
    bool neg = false, any = false;
    if (s[i] == '-' || s[i] == '+') neg = s[i++] == '-';
    long v = 0;
    while (isdigit((unsigned char)s[i])) { if (v < 1000000) v = v * 10 + (s[i] - '0'); i++; any = true; }
    v *= 100;
    if (s[i] == '.') {
        i++;
        int scale = 10;
        while (isdigit((unsigned char)s[i])) { v += (s[i] - '0') * scale; scale /= 10; i++; any = true; }
    }
    if (!any) return 0;
    *out = neg ? -v : v;
    return i;
}

static bool word_is(const char *s, const char *w)
{
    size_t l = strlen(w);
    return !strncasecmp(s, w, l) && (!s[l] || s[l] == ' ' || s[l] == ',' || s[l] == ';' || s[l] == ')' || s[l] == '!');
}

/* the first colour in s: #rgb, #rrggbb, rgb(), hsl() is not read, or a name. Fully clear colours give 0. */
bool css_color(const char *s, color_t *out)
{
    while (*s == ' ') s++;
    if (*s == '#') {
        int v[8], k = 0;
        while (k < 8 && hexv(s[1 + k]) >= 0) { v[k] = hexv(s[1 + k]); k++; }
        if (k == 3 || k == 4) *out = 0xFF000000u | (uint32_t)(v[0] * 17) << 16 | (uint32_t)(v[1] * 17) << 8 | (uint32_t)(v[2] * 17);
        else if (k == 6 || k == 8)
            *out = 0xFF000000u | (uint32_t)(v[0] * 16 + v[1]) << 16 | (uint32_t)(v[2] * 16 + v[3]) << 8 | (uint32_t)(v[4] * 16 + v[5]);
        else return false;
        if ((k == 4 && !v[3]) || (k == 8 && !v[6] && !v[7])) *out = 0;
        return true;
    }
    if (!strncasecmp(s, "rgb", 3)) {
        const char *p = strchr(s, '(');
        if (!p) return false;
        p++;
        long c[4] = { 0, 0, 0, 100 };
        for (int i = 0; i < 4; i++) {
            while (*p == ' ' || *p == ',' || *p == '/') p++;
            long v;
            int n = number100(p, &v);
            if (!n) { if (i < 3) return false; break; }
            p += n;
            if (*p == '%') { p++; v = i < 3 ? v * 255 / 100 : v / 100; }
            c[i] = v;
        }
        *out = c[3] < 5 ? 0 : 0xFF000000u | (uint32_t)CLAMP(c[0] / 100, 0, 255) << 16 | (uint32_t)CLAMP(c[1] / 100, 0, 255) << 8 |
               (uint32_t)CLAMP(c[2] / 100, 0, 255);
        return true;
    }
    if (word_is(s, "transparent")) { *out = 0; return true; }
    for (unsigned i = 0; i < ARRAY_SIZE(named); i++)
        if (word_is(s, named[i].n)) { *out = 0xFF000000u | named[i].c; return true; }
    return false;
}

/* ---------------------------------------------------------------- parsing */

static uint32_t hash(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n && s[i]; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

static size_t ident_len(const char *s, const char *end)
{
    const char *p = s;
    while (p < end && (isalnum((unsigned char)*p) || *p == '-' || *p == '_' || (uint8_t)*p >= 0x80 || (*p == '\\' && p + 1 < end))) {
        if (*p == '\\') p++;
        p++;
    }
    return (size_t)(p - s);
}

static char *ident(struct web_doc *d, const char *s, size_t n)
{
    char *o = arena_alloc(&d->mem, n + 1);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) if (s[i] != '\\') o[k++] = s[i];
    return o;
}

/* one selector (no commas); NULL if it uses something that is not supported */
static struct rule *selector(struct web_doc *d, const char *s, const char *end)
{
    struct simple parts[8];
    uint8_t child[8];
    int n = 0;
    uint32_t spec = 0;
    bool want_child = false;
    while (s < end) {
        while (s < end && isspace((unsigned char)*s)) s++;
        if (s >= end) break;
        if (*s == '>') { want_child = true; s++; continue; }
        if (*s == '+' || *s == '~') return NULL;
        if (n == 8) return NULL;
        struct simple *p = &parts[n];
        memset(p, 0, sizeof(*p));
        bool any = false;
        while (s < end && !isspace((unsigned char)*s) && *s != '>' && *s != '+' && *s != '~') {
            if (*s == '*') { s++; any = true; continue; }
            if (*s == '.' || *s == '#') {
                size_t l = ident_len(s + 1, end);
                if (!l) return NULL;
                char *name = ident(d, s + 1, l);
                if (!name) return NULL;
                if (*s == '#') { p->id = name; spec += 1 << 16; }
                else if (p->ncls < 4) { p->cls[p->ncls++] = name; spec += 1 << 8; }
                else return NULL;
                s += 1 + l;
            } else if (*s == ':') {
                s++;
                size_t l = ident_len(s, end);
                if (l == 4 && !strncasecmp(s, "link", 4)) p->flags |= SF_LINK;
                else if (l == 4 && !strncasecmp(s, "root", 4)) p->flags |= SF_ROOT;
                else if (l == 11 && !strncasecmp(s, "first-child", 11)) p->flags |= SF_FIRST;
                else if (l == 10 && !strncasecmp(s, "last-child", 10)) p->flags |= SF_LAST;
                else return NULL;               /* :hover, ::before and the rest never match here */
                s += l;
                spec += 1 << 8;
            } else if (*s == '[') {
                s++;
                size_t l = ident_len(s, end);
                if (!l) return NULL;
                p->attr = ident(d, s, l);
                s += l;
                if (s < end && *s == '=') {
                    s++;
                    char q = s < end && (*s == '"' || *s == '\'') ? *s++ : 0;
                    const char *v = s;
                    while (s < end && *s != (q ? q : ']')) s++;
                    p->attr_value = arena_str(&d->mem, v, (size_t)(s - v));
                    if (q && s < end) s++;
                }
                if (s >= end || *s != ']') return NULL;
                s++;
                spec += 1 << 8;
            } else {
                size_t l = ident_len(s, end);
                if (!l) return NULL;
                char *name = ident(d, s, l);
                if (!name) return NULL;
                for (char *c = name; *c; c++) *c = (char)tolower((unsigned char)*c);
                p->name = name;
                p->tag = (uint8_t)tag_of(name);
                spec += 1;
                s += l;
            }
            any = true;
        }
        if (!any) return NULL;
        if (n && want_child) child[n - 1] = 1;
        else if (n) child[n - 1] = 0;
        want_child = false;
        n++;
    }
    if (!n) return NULL;
    struct rule *r = arena_alloc(&d->mem, sizeof(*r));
    if (!r) return NULL;
    r->parts = arena_alloc(&d->mem, sizeof(*parts) * (size_t)n);
    r->child = arena_alloc(&d->mem, (size_t)n);
    if (!r->parts || !r->child) return NULL;
    memcpy(r->parts, parts, sizeof(*parts) * (size_t)n);
    memcpy(r->child, child, (size_t)n);
    r->nparts = n;
    r->spec = spec;
    return r;
}

static void add_var(struct web_doc *d, const char *name, const char *value)
{
    uint32_t h = hash(name, 255) % 64;
    for (struct var *v = d->sheet.vars[h]; v; v = v->next)
        if (!strcmp(v->name, name)) { v->value = value; return; }
    struct var *v = arena_alloc(&d->mem, sizeof(*v));
    if (!v) return;
    v->name = name;
    v->value = value;
    v->next = d->sheet.vars[h];
    d->sheet.vars[h] = v;
}

/* "name: value; ..." between s and end; custom properties are remembered for the whole page */
static struct decl *declarations(struct web_doc *d, const char *s, const char *end, bool vars)
{
    struct decl *first = NULL, **tail = &first;
    while (s < end) {
        while (s < end && (isspace((unsigned char)*s) || *s == ';')) s++;
        const char *ns = s;
        while (s < end && *s != ':' && *s != ';' && *s != '{') s++;
        if (s >= end) break;
        if (*s != ':') { s++; continue; }
        const char *ne = s;
        while (ne > ns && isspace((unsigned char)ne[-1])) ne--;
        s++;
        while (s < end && isspace((unsigned char)*s)) s++;
        const char *vs = s;
        int depth = 0;
        char quote = 0;
        for (; s < end; s++) {
            if (quote) { if (*s == quote) quote = 0; }
            else if (*s == '"' || *s == '\'') quote = *s;
            else if (*s == '(') depth++;
            else if (*s == ')') depth--;
            else if (*s == ';' && depth <= 0) break;
        }
        const char *ve = s;
        while (ve > vs && isspace((unsigned char)ve[-1])) ve--;
        uint8_t important = 0;
        for (const char *p = ve; p > vs; p--)
            if (p[-1] == '!') { important = 1; ve = p - 1; while (ve > vs && isspace((unsigned char)ve[-1])) ve--; break; }
        if (ne == ns || ve == vs || ne - ns > 80 || ve - vs > 2000) continue;
        char *name = arena_str(&d->mem, ns, (size_t)(ne - ns));
        char *value = arena_str(&d->mem, vs, (size_t)(ve - vs));
        if (!name || !value) break;
        if (name[0] == '-' && name[1] == '-') {
            if (vars) add_var(d, name, value);
            continue;
        }
        for (char *c = name; *c; c++) *c = (char)tolower((unsigned char)*c);
        struct decl *x = arena_alloc(&d->mem, sizeof(*x));
        if (!x) break;
        x->name = name;
        x->value = value;
        x->important = important;
        *tail = x;
        tail = &x->next;
    }
    return first;
}

static void file_rule(struct web_doc *d, struct rule *r)
{
    struct simple *k = &r->parts[r->nparts - 1];
    struct rule **bucket = k->id ? &d->sheet.by_id[hash(k->id, 255) % B_ID]
                         : k->ncls ? &d->sheet.by_class[hash(k->cls[0], 255) % B_CLASS]
                         : k->tag ? &d->sheet.by_tag[k->tag] : &d->sheet.any;
    r->next = *bucket;
    *bucket = r;
    d->sheet.nrules++;
}

/* does "@media <query>" hold for a screen about this wide? */
static bool media_holds(const char *s, const char *end, int width)
{
    char q[200];
    size_t n = MIN((size_t)(end - s), sizeof(q) - 1);
    memcpy(q, s, n);
    q[n] = 0;
    /* any of the comma separated queries */
    for (char *part = q; part;) {
        char *next = strchr(part, ',');
        if (next) *next++ = 0;
        bool ok = !strstr_ci(part, "print") && !strstr_ci(part, "speech") && !strstr_ci(part, "not ") &&
                  !strstr_ci(part, "prefers-color-scheme: dark") && !strstr_ci(part, "prefers-color-scheme:dark") &&
                  !strstr_ci(part, "prefers-reduced-motion: reduce");
        for (char *p = part; ok && (p = strstr_ci(p, "-width")) != NULL; p += 6) {
            bool min = p >= part + 3 && !strncasecmp(p - 3, "min", 3), max = p >= part + 3 && !strncasecmp(p - 3, "max", 3);
            const char *v = p + 6;
            while (*v == ' ' || *v == ':') v++;
            long x;
            int len = number100(v, &x);
            if (!len) continue;
            if (!strncasecmp(v + len, "em", 2) || !strncasecmp(v + len, "rem", 3)) x *= 16;
            x /= 100;
            if (min && width < x) ok = false;
            if (max && width > x) ok = false;
        }
        if (ok) return true;
        part = next;
    }
    return false;
}

/* skips a { } block, s pointing at '{'; returns the position of the matching '}' */
static const char *block_end(const char *s, const char *end)
{
    int depth = 0;
    char quote = 0;
    for (; s < end; s++) {
        if (quote) { if (*s == quote) quote = 0; else if (*s == '\\' && s + 1 < end) s++; }
        else if (*s == '"' || *s == '\'') quote = *s;
        else if (*s == '{') depth++;
        else if (*s == '}' && !--depth) return s;
    }
    return end;
}

static void rules(struct web_doc *d, const char *s, const char *end, uint32_t *order, int depth)
{
    int width = d->width > 0 ? d->width : 1024;
    while (s < end && d->sheet.nrules < 12000) {
        while (s < end && (isspace((unsigned char)*s) || *s == '}' || *s == ';')) s++;
        if (end - s > 3 && (!memcmp(s, "<!-", 3) || !memcmp(s, "-->", 3))) { s += 3; continue; }
        const char *prelude = s;
        while (s < end && *s != '{' && !(*s == ';' && *prelude == '@')) s++;
        if (s >= end) break;
        if (*s == ';') { s++; continue; }                        /* @import, @charset */
        const char *close = block_end(s, end);
        const char *body = s + 1;
        if (*prelude == '@') {
            if (!strncasecmp(prelude, "@media", 6) && depth < 3 && media_holds(prelude + 6, s, width))
                rules(d, body, close, order, depth + 1);
            else if (!strncasecmp(prelude, "@layer", 6) && depth < 3)
                rules(d, body, close, order, depth + 1);
        } else {
            bool root = false;
            for (const char *p = prelude; p + 4 <= s; p++)
                if (!strncasecmp(p, ":root", 5) || !strncasecmp(p, "html", 4) || !strncasecmp(p, "body", 4) || *p == '*') root = true;
            struct decl *decls = declarations(d, body, close, root);
            const char *a = prelude;
            int par = 0;
            for (const char *p = prelude; decls && p <= s; p++) {
                if (p < s && *p == '(') par++;
                if (p < s && *p == ')') par--;
                if (p < s && (*p != ',' || par)) continue;
                struct rule *r = selector(d, a, p);
                if (r) {
                    r->decls = decls;
                    r->order = (*order)++;
                    file_rule(d, r);
                }
                a = p + 1;
            }
        }
        s = close < end ? close + 1 : end;
    }
}

void css_parse(struct web_doc *d, const char *css, size_t n, int slot)
{
    /* comments away first */
    char *t = kmalloc(n + 1);
    if (!t) return;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (css[i] == '/' && i + 1 < n && css[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(css[i] == '*' && css[i + 1] == '/')) i++;
            i++;
            t[k++] = ' ';
            continue;
        }
        t[k++] = css[i];
    }
    uint32_t order = (uint32_t)slot << 20;
    rules(d, t, t + k, &order, 0);
    kfree(t);
    d->dirty = d->restyle = true;
}

/* ---------------------------------------------------------------- values */

struct sctx { struct web_doc *d; int root_size; };

/* replaces var(--x, fallback) by its value */
static const char *expand(struct web_doc *d, const char *v, char *buf, size_t cap, int depth)
{
    if (!strstr(v, "var(")) return v;
    if (depth > 4) return "";
    size_t o = 0;
    for (const char *s = v; *s && o + 1 < cap;) {
        if (strncmp(s, "var(", 4)) { buf[o++] = *s++; continue; }
        s += 4;
        while (*s == ' ') s++;
        const char *ns = s;
        while (*s && *s != ',' && *s != ')' && *s != ' ') s++;
        size_t nl = (size_t)(s - ns);
        while (*s == ' ') s++;
        const char *fb = NULL, *fe = NULL;
        if (*s == ',') {
            s++;
            while (*s == ' ') s++;
            fb = s;
            int par = 0;
            while (*s && (par || *s != ')')) { par += *s == '(' ? 1 : *s == ')' ? -1 : 0; s++; }
            fe = s;
        }
        while (*s && *s != ')') s++;
        if (*s) s++;
        const char *found = NULL;
        char name[96];
        if (nl < sizeof(name)) {
            memcpy(name, ns, nl);
            name[nl] = 0;
            for (struct var *x = d->sheet.vars[hash(name, 255) % 64]; x; x = x->next)
                if (!strcmp(x->name, name)) { found = x->value; break; }
        }
        char one[160], two[160];
        if (!found && fb) {
            size_t l = MIN((size_t)(fe - fb), sizeof(one) - 1);
            memcpy(one, fb, l);
            one[l] = 0;
            found = one;
        }
        if (found) o += strlcpy(buf + o, expand(d, found, two, sizeof(two), depth + 1), cap - o);
        if (o >= cap) o = cap - 1;
    }
    buf[o] = 0;
    return buf;
}

/* a length in px. *pct receives a percentage instead when there is one (and pct is wanted). */
static bool length(const char *s, int em, int root, int *px, int *pct)
{
    while (*s == ' ') s++;
    long v;
    int n = number100(s, &v);
    if (!n) return false;
    const char *u = s + n;
    long r;
    if (*u == '%') {
        if (pct) { *pct = (int)(v / 100); return true; }
        return false;
    }
    if (!strncasecmp(u, "rem", 3)) r = v * root / 100;
    else if (!strncasecmp(u, "em", 2)) r = v * em / 100;
    else if (!strncasecmp(u, "ex", 2) || !strncasecmp(u, "ch", 2)) r = v * em / 200;
    else if (!strncasecmp(u, "pt", 2)) r = v * 4 / 300;
    else if (!strncasecmp(u, "vw", 2) || !strncasecmp(u, "vh", 2)) return false;
    else r = v / 100;                                             /* px, or a bare number */
    *px = (int)CLAMP(r, -30000, 30000);
    return true;
}

/* the next space separated word, keeping (...) together */
static const char *next_word(const char *s, char *out, size_t n)
{
    while (*s == ' ') s++;
    if (!*s) return NULL;
    size_t o = 0;
    int par = 0;
    while (*s && (par || *s != ' ')) {
        par += *s == '(' ? 1 : *s == ')' ? -1 : 0;
        if (o + 1 < n) out[o++] = *s;
        s++;
    }
    out[o] = 0;
    return s;
}

/* margin / padding with one to four values */
static void box4(const char *v, struct style *st, bool margin, int root)
{
    int16_t val[4];
    bool is_auto[4] = { false };
    char w[64];
    int n = 0;
    for (const char *s = v; n < 4 && (s = next_word(s, w, sizeof(w))) != NULL;) {
        int px = 0;
        if (!strcasecmp(w, "auto")) { is_auto[n] = true; val[n++] = 0; continue; }
        if (!length(w, st->size, root, &px, NULL)) px = 0;
        val[n++] = (int16_t)CLAMP(px, margin ? -40 : 0, 400);
    }
    if (!n) return;
    int map[4] = { 0, n > 1 ? 1 : 0, n > 2 ? 2 : 0, n > 3 ? 3 : n > 1 ? 1 : 0 };
    for (int i = 0; i < 4; i++) {
        if (margin) st->m[i] = val[map[i]]; else st->p[i] = val[map[i]];
    }
    if (margin) { st->auto_r = is_auto[map[1]]; st->auto_l = is_auto[map[3]]; }
}

static void border(const char *v, struct style *st, int side, int root)
{
    char w[64];
    int width = -1;
    bool none = false;
    color_t c;
    for (const char *s = v; (s = next_word(s, w, sizeof(w))) != NULL;) {
        int px;
        if (!strcasecmp(w, "none") || !strcasecmp(w, "hidden")) none = true;
        else if (!strcasecmp(w, "thin")) width = 1;
        else if (!strcasecmp(w, "medium")) width = 2;
        else if (!strcasecmp(w, "thick")) width = 4;
        else if (css_color(w, &c)) { if (c) st->bc = c; else none = true; }
        else if (length(w, st->size, root, &px, NULL)) width = px;
        else if (!strcasecmp(w, "solid") || !strcasecmp(w, "dashed") || !strcasecmp(w, "dotted") || !strcasecmp(w, "double")) {
            if (width < 0) width = 1;
        }
    }
    if (none) width = 0;
    if (width < 0) return;
    for (int i = 0; i < 4; i++)
        if (side < 0 || side == i) st->bw[i] = (uint8_t)CLAMP(width, 0, 12);
}

static void font_size(const char *v, struct style *st, int parent, int root)
{
    static const struct { const char *n; int px; } kw[] = {
        { "xx-small", 10 }, { "x-small", 11 }, { "small", 13 }, { "medium", 16 }, { "large", 18 },
        { "x-large", 24 }, { "xx-large", 32 }, { "xxx-large", 40 },
    };
    for (unsigned i = 0; i < ARRAY_SIZE(kw); i++)
        if (word_is(v, kw[i].n)) { st->size = (uint16_t)kw[i].px; return; }
    if (word_is(v, "smaller")) { st->size = (uint16_t)MAX(parent * 5 / 6, 9); return; }
    if (word_is(v, "larger")) { st->size = (uint16_t)(parent * 6 / 5); return; }
    int px, pct;
    pct = -1;
    if (!length(v, parent, root, &px, &pct)) return;
    if (pct >= 0) px = parent * pct / 100;
    if (px > 0) st->size = (uint16_t)CLAMP(px, 9, 64);
}

static int side_of(const char *s)
{
    return !strncmp(s, "top", 3) ? 0 : !strncmp(s, "right", 5) ? 1 : !strncmp(s, "bottom", 6) ? 2 : !strncmp(s, "left", 4) ? 3 : -1;
}

static void apply(struct sctx *c, struct style *st, const struct style *parent, const char *name, const char *raw, bool *off_screen)
{
    char buf[256];
    const char *v = expand(c->d, raw, buf, sizeof(buf), 0);
    while (*v == ' ') v++;
    if (!*v) return;
    int px = 0, pct = -1, root = c->root_size;
    color_t col;
    if (!strcmp(name, "display")) {
        static const struct { const char *n; int d; } kinds[] = {
            { "none", D_NONE }, { "block", D_BLOCK }, { "inline-block", D_INLINE_BLOCK }, { "inline-flex", D_INLINE_BLOCK },
            { "inline-table", D_INLINE_BLOCK }, { "inline-grid", D_INLINE_BLOCK }, { "inline", D_INLINE },
            { "list-item", D_LIST_ITEM }, { "flex", D_FLEX }, { "grid", D_BLOCK }, { "flow-root", D_BLOCK },
            { "table-row-group", D_ROW_GROUP }, { "table-header-group", D_ROW_GROUP }, { "table-footer-group", D_ROW_GROUP },
            { "table-row", D_ROW }, { "table-cell", D_CELL }, { "table-caption", D_CAPTION }, { "table", D_TABLE },
            { "contents", D_INLINE },
        };
        for (unsigned i = 0; i < ARRAY_SIZE(kinds); i++)
            if (word_is(v, kinds[i].n)) { st->display = (uint8_t)kinds[i].d; return; }
    } else if (!strcmp(name, "visibility")) {
        st->hidden = word_is(v, "hidden") || word_is(v, "collapse");
    } else if (!strcmp(name, "opacity")) {
        long o;
        if (number100(v, &o) && o == 0) st->hidden = 1;
    } else if (!strcmp(name, "color")) {
        if (css_color(v, &col) && col) st->color = col;
        else if (word_is(v, "inherit")) st->color = parent->color;
    } else if (!strcmp(name, "background-color")) {
        if (css_color(v, &col)) st->bg = col;
    } else if (!strcmp(name, "background")) {
        char w[160];
        if (word_is(v, "none")) st->bg = 0;
        for (const char *s = v; (s = next_word(s, w, sizeof(w))) != NULL;) {
            const char *g = strstr(w, "gradient(");              /* a gradient: take its first colour */
            if (g) { g = strchr(g, ','); if (g && css_color(g + 1, &col)) st->bg = col; break; }
            if (css_color(w, &col)) { st->bg = col; break; }
        }
    } else if (!strcmp(name, "font-size")) {
        font_size(v, st, parent->size, root);
    } else if (!strcmp(name, "font-weight")) {
        long w;
        if (word_is(v, "bold") || word_is(v, "bolder")) st->bold = 1;
        else if (word_is(v, "normal") || word_is(v, "lighter")) st->bold = 0;
        else if (number100(v, &w)) st->bold = w >= 60000;
    } else if (!strcmp(name, "font-style")) {
        st->italic = word_is(v, "italic") || word_is(v, "oblique");
    } else if (!strcmp(name, "font-family")) {
        st->mono = strstr_ci(v, "monospace") || strstr_ci(v, "courier") || strstr_ci(v, "consolas");
    } else if (!strcmp(name, "font")) {
        char w[64];
        for (const char *s = v; (s = next_word(s, w, sizeof(w))) != NULL;) {
            if (!strcasecmp(w, "bold")) st->bold = 1;
            else if (!strcasecmp(w, "italic")) st->italic = 1;
            else if (isdigit((unsigned char)w[0]) && (strchr(w, 'p') || strchr(w, 'e') || strchr(w, '%'))) {
                char *slash = strchr(w, '/');
                if (slash) *slash = 0;
                font_size(w, st, parent->size, root);
            }
        }
        if (strstr_ci(v, "monospace")) st->mono = 1;
    } else if (!strcmp(name, "text-decoration") || !strcmp(name, "text-decoration-line")) {
        if (word_is(v, "none")) st->underline = st->strike = 0;
        if (strstr_ci(v, "underline")) st->underline = 1;
        if (strstr_ci(v, "line-through")) st->strike = 1;
    } else if (!strcmp(name, "text-transform")) {
        st->upper = word_is(v, "uppercase");
    } else if (!strcmp(name, "text-align")) {
        st->align = word_is(v, "center") || word_is(v, "-moz-center") || word_is(v, "-webkit-center") ? AL_CENTER
                  : word_is(v, "right") || word_is(v, "end") ? AL_RIGHT : AL_LEFT;
    } else if (!strcmp(name, "vertical-align")) {
        if (word_is(v, "top")) st->valign = 0;
        else if (word_is(v, "middle")) st->valign = 1;
        else if (word_is(v, "bottom")) st->valign = 2;
    } else if (!strcmp(name, "white-space")) {
        st->white = word_is(v, "nowrap") ? WS_NOWRAP : word_is(v, "pre") ? WS_PRE :
                    word_is(v, "pre-wrap") || word_is(v, "pre-line") || word_is(v, "break-spaces") ? WS_PRE_WRAP : WS_NORMAL_;
    } else if (!strcmp(name, "list-style") || !strcmp(name, "list-style-type")) {
        if (strstr_ci(v, "none")) st->list_type = LIST_NONE;
        else if (strstr_ci(v, "decimal")) st->list_type = LIST_NUMBER;
        else if (strstr_ci(v, "disc") || strstr_ci(v, "circle") || strstr_ci(v, "square")) st->list_type = LIST_DISC;
    } else if (!strcmp(name, "margin")) {
        box4(v, st, true, root);
    } else if (!strcmp(name, "padding")) {
        box4(v, st, false, root);
    } else if (!strncmp(name, "margin-", 7)) {
        int i = side_of(name + 7);
        if (!strncmp(name + 7, "inline-start", 12)) i = 3;
        if (i < 0) return;
        bool au = word_is(v, "auto");
        if (au) px = 0;
        else if (!length(v, st->size, root, &px, NULL)) return;
        st->m[i] = (int16_t)CLAMP(px, -40, 400);
        if (i == 3) st->auto_l = au;
        if (i == 1) st->auto_r = au;
    } else if (!strncmp(name, "padding-", 8)) {
        int i = side_of(name + 8);
        if (!strncmp(name + 8, "inline-start", 12)) i = 3;
        if (i >= 0 && length(v, st->size, root, &px, NULL)) st->p[i] = (int16_t)CLAMP(px, 0, 400);
    } else if (!strcmp(name, "border")) {
        border(v, st, -1, root);
    } else if (!strncmp(name, "border-", 7)) {
        int i = side_of(name + 7);
        if (i >= 0) {
            const char *rest = strchr(name + 7, '-');
            if (!rest) border(v, st, i, root);
            else if (!strcmp(rest, "-width") && length(v, st->size, root, &px, NULL)) st->bw[i] = (uint8_t)CLAMP(px, 0, 12);
            else if (!strcmp(rest, "-color") && css_color(v, &col) && col) st->bc = col;
        } else if (!strcmp(name, "border-color")) {
            if (css_color(v, &col) && col) st->bc = col;
        } else if (!strcmp(name, "border-width")) {
            if (length(v, st->size, root, &px, NULL)) for (int k = 0; k < 4; k++) st->bw[k] = (uint8_t)CLAMP(px, 0, 12);
        } else if (!strcmp(name, "border-style")) {
            if (word_is(v, "none")) memset(st->bw, 0, sizeof(st->bw));
        }
    } else if (!strcmp(name, "width") || !strcmp(name, "max-width") || !strcmp(name, "height")) {
        bool isw = name[0] == 'w', ish = name[0] == 'h';
        if (word_is(v, "auto") || word_is(v, "none")) {
            if (isw) { st->width = LEN_AUTO; st->width_pct = 0; }
            else if (ish) st->height = LEN_AUTO;
            else { st->max_width = LEN_AUTO; st->max_width_pct = 0; }
            return;
        }
        if (!length(v, st->size, root, &px, ish ? NULL : &pct)) return;
        if (ish) { st->height = (int16_t)CLAMP(px, 0, 4000); return; }
        if (isw) { st->width = pct >= 0 ? LEN_AUTO : (int16_t)CLAMP(px, 0, 8000); st->width_pct = (int16_t)(pct >= 0 ? MIN(pct, 100) : 0); }
        else { st->max_width = pct >= 0 ? LEN_AUTO : (int16_t)CLAMP(px, 0, 8000); st->max_width_pct = (int16_t)(pct >= 0 ? MIN(pct, 100) : 0); }
    } else if (!strcmp(name, "box-sizing")) {
        st->border_box = word_is(v, "border-box");
    } else if (!strcmp(name, "justify-content")) {
        st->justify = word_is(v, "center") ? JUSTIFY_CENTER : word_is(v, "flex-end") || word_is(v, "end") || word_is(v, "right") ? JUSTIFY_END :
                      !strncasecmp(v, "space-", 6) ? JUSTIFY_BETWEEN : JUSTIFY_START;
    } else if (!strcmp(name, "flex-direction")) {
        if (!strncasecmp(v, "column", 6) && st->display == D_FLEX) st->display = D_BLOCK;
    } else if (!strcmp(name, "flex-wrap")) {
        st->flex_wrap = !word_is(v, "nowrap");
    } else if (!strcmp(name, "gap") || !strcmp(name, "column-gap") || !strcmp(name, "grid-gap")) {
        if (length(v, st->size, root, &px, NULL)) st->gap = (int16_t)CLAMP(px, 0, 200);
    } else if (!strcmp(name, "left") || !strcmp(name, "top") || !strcmp(name, "text-indent")) {
        if (length(v, st->size, root, &px, NULL) && px <= -900) *off_screen = true;     /* text for screen readers only */
    } else if (!strcmp(name, "clip") || !strcmp(name, "clip-path")) {
        if (strstr(v, "rect(0") || strstr(v, "rect(1px") || strstr(v, "inset(50%")) *off_screen = true;
    }
}

/* ---------------------------------------------------------------- matching */

static bool has_class(const char *list, const char *cls)
{
    if (!list) return false;
    size_t l = strlen(cls);
    for (const char *p = list; (p = strstr(p, cls)) != NULL; p += 1)
        if ((p == list || isspace((unsigned char)p[-1])) && (!p[l] || isspace((unsigned char)p[l]))) return true;
    return false;
}

static bool match_simple(const struct node *n, const struct simple *s)
{
    if (s->name && (s->tag ? n->tag != s->tag : strcmp(n->name, s->name) != 0)) return false;
    if (s->id && (!n->id || strcmp(n->id, s->id))) return false;
    for (int i = 0; i < s->ncls; i++) if (!has_class(n->cls, s->cls[i])) return false;
    if (s->attr) {
        const char *v = node_attr(n, s->attr);
        if (!v || (s->attr_value && strcmp(v, s->attr_value))) return false;
    }
    if (s->flags & SF_LINK) if (n->tag != T_A || !node_attr(n, "href")) return false;
    if (s->flags & SF_ROOT) if (n->parent) return false;
    if (s->flags & SF_FIRST) {
        if (!n->parent) return false;
        for (const struct node *x = n->parent->first; x != n; x = x->next) if (!x->is_text) return false;
    }
    if (s->flags & SF_LAST) for (const struct node *x = n->next; x; x = x->next) if (!x->is_text) return false;
    return true;
}

static bool match(const struct node *n, const struct rule *r, int i)
{
    if (!match_simple(n, &r->parts[i])) return false;
    if (!i) return true;
    if (r->child[i - 1]) return n->parent && match(n->parent, r, i - 1);
    for (const struct node *a = n->parent; a; a = a->parent)
        if (match(a, r, i - 1)) return true;
    return false;
}

#define MAX_MATCH 192
struct matches { const struct rule *r[MAX_MATCH]; int n; };

static void collect(struct matches *m, const struct node *n, const struct rule *bucket)
{
    for (const struct rule *r = bucket; r && m->n < MAX_MATCH; r = r->next)
        if (match(n, r, r->nparts - 1)) m->r[m->n++] = r;
}

static void gather(struct web_doc *d, const struct node *n, struct matches *m)
{
    m->n = 0;
    struct sheet *s = &d->sheet;
    collect(m, n, s->any);
    if (n->tag) collect(m, n, s->by_tag[n->tag]);
    if (n->id) collect(m, n, s->by_id[hash(n->id, 255) % B_ID]);
    if (n->cls) {
        uint32_t seen[8];
        int ns = 0;
        for (const char *p = n->cls; *p;) {
            while (isspace((unsigned char)*p)) p++;
            const char *e = p;
            while (*e && !isspace((unsigned char)*e)) e++;
            if (e == p) break;
            uint32_t b = hash(p, (size_t)(e - p)) % B_CLASS;
            bool again = false;
            for (int i = 0; i < ns; i++) if (seen[i] == b) again = true;
            if (!again) { if (ns < 8) seen[ns++] = b; collect(m, n, s->by_class[b]); }
            p = e;
        }
    }
    /* weakest first: specificity, then the order they were written in */
    for (int i = 1; i < m->n; i++) {
        const struct rule *r = m->r[i];
        int j = i;
        while (j && (m->r[j - 1]->spec > r->spec || (m->r[j - 1]->spec == r->spec && m->r[j - 1]->order > r->order))) {
            m->r[j] = m->r[j - 1];
            j--;
        }
        m->r[j] = r;
    }
}

/* ---------------------------------------------------------------- built-in style */

static void margins(struct style *st, int top, int bottom) { st->m[0] = (int16_t)top; st->m[2] = (int16_t)bottom; }

static void element_defaults(struct web_doc *d, const struct node *n, struct style *st, const struct style *parent)
{
    int em = st->size;
    switch (n->tag) {
    case T_HEAD: case T_TITLE: case T_META: case T_LINK: case T_STYLE: case T_SCRIPT: case T_BASE: case T_TEMPLATE:
    case T_AREA: case T_SVG: case T_CANVAS: case T_COL: case T_COLGROUP:
        st->display = D_NONE;
        break;
    case T_HTML: case T_DIV: case T_FORM: case T_HEADER: case T_FOOTER: case T_NAV: case T_MAIN: case T_SECTION:
    case T_ARTICLE: case T_ASIDE: case T_FIGCAPTION: case T_ADDRESS: case T_DETAILS: case T_SUMMARY: case T_LEGEND:
    case T_OPTGROUP: case T_DT: case T_NOSCRIPT:
        st->display = D_BLOCK;
        if (n->tag == T_DT) st->bold = 1;
        if (n->tag == T_ADDRESS) st->italic = 1;
        break;
    case T_DIALOG:
        st->display = node_attr(n, "open") ? D_BLOCK : D_NONE;
        break;
    case T_BODY:
        st->display = D_BLOCK;
        st->m[0] = st->m[1] = st->m[2] = st->m[3] = 8;
        break;
    case T_P: st->display = D_BLOCK; margins(st, em, em); break;
    case T_DL: st->display = D_BLOCK; margins(st, em, em); break;
    case T_DD: st->display = D_BLOCK; st->m[3] = 32; break;
    case T_BLOCKQUOTE: case T_FIGURE: st->display = D_BLOCK; margins(st, em, em); st->m[1] = st->m[3] = 32; break;
    case T_FIELDSET:
        st->display = D_BLOCK;
        margins(st, 8, 8);
        for (int i = 0; i < 4; i++) { st->p[i] = 8; st->bw[i] = 1; }
        st->bc = 0xFFC9CDD8u;
        break;
    case T_H1: case T_H2: case T_H3: case T_H4: case T_H5: case T_H6: {
        static const int size[6] = { 200, 150, 120, 100, 85, 75 }, mar[6] = { 67, 75, 100, 130, 160, 200 };
        int k = n->tag - T_H1;
        st->display = D_BLOCK;
        st->size = (uint16_t)(parent->size * size[k] / 100);
        st->bold = 1;
        margins(st, st->size * mar[k] / 100, st->size * mar[k] / 100);
        break;
    }
    case T_UL: case T_OL: case T_MENU: {
        bool nested = false;
        for (const struct node *a = n->parent; a; a = a->parent) if (a->tag == T_UL || a->tag == T_OL) nested = true;
        st->display = D_BLOCK;
        margins(st, nested ? 0 : em, nested ? 0 : em);
        st->p[3] = 32;
        st->list_type = n->tag == T_OL ? LIST_NUMBER : LIST_DISC;
        break;
    }
    case T_LI: st->display = D_LIST_ITEM; break;
    case T_PRE: st->display = D_BLOCK; margins(st, em, em); st->mono = 1; st->white = WS_PRE; st->size = 14; break;
    case T_CODE: case T_KBD: case T_SAMP: case T_TT: st->mono = 1; if (st->size > 13) st->size = 14; break;
    case T_HR: st->display = D_BLOCK; margins(st, 8, 8); st->bw[0] = 1; st->bc = 0xFFC9CDD8u; break;
    case T_B: case T_STRONG: st->bold = 1; break;
    case T_I: case T_EM: case T_CITE: case T_VAR: case T_DFN: st->italic = 1; break;
    case T_U: case T_INS: st->underline = 1; break;
    case T_S: case T_STRIKE: case T_DEL: st->strike = 1; break;
    case T_SMALL: case T_SUB: case T_SUP: st->size = (uint16_t)MAX(parent->size * 5 / 6, 9); break;
    case T_BIG: st->size = (uint16_t)(parent->size * 6 / 5); break;
    case T_MARK: st->bg = 0xFFFFF176u; st->color = 0xFF000000u; break;
    case T_NOBR: st->white = WS_NOWRAP; break;
    case T_CENTER: st->display = D_BLOCK; st->align = AL_CENTER; break;
    case T_A:
        if (node_attr(n, "href")) {
            const char *link = d->body ? node_attr(d->body, "link") : NULL;
            color_t c;
            st->color = link && css_color(link, &c) ? c : 0xFF2F5BD8u;
            st->underline = 1;
        }
        break;
    case T_INPUT: {
        const char *t = node_attr(n, "type");
        st->display = t && !strcasecmp(t, "hidden") ? D_NONE : D_INLINE_BLOCK;
        break;
    }
    case T_BUTTON: case T_SELECT: case T_TEXTAREA: st->display = D_INLINE_BLOCK; break;
    case T_OPTION: st->display = D_NONE; break;
    case T_TABLE: st->display = D_TABLE; st->align = AL_LEFT; break;
    case T_CAPTION: st->display = D_CAPTION; st->align = AL_CENTER; break;
    case T_THEAD: case T_TBODY: case T_TFOOT: st->display = D_ROW_GROUP; break;
    case T_TR: st->display = D_ROW; break;
    case T_TD: case T_TH:
        st->display = D_CELL;
        st->valign = 1;
        for (int i = 0; i < 4; i++) st->p[i] = 2;
        if (n->tag == T_TH) { st->bold = 1; st->align = AL_CENTER; }
        break;
    case T_IFRAME: case T_VIDEO: case T_AUDIO: case T_OBJECT: st->display = D_NONE; break;
    default: break;
    }
}

/* the old HTML attributes many simple pages still use */
static void attribute_style(const struct node *n, struct style *st)
{
    color_t c;
    const char *v;
    if ((v = node_attr(n, "bgcolor")) && css_color(v, &c)) st->bg = c;
    if (n->tag == T_BODY && (v = node_attr(n, "text")) && css_color(v, &c)) st->color = c;
    if (n->tag == T_FONT) {
        if ((v = node_attr(n, "color")) && css_color(v, &c)) st->color = c;
        if ((v = node_attr(n, "size"))) {
            static const int px[7] = { 10, 13, 16, 18, 24, 32, 40 };
            int k = atoi(v);
            if (*v == '+' || *v == '-') k += 3;
            st->size = (uint16_t)px[CLAMP(k, 1, 7) - 1];
        }
    }
    if ((v = node_attr(n, "align")) && n->tag != T_IMG && n->tag != T_TABLE) {
        if (!strcasecmp(v, "center")) st->align = AL_CENTER;
        else if (!strcasecmp(v, "right")) st->align = AL_RIGHT;
        else if (!strcasecmp(v, "left")) st->align = AL_LEFT;
    }
    if (n->tag == T_TABLE) {
        if ((v = node_attr(n, "align")) && !strcasecmp(v, "center")) st->auto_l = st->auto_r = 1;
    }
    if (n->tag == T_TABLE || n->tag == T_TD || n->tag == T_TH || n->tag == T_IMG) {
        if ((v = node_attr(n, "width"))) {
            int k = atoi(v);
            if (strchr(v, '%')) st->width_pct = (int16_t)CLAMP(k, 0, 100);
            else if (k > 0) st->width = (int16_t)MIN(k, 8000);
        }
        if ((v = node_attr(n, "height")) && !strchr(v, '%') && atoi(v) > 0) st->height = (int16_t)MIN(atoi(v), 4000);
    }
    if ((n->tag == T_TD || n->tag == T_TH) && (v = node_attr(n, "valign"))) st->valign = !strcasecmp(v, "top") ? 0 : !strcasecmp(v, "bottom") ? 2 : 1;
    if ((n->tag == T_TD || n->tag == T_TH) && node_attr(n, "nowrap")) st->white = WS_NOWRAP;
    if (node_attr(n, "hidden")) st->display = D_NONE;
}

static void compute(struct sctx *c, struct node *n, const struct style *parent, struct matches *m)
{
    struct web_doc *d = c->d;
    struct style *st = arena_alloc(&d->lmem, sizeof(*st));
    if (!st) return;
    /* what passes down from the element around it */
    st->color = parent->color;
    st->size = parent->size;
    st->bold = parent->bold;
    st->italic = parent->italic;
    st->underline = parent->underline;
    st->strike = parent->strike;
    st->mono = parent->mono;
    st->hidden = parent->hidden;
    st->upper = parent->upper;
    st->white = parent->white;
    st->align = parent->align;
    st->list_type = parent->list_type;
    st->display = D_INLINE;
    st->width = st->max_width = st->height = LEN_AUTO;
    st->bc = 0xFF9AA0B0u;
    st->flex_wrap = 0;
    element_defaults(d, n, st, parent);
    attribute_style(n, st);
    if (n->tag == T_TD || n->tag == T_TH) {
        const struct node *t = n->parent;
        while (t && t->tag != T_TABLE) t = t->parent;
        const char *b = t ? node_attr(t, "border") : NULL, *pad = t ? node_attr(t, "cellpadding") : NULL;
        if (b && atoi(b) > 0) for (int i = 0; i < 4; i++) st->bw[i] = 1;
        if (pad) for (int i = 0; i < 4; i++) st->p[i] = (int16_t)CLAMP(atoi(pad), 0, 40);
    }

    gather(d, n, m);
    bool off_screen = false;
    const char *inl = node_attr(n, "style");
    struct decl *own = inl ? declarations(d, inl, inl + strlen(inl), false) : NULL;
    /* font size first: the other lengths in "em" refer to it */
    for (int important = 0; important < 2; important++) {
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < m->n; i++)
                for (const struct decl *x = m->r[i]->decls; x; x = x->next)
                    if (x->important == important && !strncmp(x->name, "font", 4) == !pass)
                        apply(c, st, parent, x->name, x->value, &off_screen);
            for (const struct decl *x = own; x; x = x->next)
                if (x->important == important && !strncmp(x->name, "font", 4) == !pass)
                    apply(c, st, parent, x->name, x->value, &off_screen);
        }
    }
    if (off_screen) st->display = D_NONE;
    if (n->tag == T_HTML) c->root_size = st->size;
    n->style = st;
}

void css_style_tree(struct web_doc *d)
{
    struct style top;
    memset(&top, 0, sizeof(top));
    top.color = 0xFF1D2238u;
    top.size = 16;
    top.display = D_BLOCK;
    struct sctx c = { .d = d, .root_size = 16 };
    struct matches *m = kmalloc(sizeof(*m));
    if (!m) return;
    /* the tree in document order, without recursion */
    for (struct node *n = d->root; n;) {
        if (!n->is_text) compute(&c, n, n->parent && n->parent->style ? n->parent->style : &top, m);
        n->has_block = 0;
        if (n->first && !n->is_text && n->style) { n = n->first; continue; }
        while (n && !n->next) n = n->parent;
        if (n) n = n->next;
    }
    kfree(m);
}
