/*
 * HTML to a document tree. Forgiving like browsers are: tags that are left
 * open are closed where they must end, stray end tags are dropped, and bytes
 * that are not UTF-8 are read as Windows-1252.
 */
#include <gfx.h>                    /* utf8_encode */
#include "internal.h"

/* ---------------------------------------------------------------- memory */

struct ablock { struct ablock *next; size_t used, cap; };
#define ABLOCK (64 * 1024)

void *arena_alloc(struct arena *a, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    struct ablock *b = a->head;
    if (!b || b->used + n > b->cap) {
        size_t cap = MAX(n, (size_t)ABLOCK);
        b = kmalloc(sizeof(*b) + 16 + cap);
        if (!b) return NULL;
        b->next = a->head;
        b->used = 0;
        b->cap = cap;
        a->head = b;
    }
    char *base = (char *)(((uintptr_t)(b + 1) + 15) & ~(uintptr_t)15);
    void *p = base + b->used;
    b->used += n;
    memset(p, 0, n);
    return p;
}

char *arena_str(struct arena *a, const char *s, size_t n)
{
    char *p = arena_alloc(a, n + 1);
    if (p) memcpy(p, s, n);
    return p;
}

void arena_free(struct arena *a)
{
    while (a->head) {
        struct ablock *next = a->head->next;
        kfree(a->head);
        a->head = next;
    }
}

/* ---------------------------------------------------------------- names */

static const char *const tags[T_COUNT] = {
    "", "html", "head", "body", "title", "meta", "link", "style", "script", "noscript", "base",
    "div", "p", "span", "a", "br", "hr", "img", "input", "button", "textarea", "select", "option", "optgroup",
    "label", "form", "fieldset", "legend", "ul", "ol", "menu", "li", "dl", "dt", "dd",
    "h1", "h2", "h3", "h4", "h5", "h6", "pre", "code", "kbd", "samp", "tt", "blockquote",
    "b", "strong", "i", "em", "cite", "var", "dfn", "u", "ins", "s", "strike", "del", "small", "big", "sub", "sup",
    "mark", "center", "font", "nobr", "wbr", "abbr",
    "table", "caption", "thead", "tbody", "tfoot", "tr", "td", "th", "col", "colgroup",
    "header", "footer", "nav", "main", "section", "article", "aside", "figure", "figcaption", "address",
    "details", "summary", "dialog", "iframe", "svg", "canvas", "video", "audio", "template", "object", "map", "area",
};

int tag_of(const char *name)
{
    for (int i = 1; i < T_COUNT; i++)
        if (!strcmp(tags[i], name)) return i;
    return T_UNKNOWN;
}

const char *node_attr(const struct node *n, const char *name)
{
    for (int i = 0; i < n->nattrs; i++)
        if (!strcmp(n->attrs[i].name, name)) return n->attrs[i].value;
    return NULL;
}

/* ---------------------------------------------------------------- characters */

static const struct { const char *n; uint32_t cp; } entities[] = {
    { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' }, { "nbsp", 0xA0 },
    { "iexcl", 0xA1 }, { "cent", 0xA2 }, { "pound", 0xA3 }, { "curren", 0xA4 }, { "yen", 0xA5 }, { "brvbar", 0xA6 },
    { "sect", 0xA7 }, { "uml", 0xA8 }, { "copy", 0xA9 }, { "ordf", 0xAA }, { "laquo", 0xAB }, { "not", 0xAC },
    { "shy", 0xAD }, { "reg", 0xAE }, { "macr", 0xAF }, { "deg", 0xB0 }, { "plusmn", 0xB1 }, { "sup2", 0xB2 },
    { "sup3", 0xB3 }, { "acute", 0xB4 }, { "micro", 0xB5 }, { "para", 0xB6 }, { "middot", 0xB7 }, { "cedil", 0xB8 },
    { "sup1", 0xB9 }, { "ordm", 0xBA }, { "raquo", 0xBB }, { "frac14", 0xBC }, { "frac12", 0xBD }, { "frac34", 0xBE },
    { "iquest", 0xBF }, { "Agrave", 0xC0 }, { "Aacute", 0xC1 }, { "Acirc", 0xC2 }, { "Atilde", 0xC3 },
    { "Auml", 0xC4 }, { "Aring", 0xC5 }, { "AElig", 0xC6 }, { "Ccedil", 0xC7 }, { "Egrave", 0xC8 },
    { "Eacute", 0xC9 }, { "Ecirc", 0xCA }, { "Euml", 0xCB }, { "Igrave", 0xCC }, { "Iacute", 0xCD },
    { "Icirc", 0xCE }, { "Iuml", 0xCF }, { "ETH", 0xD0 }, { "Ntilde", 0xD1 }, { "Ograve", 0xD2 },
    { "Oacute", 0xD3 }, { "Ocirc", 0xD4 }, { "Otilde", 0xD5 }, { "Ouml", 0xD6 }, { "times", 0xD7 },
    { "Oslash", 0xD8 }, { "Ugrave", 0xD9 }, { "Uacute", 0xDA }, { "Ucirc", 0xDB }, { "Uuml", 0xDC },
    { "Yacute", 0xDD }, { "THORN", 0xDE }, { "szlig", 0xDF }, { "agrave", 0xE0 }, { "aacute", 0xE1 },
    { "acirc", 0xE2 }, { "atilde", 0xE3 }, { "auml", 0xE4 }, { "aring", 0xE5 }, { "aelig", 0xE6 },
    { "ccedil", 0xE7 }, { "egrave", 0xE8 }, { "eacute", 0xE9 }, { "ecirc", 0xEA }, { "euml", 0xEB },
    { "igrave", 0xEC }, { "iacute", 0xED }, { "icirc", 0xEE }, { "iuml", 0xEF }, { "eth", 0xF0 },
    { "ntilde", 0xF1 }, { "ograve", 0xF2 }, { "oacute", 0xF3 }, { "ocirc", 0xF4 }, { "otilde", 0xF5 },
    { "ouml", 0xF6 }, { "divide", 0xF7 }, { "oslash", 0xF8 }, { "ugrave", 0xF9 }, { "uacute", 0xFA },
    { "ucirc", 0xFB }, { "uuml", 0xFC }, { "yacute", 0xFD }, { "thorn", 0xFE }, { "yuml", 0xFF },
    { "OElig", 0x152 }, { "oelig", 0x153 }, { "Scaron", 0x160 }, { "scaron", 0x161 }, { "Yuml", 0x178 },
    { "circ", 0x2C6 }, { "tilde", 0x2DC }, { "ensp", ' ' }, { "emsp", ' ' }, { "thinsp", ' ' },
    { "ndash", 0x2013 }, { "mdash", 0x2014 }, { "lsquo", 0x2018 }, { "rsquo", 0x2019 }, { "sbquo", 0x201A },
    { "ldquo", 0x201C }, { "rdquo", 0x201D }, { "bdquo", 0x201E }, { "bull", 0x2022 }, { "hellip", 0x2026 },
    { "lsaquo", 0x2039 }, { "rsaquo", 0x203A }, { "euro", 0x20AC }, { "trade", 0x2122 }, { "larr", 0x2190 },
    { "uarr", 0x2191 }, { "rarr", 0x2192 }, { "darr", 0x2193 }, { "minus", 0x2212 }, { "infin", 0x221E },
    { "ne", 0x2260 }, { "le", 0x2264 }, { "ge", 0x2265 }, { "check", 0x2713 }, { "cross", 0x2715 },
    { "star", 0x2605 }, { "hearts", 0x2665 }, { "zwnj", 0 }, { "zwj", 0 }, { "lrm", 0 }, { "rlm", 0 },
};

/* s is just past a '&'; returns the bytes used including ';', 0 if this is no reference */
static int entity(const char *s, size_t n, uint32_t *cp)
{
    if (n && s[0] == '#') {
        size_t i = 1;
        int base = 10;
        if (i < n && (s[i] == 'x' || s[i] == 'X')) { base = 16; i++; }
        uint32_t v = 0;
        size_t start = i;
        for (; i < n; i++) {
            int d = isdigit((unsigned char)s[i]) ? s[i] - '0' : base == 16 && s[i] >= 'a' && s[i] <= 'f' ? s[i] - 'a' + 10 :
                    base == 16 && s[i] >= 'A' && s[i] <= 'F' ? s[i] - 'A' + 10 : -1;
            if (d < 0) break;
            if (v < 0x200000) v = v * (uint32_t)base + (uint32_t)d;
        }
        if (i == start) return 0;
        *cp = v && v <= 0x10FFFF ? v : 0xFFFD;
        return (int)(i + (i < n && s[i] == ';'));
    }
    size_t l = 0;
    while (l < n && l < 8 && isalnum((unsigned char)s[l])) l++;
    if (l >= n || s[l] != ';') return 0;
    for (unsigned k = 0; k < ARRAY_SIZE(entities); k++)
        if (strlen(entities[k].n) == l && !memcmp(entities[k].n, s, l)) { *cp = entities[k].cp; return (int)l + 1; }
    return 0;
}

/* text with its references resolved, in the document's memory */
static char *decode(struct web_doc *d, const char *s, size_t n, uint32_t *out_len)
{
    char *o = arena_alloc(&d->mem, n + n / 2 + 4);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t cp;
        int used = s[i] == '&' ? entity(s + i + 1, n - i - 1, &cp) : 0;
        if (used) {
            if (cp) k += (size_t)utf8_encode(cp, o + k);
            i += (size_t)used;
        } else if (s[i]) {
            o[k++] = s[i];
        }
    }
    o[k] = 0;
    if (out_len) *out_len = (uint32_t)k;
    return o;
}

/* ---------------------------------------------------------------- the tree */

static struct node *new_node(struct web_doc *d)
{
    if (d->nnodes >= MAX_NODES) return NULL;
    struct node *n = arena_alloc(&d->mem, sizeof(*n));
    if (n) {
        d->nnodes++;
        n->image = -1;
        n->selected = -1;
    }
    return n;
}

static void append(struct node *parent, struct node *n)
{
    n->parent = parent;
    n->depth = (uint16_t)(parent->depth + 1);
    if (parent->last) parent->last->next = n; else parent->first = n;
    parent->last = n;
}

static bool is_void(int t)
{
    return t == T_BR || t == T_HR || t == T_IMG || t == T_INPUT || t == T_META || t == T_LINK || t == T_BASE ||
           t == T_COL || t == T_AREA || t == T_WBR;
}

static bool closes_paragraph(int t)
{
    switch (t) {
    case T_DIV: case T_P: case T_UL: case T_OL: case T_MENU: case T_TABLE: case T_H1: case T_H2: case T_H3: case T_H4:
    case T_H5: case T_H6: case T_PRE: case T_BLOCKQUOTE: case T_FORM: case T_HR: case T_SECTION: case T_ARTICLE:
    case T_NAV: case T_HEADER: case T_FOOTER: case T_MAIN: case T_ASIDE: case T_DL: case T_FIGURE: case T_ADDRESS:
    case T_CENTER: case T_DETAILS: case T_FIELDSET:
        return true;
    default:
        return false;
    }
}

/* leave open elements of kind a or b, looking no further than the first of the stop kinds */
static void close_open(struct node **cur, int a, int b, int stop1, int stop2)
{
    for (struct node *n = *cur; n && n->parent; n = n->parent) {
        if (n->tag == stop1 || n->tag == stop2) return;
        if (n->tag == a || n->tag == b) *cur = n->parent;
    }
}

static void implied_ends(struct node **cur, int t)
{
    if (closes_paragraph(t)) {
        for (struct node *n = *cur; n && n->parent; n = n->parent) {
            if (n->tag == T_TD || n->tag == T_TH || n->tag == T_TABLE || n->tag == T_LI || n->tag == T_BUTTON || n->tag == T_BODY) break;
            if (n->tag == T_P) { *cur = n->parent; break; }
        }
    }
    if (t == T_LI) close_open(cur, T_LI, T_LI, T_UL, T_OL);
    else if (t == T_DT || t == T_DD) close_open(cur, T_DT, T_DD, T_DL, T_DL);
    else if (t == T_TR) { close_open(cur, T_TD, T_TH, T_TABLE, T_TR); close_open(cur, T_TR, T_TR, T_TABLE, T_TABLE); }
    else if (t == T_TD || t == T_TH) close_open(cur, T_TD, T_TH, T_TR, T_TABLE);
    else if (t == T_THEAD || t == T_TBODY || t == T_TFOOT) {
        close_open(cur, T_TD, T_TH, T_TABLE, T_TABLE);
        close_open(cur, T_TR, T_TR, T_TABLE, T_TABLE);
        close_open(cur, T_THEAD, T_TBODY, T_TABLE, T_TABLE);
    } else if (t == T_OPTION) close_open(cur, T_OPTION, T_OPTION, T_SELECT, T_OPTGROUP);
}

static void end_tag(struct node **cur, const char *name)
{
    for (struct node *n = *cur; n && n->parent; n = n->parent) {
        if (!strcmp(n->name, name)) {
            if (n->tag != T_BODY && n->tag != T_HTML) *cur = n->parent;    /* more content may follow them */
            return;
        }
        if (n->tag == T_TABLE && strcmp(name, "table")) return;             /* an end tag does not leave a table */
    }
}

static void add_text(struct web_doc *d, struct node *cur, const char *s, size_t n, bool raw)
{
    if (!n) return;
    struct node *t = new_node(d);
    if (!t) return;
    t->is_text = 1;
    if (raw) {
        t->text = arena_str(&d->mem, s, n);
        t->len = t->text ? (uint32_t)n : 0;
    } else {
        t->text = decode(d, s, n, &t->len);
    }
    if (t->text) append(cur, t);
}

/* reads name="value" pairs up to the closing '>'; returns the position after it */
static size_t attributes(struct web_doc *d, struct node *e, const char *s, size_t i, size_t n, bool *self)
{
    struct attr tmp[24];
    int na = 0;
    *self = false;
    while (i < n && s[i] != '>') {
        if (isspace((unsigned char)s[i])) { i++; continue; }
        if (s[i] == '/') { *self = i + 1 < n && s[i + 1] == '>'; i++; continue; }
        size_t ns = i;
        while (i < n && !isspace((unsigned char)s[i]) && s[i] != '=' && s[i] != '>' && !(s[i] == '/' && i > ns)) i++;
        size_t nl = i - ns;
        while (i < n && isspace((unsigned char)s[i])) i++;
        const char *vs = "";
        size_t vl = 0;
        if (i < n && s[i] == '=') {
            i++;
            while (i < n && isspace((unsigned char)s[i])) i++;
            if (i < n && (s[i] == '"' || s[i] == '\'')) {
                char q = s[i++];
                vs = s + i;
                while (i < n && s[i] != q) i++;
                vl = (size_t)(s + i - vs);
                if (i < n) i++;
            } else {
                vs = s + i;
                while (i < n && !isspace((unsigned char)s[i]) && s[i] != '>') i++;
                vl = (size_t)(s + i - vs);
            }
        }
        if (nl && nl < 40 && na < (int)ARRAY_SIZE(tmp)) {
            char *name = arena_str(&d->mem, s + ns, nl);
            if (!name) continue;
            for (char *c = name; *c; c++) *c = (char)tolower((unsigned char)*c);
            tmp[na].name = name;
            tmp[na].value = decode(d, vs, vl, NULL);
            if (tmp[na].value) na++;
        }
    }
    if (e && na) {
        e->attrs = arena_alloc(&d->mem, sizeof(*e->attrs) * (size_t)na);
        if (e->attrs) {
            memcpy(e->attrs, tmp, sizeof(*e->attrs) * (size_t)na);
            e->nattrs = (uint16_t)na;
            e->id = node_attr(e, "id");
            e->cls = node_attr(e, "class");
        }
    }
    return i < n ? i + 1 : n;
}

static size_t find_end_tag(const char *s, size_t i, size_t n, const char *name)
{
    size_t l = strlen(name);
    for (; i + l + 2 <= n; i++)
        if (s[i] == '<' && s[i + 1] == '/' && !strncasecmp(s + i + 2, name, l)) return i;
    return n;
}

static void element_added(struct web_doc *d, struct node *e)
{
    if (e->tag == T_BASE) {
        const char *h = node_attr(e, "href");
        if (h && *h) web_resolve_url(d->url, h, d->base, sizeof(d->base));
    } else if (e->tag == T_LINK) {
        const char *rel = node_attr(e, "rel"), *href = node_attr(e, "href"), *media = node_attr(e, "media");
        if (rel && href && *href && strstr_ci(rel, "stylesheet") && !strstr_ci(rel, "alternate") &&
            !(media && strstr_ci(media, "print")) && d->ncss < MAX_CSS && d->nsheets < MAX_CSS * 2) {
            char full[1024];
            web_resolve_url(d->base, href, full, sizeof(full));
            d->css[d->ncss].url = arena_str(&d->mem, full, strlen(full));
            d->css_slot[d->ncss] = (uint8_t)d->nsheets++;
            if (d->css[d->ncss].url) d->ncss++;
        }
    } else if (e->tag == T_META) {
        const char *eq = node_attr(e, "http-equiv"), *c = node_attr(e, "content");
        if (eq && c && !strcasecmp(eq, "refresh") && atoi(c) <= 1) {
            const char *u = strstr_ci(c, "url=");
            if (u) {
                u += 4;
                if (*u == '\'' || *u == '"') u++;
                char rel[512];
                strlcpy(rel, u, sizeof(rel));
                size_t l = strlen(rel);
                if (l && (rel[l - 1] == '\'' || rel[l - 1] == '"')) rel[l - 1] = 0;
                web_resolve_url(d->base, rel, d->refresh, sizeof(d->refresh));
            }
        }
    } else if (e->tag == T_IMG && d->nimages < MAX_IMAGES) {
        const char *src = node_attr(e, "src");
        if (!src || !*src || !strncmp(src, "data:", 5)) {
            const char *lazy = node_attr(e, "data-src");          /* pictures a script would load later */
            if (lazy && *lazy) src = lazy;
        }
        if (src && *src && strncmp(src, "data:", 5)) {
            char full[1024];
            web_resolve_url(d->base, src, full, sizeof(full));
            d->images[d->nimages].url = arena_str(&d->mem, full, strlen(full));
            if (d->images[d->nimages].url) e->image = d->nimages++;
        }
    }
}

void html_parse(struct web_doc *d, const char *s, size_t n)
{
    struct node *root = new_node(d);
    if (!root) return;
    root->name = "html";
    root->tag = T_HTML;
    d->root = root;
    struct node *cur = root;
    size_t i = 0;
    int in_svg = 0;
    while (i < n) {
        if (s[i] == '<' && i + 1 < n && (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '/' || s[i + 1] == '!' || s[i + 1] == '?')) {
            if (i + 4 <= n && !memcmp(s + i, "<!--", 4)) {
                size_t j = i + 4;
                while (j + 3 <= n && memcmp(s + j, "-->", 3)) j++;
                i = j + 3 <= n ? j + 3 : n;
                continue;
            }
            bool closing = s[i + 1] == '/';
            if (s[i + 1] == '!' || s[i + 1] == '?') {
                while (i < n && s[i] != '>') i++;
                i++;
                continue;
            }
            size_t j = i + 1 + closing;
            char name[32];
            size_t l = 0;
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '-' || s[j] == ':')) {
                if (l + 1 < sizeof(name)) name[l++] = (char)tolower((unsigned char)s[j]);
                j++;
            }
            name[l] = 0;
            if (closing) {
                while (j < n && s[j] != '>') j++;
                i = j + 1;
                if (!strcmp(name, "svg") && in_svg) in_svg--;
                if (!strcmp(name, "br")) continue;
                if (l) end_tag(&cur, name);
                continue;
            }
            int t = tag_of(name);
            bool self;
            if (t == T_HTML || (t == T_BODY && d->body) || !l) {
                i = attributes(d, t == T_HTML && !root->nattrs ? root : NULL, s, j, n, &self);
                continue;
            }
            implied_ends(&cur, t);
            struct node *e = new_node(d);
            i = attributes(d, e, s, j, n, &self);
            if (!e) continue;
            e->tag = (uint8_t)t;
            e->name = arena_str(&d->mem, name, l);
            if (!e->name) continue;
            struct node *parent = t == T_BODY ? root : cur;
            while (parent->depth >= MAX_DEPTH && parent->parent) parent = parent->parent;
            append(parent, e);
            if (t == T_BODY) d->body = e;
            element_added(d, e);
            if (t == T_SCRIPT || t == T_STYLE || t == T_TEXTAREA || t == T_TITLE) {
                size_t end = find_end_tag(s, i, n, name);
                if (t == T_STYLE) {
                    const char *media = node_attr(e, "media");
                    if (!(media && strstr_ci(media, "print")) && d->nsheets < MAX_CSS * 2) css_parse(d, s + i, end - i, d->nsheets++);
                } else if (t == T_TEXTAREA) {
                    add_text(d, e, s + i, end - i, false);
                } else if (t == T_TITLE && !d->title[0] && !in_svg) {
                    char *tx = decode(d, s + i, end - i, NULL);
                    size_t o = 0;
                    for (const char *c = tx ? tx : ""; *c && o + 1 < sizeof(d->title); c++) {
                        if (!isspace((unsigned char)*c)) d->title[o++] = *c;
                        else if (o && d->title[o - 1] != ' ') d->title[o++] = ' ';
                    }
                    while (o && d->title[o - 1] == ' ') o--;
                    d->title[o] = 0;
                }
                while (end < n && s[end] != '>') end++;
                i = end < n ? end + 1 : n;
                continue;
            }
            if (is_void(t) || (self && in_svg)) continue;
            if (t == T_SVG) { if (self) continue; in_svg++; }
            cur = e;
            continue;
        }
        size_t j = i + 1;
        while (j < n && !(s[j] == '<' && j + 1 < n && (isalpha((unsigned char)s[j + 1]) || s[j + 1] == '/' || s[j + 1] == '!' || s[j + 1] == '?'))) j++;
        add_text(d, cur, s + i, j - i, false);
        i = j;
    }
}
