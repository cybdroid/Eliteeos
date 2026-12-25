/*
 * Zenith Web: the window around the page engine in apps/web/. Tabs, an
 * address bar, history, bookmarks, forms, cookies, downloads and find on the
 * page. Every page loads on a thread of its own; the thread hands the
 * finished document to the window and then goes on to fetch the pictures.
 */
#include <wm.h>
#include <sys.h>
#include <mm.h>
#include <net.h>
#include <sched.h>
#include <dev.h>
#include <vfs.h>
#include <tty.h>
#include <image.h>
#include "web/web.h"

#define MAX_TABS      12
#define HIST_MAX      64
#define MAX_PICS      128
#define URL_MAX       1024
#define TABS_H        34
#define BAR_H         46
#define TOP_H         (TABS_H + BAR_H)
#define FIND_H        40
#define STATUS_H      24
#define GUTTER        12
#define CSS_MAX       (2u << 20)
#define PIXELS_MAX    (32u << 20)              /* decoded pictures of one page */
#define SEARCH_URL    "https://html.duckduckgo.com/html/"

enum { NAV_NEW, NAV_HISTORY, NAV_RELOAD, NAV_REPLACE };
enum { F_PAGE, F_ADDR, F_FIND };

struct browser;

/* one page on its way; `lock` guards what the window reads */
struct load {
    struct load *next;
    struct browser *b;
    volatile bool stop;
    bool done, ready, taken, download;
    int nav;
    char url[URL_MAX];              /* as asked for; does not change */
    char final[URL_MAX];            /* after redirects */
    char *post;
    size_t post_len;
    web_doc_t *doc;
    struct { int index; surface_t *img; } pic[MAX_PICS];
    int npics, npics_taken;
    bool visit;                     /* worth remembering in the history */
    char status[192], tls[96];
};

struct visit { char url[URL_MAX]; int scroll; };

struct tab {
    web_doc_t *doc;
    struct load *load;
    struct visit *hist;
    int hpos, hlen;
    int shown;                      /* history entry of the page on screen, -1 = none */
    int scroll, want_scroll;        /* want_scroll: where to go after the next layout, -1 = nowhere */
    int refreshes;
    bool bookmarked;
    char url[URL_MAX];
    char title[160];
    char status[192];
    char tls[96];
    char anchor[96];
};

struct edit { char text[URL_MAX]; int cur; bool all; };

struct browser {
    mutex_t lock;
    int refs;                       /* the window and every running load */
    bool closed, timer_on, dragging;
    window_t *win;
    app_t *app;
    struct load *loads;
    struct tab *tabs[MAX_TABS];
    int ntabs, cur;
    int focus;
    struct edit addr, find;
    bool finding;
    int find_n, find_count;
    char hover[URL_MAX], pressed[URL_MAX];
    void *pressed_control;
    int drag_from, drag_scroll;
    char dl_status[192];
    uint64_t dl_until;
};

/* ---------------------------------------------------------------- addresses */

static bool is_web(const char *u) { return !strncasecmp(u, "http://", 7) || !strncasecmp(u, "https://", 8); }
static bool is_file(const char *u) { return !strncasecmp(u, "file://", 7); }

static void split_url(const char *url, bool *https, char *host, size_t hn, const char **path)
{
    *https = !strncasecmp(url, "https://", 8);
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *end = p;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    const char *at = p;
    for (const char *q = p; q < end; q++) if (*q == '@') at = q + 1;
    size_t k = 0;
    for (const char *q = at; q < end && *q != ':' && k + 1 < hn; q++) host[k++] = (char)tolower((unsigned char)*q);
    host[k] = 0;
    *path = *end == '/' ? end : "/";
}

/* where the query or fragment of an address starts, or its end */
static char *query_of(char *s)
{
    while (*s && *s != '?' && *s != '#') s++;
    return s;
}

/* what goes over the wire: no spaces or raw non-ASCII bytes after the host */
static void wire_url(const char *in, char *out, size_t n)
{
    const char *p = strstr(in, "://");
    p = p ? p + 3 : in;
    while (*p && *p != '/' && *p != '?') p++;
    size_t o = MIN((size_t)(p - in), n - 1);
    memcpy(out, in, o);
    for (; *p && *p != '#' && o + 4 < n; p++) {
        uint8_t c = (uint8_t)*p;
        if (c <= 0x20 || c >= 0x7F || c == '"' || c == '<' || c == '>') o += (size_t)snprintf(out + o, n - o, "%%%02X", c);
        else out[o++] = (char)c;
    }
    out[o] = 0;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)(c | 32);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static void percent_decode(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '%' && hex_value(s[1]) >= 0 && hex_value(s[2]) >= 0) {
            *o++ = (char)(hex_value(s[1]) * 16 + hex_value(s[2]));
            s += 3;
        } else {
            *o++ = *s++;
        }
    }
    *o = 0;
}

static void percent_encode(const char *in, char *out, size_t n, const char *keep)
{
    size_t o = 0;
    for (; *in && o + 4 < n; in++) {
        uint8_t c = (uint8_t)*in;
        if (isalnum(c) || strchr(keep, c)) out[o++] = (char)c;
        else o += (size_t)snprintf(out + o, n - o, "%%%02X", c);
    }
    out[o] = 0;
}

/* what was typed into the address bar: an address, a path or something to look up */
static void from_input(const char *in, char *out, size_t n)
{
    while (*in == ' ') in++;
    char s[URL_MAX];
    strlcpy(s, in, sizeof(s));
    size_t l = strlen(s);
    while (l && s[l - 1] == ' ') s[--l] = 0;
    if (!strncmp(s, "about:", 6) || is_web(s) || is_file(s)) { strlcpy(out, s, n); return; }
    if (s[0] == '/') { snprintf(out, n, "file://%s", s); return; }
    if (s[0] == '~' && (s[1] == '/' || !s[1])) { snprintf(out, n, "file://%s%s", session_home(), s + 1); return; }
    bool number = s[0] >= '0' && s[0] <= '9';
    for (const char *p = s; *p && *p != '/' && *p != ':'; p++) if (!(*p == '.' || (*p >= '0' && *p <= '9'))) number = false;
    bool local = !strncasecmp(s, "localhost", 9) && (!s[9] || s[9] == ':' || s[9] == '/');
    if (!strchr(s, ' ') && (local || (number && strchr(s, '.')))) { snprintf(out, n, "http://%s", s); return; }
    if (!strchr(s, ' ') && strchr(s, '.')) { snprintf(out, n, "https://%s", s); return; }
    char q[URL_MAX - 64];
    percent_encode(s, q, sizeof(q), "-._");
    snprintf(out, n, "%s?q=%s", SEARCH_URL, q);
}

static bool same_page(const char *a, const char *b)
{
    while (*a && *a != '#' && *a == *b) { a++; b++; }
    return (!*a || *a == '#') && (!*b || *b == '#');
}

/* pages from the network must not lead to local files or to the browser's own pages */
static bool may_follow(const char *from, const char *to)
{
    if (!strcmp(to, "about:history/clear")) return !strcmp(from, "about:history");
    if (is_web(to)) return true;
    if (is_web(from)) return false;
    return is_file(to) || !strncmp(to, "about:", 6);
}

/* ---------------------------------------------------------------- cookies */

struct cookie {
    struct cookie *next;
    char *name, *value, *domain, *path;
    bool secure, host_only;
};
static struct cookie *jar;
static int ncookies;
static mutex_t jar_lock = MUTEX_INIT("cookies");
#define COOKIES_MAX 600

static void cookie_free(struct cookie *c)
{
    kfree(c->name);
    kfree(c->value);
    kfree(c->domain);
    kfree(c->path);
    kfree(c);
}

static bool domain_covers(const char *domain, const char *host)
{
    size_t d = strlen(domain), h = strlen(host);
    if (h == d) return !strcasecmp(host, domain);
    return h > d && host[h - d - 1] == '.' && !strcasecmp(host + h - d, domain);
}

/* one Set-Cookie header of an answer from `url` */
static void cookie_set(const char *url, const char *header)
{
    bool https;
    char host[128];
    const char *path;
    split_url(url, &https, host, sizeof(host), &path);
    char *h = strdup(header);
    if (!h) return;
    char *attrs = strchr(h, ';');
    if (attrs) *attrs++ = 0;
    char *eq = strchr(h, '=');
    if (!eq || eq == h) { kfree(h); return; }
    *eq = 0;
    const char *name = h, *value = eq + 1;
    char domain[128], cpath[256];
    strlcpy(domain, host, sizeof(domain));
    strlcpy(cpath, path, sizeof(cpath));
    char *cut = strchr(cpath, '?');
    if (cut) *cut = 0;
    cut = strrchr(cpath, '/');
    if (cut) cut[cut == cpath ? 1 : 0] = 0;
    bool secure = false, host_only = true, remove = false, ok = true;
    for (char *a = attrs; a && *a;) {
        char *next = strchr(a, ';');
        if (next) *next++ = 0;
        while (*a == ' ') a++;
        char *v = strchr(a, '=');
        if (v) *v++ = 0;
        if (!strcasecmp(a, "secure")) secure = true;
        else if (!strcasecmp(a, "path") && v && v[0] == '/') strlcpy(cpath, v, sizeof(cpath));
        else if (!strcasecmp(a, "domain") && v && *v) {
            if (*v == '.') v++;
            if (strchr(v, '.') && domain_covers(v, host)) { strlcpy(domain, v, sizeof(domain)); host_only = false; }
            else ok = false;                                    /* for somebody else */
        } else if (!strcasecmp(a, "max-age") && v) {
            if (v[0] == '-' || atoi(v) == 0) remove = true;
        } else if (!strcasecmp(a, "expires") && v && (strstr(v, "1970") || strstr(v, "-70 "))) {
            remove = true;
        }
        a = next;
    }
    if (ok) {
        mutex_lock(&jar_lock);
        for (struct cookie **pp = &jar; *pp;) {
            struct cookie *c = *pp;
            if (!strcmp(c->name, name) && !strcasecmp(c->domain, domain) && !strcmp(c->path, cpath)) {
                *pp = c->next;
                cookie_free(c);
                ncookies--;
            } else {
                pp = &c->next;
            }
        }
        if (!remove && ncookies < COOKIES_MAX && strlen(value) < 4000) {
            struct cookie *c = kzalloc(sizeof(*c));
            if (c) {
                c->name = strdup(name);
                c->value = strdup(value);
                c->domain = strdup(domain);
                c->path = strdup(cpath);
                c->secure = secure;
                c->host_only = host_only;
                if (c->name && c->value && c->domain && c->path) { c->next = jar; jar = c; ncookies++; }
                else cookie_free(c);
            }
        }
        mutex_unlock(&jar_lock);
    }
    kfree(h);
}

/* "Cookie: a=1; b=2" for a request to `url`, or nothing */
static void cookie_header(const char *url, char *out, size_t n)
{
    bool https;
    char host[128];
    const char *path;
    split_url(url, &https, host, sizeof(host), &path);
    size_t o = 0;
    out[0] = 0;
    mutex_lock(&jar_lock);
    for (const struct cookie *c = jar; c; c = c->next) {
        size_t pl = strlen(c->path);
        if (c->secure && !https) continue;
        if (c->host_only ? strcasecmp(c->domain, host) != 0 : !domain_covers(c->domain, host)) continue;
        if (strncmp(path, c->path, pl) || (pl && c->path[pl - 1] != '/' && path[pl] && path[pl] != '/' && path[pl] != '?')) continue;
        size_t need = strlen(c->name) + strlen(c->value) + 16;
        if (o + need >= n) continue;
        o += (size_t)snprintf(out + o, n - o, "%s%s=%s", o ? "; " : "Cookie: ", c->name, c->value);
    }
    mutex_unlock(&jar_lock);
    if (o) strlcat(out, "\r\n", n);
}

/* ---------------------------------------------------------------- history and bookmarks: "url<TAB>title" per line */

static bool list_path(const char *name, char *out, size_t n)
{
    char dir[VFS_PATH_MAX], rel[64];
    if (!session_path(".config", dir, sizeof(dir))) return false;
    vfs_mkdir(dir);
    if (!session_path(".config/zenith", dir, sizeof(dir))) return false;
    vfs_mkdir(dir);
    snprintf(rel, sizeof(rel), ".config/zenith/%s", name);
    return session_path(rel, out, n);
}

static int split_lines(char *text, char **line, int max)
{
    int n = 0;
    for (char *p = text; p && *p;) {
        char *next = strchr(p, '\n');
        if (next) *next++ = 0;
        if (*p) {
            if (n == max) { memmove(line, line + 1, sizeof(*line) * (size_t)(max - 1)); n--; }
            line[n++] = p;
        }
        p = next;
    }
    return n;
}

static bool line_is(const char *line, const char *url)
{
    size_t l = strlen(url);
    return !strncmp(line, url, l) && (!line[l] || line[l] == '\t');
}

#define LIST_MAX 300

/* drops `url` from the list and, if asked, puts it at the end again */
static void list_change(const char *name, const char *url, const char *title, bool add)
{
    char path[VFS_PATH_MAX];
    if (!list_path(name, path, sizeof(path))) return;
    size_t size = 0;
    char *old = vfs_read_file(path, &size);
    char **line = kmalloc(sizeof(*line) * LIST_MAX);
    size_t cap = size + URL_MAX + 256, o = 0;
    char *out = kmalloc(cap);
    if (line && out) {
        int n = old ? split_lines(old, line, LIST_MAX) : 0;
        for (int i = add && n == LIST_MAX ? 1 : 0; i < n; i++)
            if (!line_is(line[i], url)) o += (size_t)snprintf(out + o, cap - o, "%s\n", line[i]);
        if (add) {
            char t[160];
            strlcpy(t, title ? title : "", sizeof(t));
            for (char *p = t; *p; p++) if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
            o += (size_t)snprintf(out + o, cap - o, "%s\t%s\n", url, t);
        }
        vfs_write_file(path, out, o);
    }
    kfree(out);
    kfree(line);
    kfree(old);
}

static bool list_has(const char *name, const char *url)
{
    char path[VFS_PATH_MAX];
    if (!list_path(name, path, sizeof(path))) return false;
    size_t size;
    char *t = vfs_read_file(path, &size);
    bool found = false;
    for (char *p = t; p && *p && !found;) {
        found = line_is(p, url);
        p = strchr(p, '\n');
        if (p) p++;
    }
    kfree(t);
    return found;
}

/* ---------------------------------------------------------------- pages the browser writes itself */

struct sb { char *p; size_t len, cap; };

static void sb_add_n(struct sb *s, const char *t, size_t n)
{
    if (s->len + n + 1 > s->cap) {
        size_t cap = MAX(s->cap * 2, s->len + n + 1024);
        char *p = krealloc(s->p, cap);
        if (!p) return;
        s->p = p;
        s->cap = cap;
    }
    memcpy(s->p + s->len, t, n);
    s->len += n;
    s->p[s->len] = 0;
}

static void sb_add(struct sb *s, const char *t) { sb_add_n(s, t, strlen(t)); }

/* text that must not be read as markup */
static void sb_esc(struct sb *s, const char *t)
{
    for (; *t; t++) {
        if (*t == '&') sb_add(s, "&amp;");
        else if (*t == '<') sb_add(s, "&lt;");
        else if (*t == '>') sb_add(s, "&gt;");
        else if (*t == '"') sb_add(s, "&quot;");
        else sb_add_n(s, t, 1);
    }
}

static void sb_tag(struct sb *s, const char *tag, const char *text)
{
    sb_add(s, "<");
    sb_add(s, tag);
    sb_add(s, ">");
    sb_esc(s, text);
    sb_add(s, "</");
    sb_add(s, tag);
    sb_add(s, ">");
}

static void sb_link(struct sb *s, const char *url, const char *text)
{
    sb_add(s, "<a href=\"");
    sb_esc(s, url);
    sb_add(s, "\">");
    sb_esc(s, text);
    sb_add(s, "</a>");
}

static void sb_head(struct sb *s, const char *title)
{
    sb_add(s, "<meta charset=utf-8>");
    sb_tag(s, "title", title);
    sb_add(s, "<style>body{margin:0;background:#f7f8fc;color:#1d2238}.w{max-width:680px;margin:0 auto;padding:16px 24px}"
              "h1{color:#2a2250}h2{margin:28px 0 8px 0;color:#2a2250}a{text-decoration:none}small{color:#6a7088}"
              ".c{text-align:center}li{margin:3px 0}</style><body><div class=w>");
}

static web_doc_t *sb_page(struct sb *s, const char *url)
{
    web_doc_t *d = web_parse(s->p ? s->p : "", s->len, url, "text/html; charset=utf-8");
    kfree(s->p);
    s->p = NULL;
    s->len = s->cap = 0;
    return d;
}

static web_doc_t *message_page(const char *url, const char *title, const char *text, const char *detail, bool retry)
{
    struct sb s = { 0 };
    sb_head(&s, title);
    sb_tag(&s, "h1", title);
    sb_tag(&s, "p", text);
    if (detail && *detail) {
        sb_add(&s, "<p><small>");
        sb_esc(&s, detail);
        sb_add(&s, "</small></p>");
    }
    if (retry) {
        sb_add(&s, "<p>");
        sb_link(&s, url, tr("Try again"));
        sb_add(&s, "</p>");
    }
    return sb_page(&s, url);
}

static void list_html(struct sb *s, const char *name, int max)
{
    char path[VFS_PATH_MAX];
    size_t size = 0;
    char *t = list_path(name, path, sizeof(path)) ? vfs_read_file(path, &size) : NULL;
    char **line = kmalloc(sizeof(*line) * LIST_MAX);
    int n = t && line ? split_lines(t, line, LIST_MAX) : 0;
    if (n) {
        sb_add(s, "<ul>");
        for (int i = n - 1; i >= 0 && i >= n - max; i--) {
            char *title = strchr(line[i], '\t');
            if (title) *title++ = 0;
            sb_add(s, "<li>");
            sb_link(s, line[i], title && *title ? title : line[i]);
            if (title && *title) {
                sb_add(s, " <small>");
                sb_esc(s, line[i]);
                sb_add(s, "</small>");
            }
            sb_add(s, "</li>");
        }
        sb_add(s, "</ul>");
    } else {
        sb_add(s, "<p><small>");
        sb_esc(s, strcmp(name, "history") ? tr("No bookmarks yet. Ctrl+D keeps the page you are on.") : tr("Nothing here yet."));
        sb_add(s, "</small></p>");
    }
    kfree(line);
    kfree(t);
}

static void home_link(struct sb *s, const char *rel, const char *text)
{
    char path[VFS_PATH_MAX], url[VFS_PATH_MAX + 16];
    if (rel[0] ? !session_path(rel, path, sizeof(path)) : false) return;
    if (!rel[0]) strlcpy(path, session_home(), sizeof(path));
    struct vfs_stat st;
    if (vfs_stat(path, &st)) return;
    snprintf(url, sizeof(url), "file://%s%s", path, st.type == VN_DIR ? "/" : "");
    sb_add(s, "<li>");
    sb_link(s, url, text);
    sb_add(s, "</li>");
}

static web_doc_t *about_page(const char *url)
{
    struct sb s = { 0 };
    if (!strcmp(url, "about:history")) {
        sb_head(&s, tr("History"));
        sb_tag(&s, "h1", tr("History"));
        sb_add(&s, "<p>");
        sb_link(&s, "about:history/clear", tr("Clear history"));
        sb_add(&s, "</p>");
        list_html(&s, "history", 200);
    } else if (!strcmp(url, "about:bookmarks")) {
        sb_head(&s, tr("Bookmarks"));
        sb_tag(&s, "h1", tr("Bookmarks"));
        list_html(&s, "bookmarks", LIST_MAX);
    } else if (!strcmp(url, "about:home") || !strcmp(url, "about:blank")) {
        sb_head(&s, "Zenith Web");
        if (!strcmp(url, "about:blank")) return sb_page(&s, url);
        sb_add(&s, "<div class=c><h1>Zenith Web</h1><form action=\"" SEARCH_URL "\"><input name=q size=52 placeholder=\"");
        sb_esc(&s, tr("Search the web"));
        sb_add(&s, "\"> <input type=submit value=\"");
        sb_esc(&s, tr("Search"));
        sb_add(&s, "\"></form></div>");
        sb_tag(&s, "h2", tr("Bookmarks"));
        list_html(&s, "bookmarks", 12);
        sb_tag(&s, "h2", tr("Recently visited"));
        list_html(&s, "history", 6);
        sb_add(&s, "<p>");
        sb_link(&s, "about:history", tr("Whole history"));
        sb_add(&s, "</p>");
        sb_tag(&s, "h2", tr("On this computer"));
        sb_add(&s, "<ul>");
        home_link(&s, "", tr("Your files"));
        home_link(&s, "Downloads", tr("Downloads"));
        home_link(&s, "Documents/zenith.html", tr("ZenithOS Handbook"));
        sb_add(&s, "</ul><p><small>");
        sb_esc(&s, tr("Ctrl+T new tab, Ctrl+W close it, Ctrl+L address, Ctrl+F find, Ctrl+D bookmark, Ctrl+H history, Alt+arrows back and forward."));
        sb_add(&s, "</small></p>");
    } else {
        return message_page(url, tr("No such page"), tr("Zenith Web has no page of its own with this name."), url, false);
    }
    return sb_page(&s, url);
}

/* ---------------------------------------------------------------- loading: everything here runs on the load's thread */

static void post_tick(struct browser *b)
{
    struct gui_event ev = { 0 };
    ev.type = EV_TIMER;
    if (!b->closed) wm_post_event(b->win, &ev);
}

static void load_status(struct load *l, const char *text)
{
    mutex_lock(&l->b->lock);
    strlcpy(l->status, text, sizeof(l->status));
    post_tick(l->b);
    mutex_unlock(&l->b->lock);
}

static bool displayable(const char *type, const char *disposition)
{
    if (!strncasecmp(disposition, "attachment", 10)) return false;
    if (!type[0]) return true;
    if (strstr_ci(type, "svg")) return false;
    static const char *const shown[] = { "text/", "html", "xml", "json", "javascript", "image/png", "image/jpeg", "image/bmp", "image/x-bmp" };
    for (unsigned i = 0; i < ARRAY_SIZE(shown); i++) if (strstr_ci(type, shown[i])) return true;
    return false;
}

struct fetch { const char *url; bool save; };

static void got_cookie(void *ctx, const char *value) { cookie_set(((struct fetch *)ctx)->url, value); }

static bool want_body(void *ctx, const struct http_result *r)
{
    struct fetch *f = ctx;
    if (r->status >= 200 && r->status < 300 && !displayable(r->content_type, r->disposition)) f->save = true;
    return !f->save;
}

/* a request and its redirects; `url` becomes the address that answered */
static int request(struct load *l, char *url, const char *post, size_t post_len, struct http_result *r, bool *save)
{
    char *headers = kmalloc(4096), *wire = kmalloc(URL_MAX * 2), *next = kmalloc(URL_MAX);
    int code = -1;
    memset(r, 0, sizeof(*r));
    if (!headers || !wire || !next) goto out;
    for (int hop = 0;; hop++) {
        if (l->stop) { code = -1; break; }
        wire_url(url, wire, URL_MAX * 2);
        cookie_header(url, headers, 4096);
        struct fetch f = { .url = url };
        struct http_options o = { .post = post, .post_len = post_len, .headers = headers, .cookie = got_cookie,
                                  .want_body = save && !post ? want_body : NULL, .ctx = &f };
        code = net_http_fetch(wire, &o, r, 20000);
        if (save) *save = f.save;
        if (code < 300 || code >= 400 || !r->location[0]) break;
        web_resolve_url(url, r->location, next, URL_MAX);
        kfree(r->body);
        r->body = NULL;
        if (!is_web(next) || hop >= 8) {
            strlcpy(r->error, tr("the server redirected in a circle or to an unusable address"), sizeof(r->error));
            code = -1;
            break;
        }
        if (code != 307 && code != 308) { post = NULL; post_len = 0; }
        strlcpy(url, next, URL_MAX);
    }
out:
    kfree(headers);
    kfree(wire);
    kfree(next);
    return code;
}

/* a style sheet or picture of the page at `page`; NULL when it cannot be had */
static char *fetch_part(struct load *l, const char *page, const char *address, size_t *len)
{
    char *url = kmalloc(URL_MAX);
    if (!url) return NULL;
    strlcpy(url, address, URL_MAX);
    char *out = NULL;
    *len = 0;
    if (is_file(url)) {
        if (is_file(page)) {
            *query_of(url + 7) = 0;
            percent_decode(url + 7);
            out = vfs_read_file(url + 7, len);
        }
    } else if (is_web(url)) {
        if (!strncasecmp(page, "https://", 8) && !strncasecmp(url, "http://", 7)) {
            char *secure = kmalloc(URL_MAX);
            if (secure) {
                snprintf(secure, URL_MAX, "https://%s", url + 7);
                strlcpy(url, secure, URL_MAX);
                kfree(secure);
            }
        }
        struct http_result *r = kmalloc(sizeof(*r));
        if (r) {
            if (request(l, url, NULL, 0, r, NULL) == 200) { out = r->body; *len = r->len; }
            else kfree(r->body);
            kfree(r);
        }
    }
    kfree(url);
    return out;
}

/* shrink very large pictures so a photo-heavy page does not eat the RAM */
static surface_t *shrink(surface_t *s, int maxw)
{
    if (!s || s->w <= maxw) return s;
    int nw = maxw, nh = MAX(1, s->h * maxw / s->w);
    surface_t *d = surface_new(nw, nh);
    if (!d) return s;
    for (int y = 0; y < nh; y++) {
        int y0 = y * s->h / nh, y1 = MAX(y0 + 1, (y + 1) * s->h / nh);
        for (int x = 0; x < nw; x++) {
            int x0 = x * s->w / nw, x1 = MAX(x0 + 1, (x + 1) * s->w / nw);
            uint32_t r = 0, g = 0, bl = 0, al = 0, n = 0;
            for (int yy = y0; yy < y1; yy += 1 + (y1 - y0) / 4)
                for (int xx = x0; xx < x1; xx += 1 + (x1 - x0) / 4) {
                    color_t c = s->px[(size_t)yy * s->stride + xx];
                    r += C_R(c); g += C_G(c); bl += C_B(c); al += C_A(c); n++;
                }
            d->px[(size_t)y * d->stride + x] = RGBA(r / n, g / n, bl / n, al / n);
        }
    }
    surface_free(s);
    return d;
}

static web_doc_t *picture_page(const char *url, surface_t *img)
{
    struct sb s = { 0 };
    const char *name = strrchr(url, '/');
    sb_add(&s, "<meta charset=utf-8>");
    sb_tag(&s, "title", name && name[1] ? name + 1 : url);
    sb_add(&s, "<body style=\"margin:0;background:#202332\"><img style=\"display:block;margin:0 auto;max-width:100%\" src=\"");
    sb_esc(&s, url);
    sb_add(&s, "\">");
    web_doc_t *d = sb_page(&s, url);
    if (d && web_image_count(d) > 0) web_set_image(d, 0, img);
    else surface_free(img);
    return d;
}

static bool ends_in(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcasecmp(s + a - b, suffix);
}

/* file:// pages come straight from the VFS; directories get an index page */
static web_doc_t *file_page(struct load *l, char *url)
{
    char *raw = strdup(url + 7);
    char *path = kmalloc(VFS_PATH_MAX);
    web_doc_t *d = NULL;
    if (!raw || !path) goto out;
    *query_of(raw) = 0;
    percent_decode(raw);
    if (!vfs_resolve("/", raw, path, VFS_PATH_MAX)) strlcpy(path, "/", VFS_PATH_MAX);
    struct vfs_stat st;
    if (vfs_stat(path, &st)) {
        d = message_page(url, tr("File not found"), tr("There is no file with this name."), path, false);
        goto out;
    }
    bool dir = st.type == VN_DIR;
    char *enc = kmalloc(URL_MAX);
    if (!enc) goto out;
    percent_encode(path, enc, URL_MAX, "/-._~!$&'()+,;=@");
    snprintf(url, URL_MAX, "file://%s%s", enc, dir && strcmp(path, "/") ? "/" : "");
    if (dir) {
        struct sb s = { 0 };
        sb_head(&s, path);
        sb_tag(&s, "h1", path);
        sb_add(&s, "<ul>");
        if (strcmp(path, "/")) { sb_add(&s, "<li>"); sb_link(&s, "../", tr("Parent directory")); sb_add(&s, "</li>"); }
        struct vfs_dirent *ent = kmalloc(sizeof(*ent) * 512);
        int n = ent ? vfs_list(path, ent, 512) : 0;
        for (int i = 0; i < n; i++) {
            bool sub = ent[i].type == VN_DIR;
            char link[400], name[140];
            percent_encode(ent[i].name, link, sizeof(link) - 2, "-._~!$&'()+,;=@");
            if (sub) strlcat(link, "/", sizeof(link));
            snprintf(name, sizeof(name), "%s%s", ent[i].name, sub ? "/" : "");
            sb_add(&s, "<li>");
            sb_link(&s, link, name);
            sb_add(&s, "</li>");
        }
        kfree(ent);
        sb_add(&s, "</ul>");
        d = sb_page(&s, url);
    } else {
        size_t size = 0;
        char *data = vfs_read_file(path, &size);
        if (!data) {
            d = message_page(url, tr("Could not load the page"), tr("The file could not be read."), path, true);
        } else if (image_is_supported(path)) {
            surface_t *img = shrink(image_decode(data, size), 1600);
            d = picture_page(url, img);
        } else {
            bool html = ends_in(path, ".html") || ends_in(path, ".htm") || ends_in(path, ".xhtml");
            d = web_parse(data, size, url, html ? "text/html" : "text/plain");
        }
        kfree(data);
        char status[96];
        snprintf(status, sizeof(status), tr("Local file  ·  %lu bytes"), size);
        load_status(l, status);
    }
    kfree(enc);
out:
    kfree(raw);
    kfree(path);
    return d;
}

/* a name for a downloaded file that the persistent volume takes */
static void file_name(const char *url, const char *disposition, char *out, size_t n)
{
    char name[128] = "";
    const char *p = strstr_ci(disposition, "filename*=");
    if (p) {
        const char *q = strstr(p, "''");
        if (q) {
            strlcpy(name, q + 2, sizeof(name));
            char *end = strchr(name, ';');
            if (end) *end = 0;
            percent_decode(name);
        }
    }
    if (!name[0] && (p = strstr_ci(disposition, "filename="))) {
        p += 9;
        char quote = *p == '"' ? *p++ : 0;
        size_t k = 0;
        while (*p && k + 1 < sizeof(name) && (quote ? *p != quote : *p != ';')) name[k++] = *p++;
        name[k] = 0;
    }
    if (!name[0]) {
        const char *end = url;
        while (*end && *end != '?' && *end != '#') end++;
        const char *start = end;
        while (start > url && start[-1] != '/') start--;
        strlcpy(name, start, MIN((size_t)(end - start) + 1, sizeof(name)));
        percent_decode(name);
    }
    size_t k = 0;
    for (const char *s = name; *s && k + 1 < n && k < 100; s++) {
        uint8_t c = (uint8_t)*s;
        if (c < 32 || strchr("/\\:*?\"<>|", c)) c = '_';
        if (!k && (c == '.' || c == ' ')) continue;
        out[k++] = (char)c;
    }
    out[k] = 0;
    if (!k) strlcpy(out, "download", n);
}

struct progress { struct browser *b; const char *name; uint64_t last; };

static void download_note(struct browser *b, const char *text)
{
    mutex_lock(&b->lock);
    strlcpy(b->dl_status, text, sizeof(b->dl_status));
    b->dl_until = uptime_ms() + 8000;
    post_tick(b);
    mutex_unlock(&b->lock);
}

static void progress(void *ctx, uint64_t done, uint64_t total)
{
    struct progress *p = ctx;
    if (uptime_ms() - p->last < 250) return;
    p->last = uptime_ms();
    char text[192];
    if (total) snprintf(text, sizeof(text), tr("Downloading %s: %lu of %lu KB"), p->name, done >> 10, total >> 10);
    else snprintf(text, sizeof(text), tr("Downloading %s: %lu KB"), p->name, done >> 10);
    download_note(p->b, text);
}

/* saves what the address holds into ~/Downloads; `body` if it is here already */
static void save_download(struct load *l, const char *url, const char *disposition, const char *body, size_t len)
{
    char name[120], *dir = kmalloc(VFS_PATH_MAX), *path = kmalloc(VFS_PATH_MAX);
    if (!dir || !path || !session_path("Downloads", dir, VFS_PATH_MAX)) goto out;
    vfs_mkdir(dir);
    file_name(url, disposition, name, sizeof(name));
    const char *dot = strrchr(name, '.');
    struct vfs_stat st;
    snprintf(path, VFS_PATH_MAX, "%s/%s", dir, name);
    for (int i = 2; i < 100 && !vfs_stat(path, &st); i++)
        snprintf(path, VFS_PATH_MAX, "%s/%.*s (%d)%s", dir, dot ? (int)(dot - name) : (int)strlen(name), name, i, dot ? dot : "");
    const char *shown = strrchr(path, '/') + 1;
    char err[160] = "";
    bool ok;
    if (body) {
        ok = vfs_write_file(path, body, len) >= 0;
    } else {
        struct progress p = { .b = l->b, .name = shown };
        char *wire = kmalloc(URL_MAX * 2);
        ok = false;
        if (wire) {
            wire_url(url, wire, URL_MAX * 2);
            ok = !net_http_download(wire, path, 0, progress, &p, err, sizeof(err));
        }
        kfree(wire);
    }
    char text[192];
    if (ok) snprintf(text, sizeof(text), tr("Saved to Downloads: %s"), shown);
    else snprintf(text, sizeof(text), tr("Download failed: %s"), err[0] ? err : shown);
    download_note(l->b, text);
    wm_notify(ok ? tr("Download finished") : tr("Download failed"), ok ? shown : text, ICON_BROWSER);
out:
    kfree(dir);
    kfree(path);
}

/* the document for an http(s) address, or NULL when it became a download */
static web_doc_t *web_page(struct load *l, char *url)
{
    struct net_info ni;
    if (!net_get_info(&ni))
        return message_page(url, tr("Could not load the page"), tr("No network adapter"), url, true);
    if (!ni.ip) {
        load_status(l, tr("Getting an address (DHCP)..."));
        net_dhcp(3000);
    }
    char status[192];
    snprintf(status, sizeof(status), tr("Loading %.100s ..."), url);
    load_status(l, status);
    struct http_result *r = kmalloc(sizeof(*r));
    if (!r) return NULL;
    bool save = false;
    int code = request(l, url, l->post, l->post_len, r, &save);
    web_doc_t *d = NULL;
    if (l->stop) goto out;
    if (code < 0) {
        bool cert = !strncasecmp(url, "https://", 8) && strstr_ci(r->error, "certificate");
        d = message_page(url, cert ? tr("This connection is not private") : tr("Could not load the page"),
                         r->error[0] ? r->error : tr("The server did not answer."),
                         cert ? tr("The server's certificate did not pass the check against the trusted root certificates, so the "
                                   "page was not loaded and nobody could read or change what you send.") : url, true);
        load_status(l, tr("Failed"));
        goto out;
    }
    if (save || (code < 300 && !displayable(r->content_type, r->disposition))) {
        mutex_lock(&l->b->lock);
        l->download = true;
        post_tick(l->b);
        mutex_unlock(&l->b->lock);
        save_download(l, url, r->disposition, save ? NULL : r->body, r->len);
        goto out;
    }
    if (r->tls[0]) snprintf(status, sizeof(status), tr("Secure  ·  %s  ·  HTTP %d  ·  %lu bytes"), r->tls, code, r->len);
    else snprintf(status, sizeof(status), tr("Done  ·  HTTP %d  ·  %lu bytes (not encrypted)"), code, r->len);
    mutex_lock(&l->b->lock);
    strlcpy(l->status, status, sizeof(l->status));
    strlcpy(l->tls, r->tls, sizeof(l->tls));
    mutex_unlock(&l->b->lock);
    l->visit = code < 400;
    if (!strncasecmp(r->content_type, "image/", 6)) {
        d = picture_page(url, shrink(image_decode(r->body, r->len), 1600));
    } else if (code >= 400 && !r->len) {
        char text[96];
        snprintf(text, sizeof(text), tr("The server answered with error %d."), code);
        d = message_page(url, tr("Could not load the page"), text, url, true);
    } else {
        d = web_parse(r->body ? r->body : "", r->len, url, r->content_type);
    }
out:
    kfree(r->body);
    kfree(r);
    return d;
}

static void free_load(struct load *l)
{
    web_free(l->doc);
    for (int i = l->npics_taken; i < l->npics; i++) surface_free(l->pic[i].img);
    kfree(l->post);
    kfree(l);
}

static void load_pictures(struct load *l, const char *page, char **url, int n)
{
    size_t pixels = 0;
    for (int i = 0; i < n && !l->stop; i++) {
        if (!url[i]) continue;
        size_t len = 0;
        char *data = pixels < PIXELS_MAX ? fetch_part(l, page, url[i], &len) : NULL;
        surface_t *img = data ? shrink(image_decode(data, len), 1600) : NULL;
        kfree(data);
        if (img) pixels += (size_t)img->w * (size_t)img->h;
        mutex_lock(&l->b->lock);
        if (l->npics < MAX_PICS) {
            l->pic[l->npics].index = i;
            l->pic[l->npics].img = img;
            l->npics++;
            post_tick(l->b);
        } else {
            surface_free(img);
        }
        mutex_unlock(&l->b->lock);
    }
}

static int load_thread(void *arg)
{
    struct load *l = arg;
    struct browser *b = l->b;
    char *url = kmalloc(URL_MAX);
    char **pics = kzalloc(sizeof(*pics) * MAX_PICS);
    web_doc_t *d = NULL;
    int npics = 0;
    if (url && pics) {
        strlcpy(url, l->url, URL_MAX);
        char *hash = strchr(url, '#');
        if (hash) *hash = 0;
        if (is_file(url)) {
            d = file_page(l, url);
            l->visit = true;
        } else {
            d = web_page(l, url);
        }
    }
    if (d && !l->stop) {
        for (int i = 0; i < web_css_count(d) && !l->stop; i++) {
            size_t len = 0;
            char *css = fetch_part(l, url, web_css_url(d, i), &len);
            if (css && len <= CSS_MAX) web_add_css(d, i, css, len);
            kfree(css);
        }
        /* a picture page brought its picture along */
        bool have = web_image_count(d) == 1 && !strcmp(web_image_url(d, 0), url);
        if (!have)
            for (int i = 0; i < web_image_count(d) && npics < MAX_PICS; i++) pics[npics++] = strdup(web_image_url(d, i));
        mutex_lock(&b->lock);
        strlcpy(l->final, url, sizeof(l->final));
        l->doc = d;                         /* from here on the window owns it */
        l->ready = true;
        post_tick(b);
        mutex_unlock(&b->lock);
        load_pictures(l, url, pics, npics);
    } else {
        web_free(d);
    }
    for (int i = 0; i < npics; i++) kfree(pics[i]);
    kfree(pics);
    kfree(url);

    /* whoever comes second, this thread or the closing window, frees */
    mutex_lock(&b->lock);
    l->done = true;
    bool mine = b->closed;
    int left = --b->refs;
    post_tick(b);
    mutex_unlock(&b->lock);
    if (mine) free_load(l);
    if (!left) kfree(b);
    return 0;
}

/* ---------------------------------------------------------------- tabs and navigation: the window's thread from here on */

static struct tab *current(struct browser *b) { return b->tabs[b->cur]; }

static rect_t page_view(const struct browser *b, int w, int h)
{
    return R(0, TOP_H, w, h - TOP_H - STATUS_H - (b->finding ? FIND_H : 0));
}

static void window_title(struct browser *b)
{
    struct tab *t = current(b);
    char title[96];
    const char *host = strstr(t->url, "://");
    if (t->title[0] && strcmp(t->title, "Zenith Web")) snprintf(title, sizeof(title), "%.70s - Zenith Web", t->title);
    else if (!t->title[0] && host) snprintf(title, sizeof(title), "%.70s - Zenith Web", host + 3);
    else strlcpy(title, "Zenith Web", sizeof(title));
    wm_set_title(b->win, title);
}

static void stop_tab(struct tab *t)
{
    if (!t->load) return;
    t->load->stop = true;
    t->load = NULL;
}

static void save_scroll(struct tab *t)
{
    if (t->shown >= 0 && t->shown < t->hlen) t->hist[t->shown].scroll = t->scroll;
}

static void history_add(struct tab *t, const char *url)
{
    if (t->hlen && t->hpos + 1 < HIST_MAX) t->hpos++;
    else if (t->hlen) memmove(t->hist, t->hist + 1, sizeof(*t->hist) * (HIST_MAX - 1));
    strlcpy(t->hist[t->hpos].url, url, sizeof(t->hist[0].url));
    t->hist[t->hpos].scroll = 0;
    t->hlen = t->hpos + 1;
}

/* a new document has arrived in the tab */
static void show_page(struct browser *b, struct tab *t, web_doc_t *d, const char *url, int nav)
{
    web_free(t->doc);
    t->doc = d;
    strlcpy(t->url, url, sizeof(t->url));
    if (t->anchor[0] && !strchr(t->url, '#')) {
        strlcat(t->url, "#", sizeof(t->url));
        strlcat(t->url, t->anchor, sizeof(t->url));
    }
    strlcpy(t->title, d ? web_title(d) : "", sizeof(t->title));
    if (nav == NAV_NEW || !t->hlen) history_add(t, t->url);
    else strlcpy(t->hist[t->hpos].url, t->url, sizeof(t->hist[0].url));
    t->shown = t->hpos;
    t->want_scroll = nav == NAV_HISTORY || nav == NAV_RELOAD ? t->hist[t->hpos].scroll : 0;
    t->scroll = 0;
    t->bookmarked = list_has("bookmarks", t->url);
    b->hover[0] = 0;
    if (t == current(b)) {
        b->finding = false;
        if (b->focus == F_FIND) b->focus = F_PAGE;
        window_title(b);
    }
}

static void navigate(struct browser *b, struct tab *t, const char *target, const char *post, size_t post_len, int nav)
{
    char url[URL_MAX];
    strlcpy(url, target, sizeof(url));
    if (!url[0]) return;
    if (!strcmp(url, "about:history/clear")) {
        char path[VFS_PATH_MAX];
        if (list_path("history", path, sizeof(path))) vfs_write_file(path, "", 0);
        strlcpy(url, "about:history", sizeof(url));
        nav = NAV_REPLACE;
    }
    save_scroll(t);
    b->hover[0] = 0;
    const char *frag = strchr(url, '#');
    /* a place on the page that is already here */
    if (!post && !t->load && t->doc && same_page(url, t->url) &&
        ((nav == NAV_NEW && frag) || (nav == NAV_HISTORY && (frag || strchr(t->url, '#'))))) {
        strlcpy(t->url, url, sizeof(t->url));
        if (nav == NAV_NEW) history_add(t, url);
        t->shown = t->hpos;
        if (nav == NAV_HISTORY) t->want_scroll = t->hist[t->hpos].scroll;
        else strlcpy(t->anchor, frag + 1, sizeof(t->anchor));
        return;
    }
    stop_tab(t);
    strlcpy(t->anchor, frag && nav != NAV_HISTORY && nav != NAV_RELOAD ? frag + 1 : "", sizeof(t->anchor));
    if (!strncmp(url, "about:", 6)) {
        t->tls[0] = 0;
        t->status[0] = 0;
        show_page(b, t, about_page(url), url, nav);
        return;
    }
    if (!is_web(url) && !is_file(url)) {
        strlcpy(t->status, tr("Zenith Web cannot open this kind of address."), sizeof(t->status));
        return;
    }
    struct load *l = kzalloc(sizeof(*l));
    if (!l) return;
    l->b = b;
    l->nav = nav;
    strlcpy(l->url, url, sizeof(l->url));
    if (post) {
        l->post = kmalloc(post_len + 1);
        if (l->post) {
            memcpy(l->post, post, post_len);
            l->post[post_len] = 0;
            l->post_len = post_len;
        }
    }
    mutex_lock(&b->lock);
    l->next = b->loads;
    b->loads = l;
    b->refs++;
    mutex_unlock(&b->lock);
    t->load = l;
    snprintf(t->status, sizeof(t->status), tr("Loading %.100s ..."), url);
    if (!thread_create_ex("web-load", load_thread, l, 0, -1, NULL, 128 * 1024)) {
        mutex_lock(&b->lock);
        l->done = true;
        b->refs--;
        mutex_unlock(&b->lock);
        strlcpy(t->status, tr("Failed"), sizeof(t->status));
    }
}

static void history_go(struct browser *b, struct tab *t, int delta)
{
    int to = t->hpos + delta;
    if (to < 0 || to >= t->hlen) return;
    save_scroll(t);
    t->shown = -1;
    t->hpos = to;
    t->refreshes = 0;
    navigate(b, t, t->hist[to].url, NULL, 0, NAV_HISTORY);
}

static void reload(struct browser *b, struct tab *t)
{
    char url[URL_MAX];
    strlcpy(url, t->url, sizeof(url));
    navigate(b, t, url, NULL, 0, NAV_RELOAD);
}

/* takes over what the loading threads have finished */
static void absorb(struct browser *b)
{
    mutex_lock(&b->lock);
    for (struct load **pp = &b->loads; *pp;) {
        struct load *l = *pp;
        struct tab *t = NULL;
        for (int i = 0; i < b->ntabs; i++) if (b->tabs[i]->load == l) t = b->tabs[i];
        if (t && l->download) {                         /* the page stays; the file comes in on its own */
            t->load = NULL;
            t->status[0] = 0;
            t = NULL;
        }
        if (t && l->ready && !l->taken) {
            l->taken = true;
            strlcpy(t->tls, l->tls, sizeof(t->tls));
            strlcpy(t->status, l->status, sizeof(t->status));
            show_page(b, t, l->doc, l->final, l->nav);
            l->doc = NULL;
            /* what a form posted is not an address to come back to; where it redirected to is */
            if (l->visit && (!l->post || strcmp(l->url, l->final)) && (is_web(t->url) || is_file(t->url)))
                list_change("history", t->url, t->title, true);
        } else if (t && !l->ready && l->status[0]) {
            strlcpy(t->status, l->status, sizeof(t->status));
        }
        if (t && l->taken && t->doc) {
            for (; l->npics_taken < l->npics; l->npics_taken++) {
                web_set_image(t->doc, l->pic[l->npics_taken].index, l->pic[l->npics_taken].img);
                l->pic[l->npics_taken].img = NULL;
            }
        }
        if (l->done) {
            if (t && !l->taken) strlcpy(t->status, tr("Failed"), sizeof(t->status));
            if (t) t->load = NULL;
            *pp = l->next;
            free_load(l);
            continue;
        }
        pp = &l->next;
    }
    mutex_unlock(&b->lock);
}

static struct tab *new_tab(struct browser *b, const char *url, bool front)
{
    if (b->ntabs >= MAX_TABS) return NULL;
    struct tab *t = kzalloc(sizeof(*t));
    if (!t) return NULL;
    t->hist = kzalloc(sizeof(*t->hist) * HIST_MAX);
    if (!t->hist) { kfree(t); return NULL; }
    t->shown = t->want_scroll = -1;
    b->tabs[b->ntabs++] = t;
    if (front) {
        b->cur = b->ntabs - 1;
        b->finding = false;
        b->focus = F_PAGE;
    }
    navigate(b, t, url, NULL, 0, NAV_NEW);
    if (front) window_title(b);
    return t;
}

static void free_tab(struct tab *t)
{
    web_free(t->doc);
    kfree(t->hist);
    kfree(t);
}

static void br_close(app_t *a)
{
    struct browser *b = a->data;
    mutex_lock(&b->lock);
    b->closed = true;
    mutex_unlock(&b->lock);
    a->quit = true;
}

static void select_tab(struct browser *b, int i)
{
    if (i < 0 || i >= b->ntabs || i == b->cur) return;
    b->cur = i;
    b->finding = false;
    b->focus = F_PAGE;
    b->hover[0] = 0;
    window_title(b);
}

static void close_tab(struct browser *b, int i)
{
    if (b->ntabs == 1) { br_close(b->app); return; }
    struct tab *t = b->tabs[i];
    stop_tab(t);
    free_tab(t);
    memmove(b->tabs + i, b->tabs + i + 1, sizeof(*b->tabs) * (size_t)(b->ntabs - i - 1));
    b->ntabs--;
    if (b->cur > i || b->cur >= b->ntabs) b->cur--;
    b->finding = false;
    b->focus = F_PAGE;
    b->hover[0] = 0;
    window_title(b);
}

static void follow(struct browser *b, const char *url, bool in_new_tab)
{
    struct tab *t = current(b);
    char to[URL_MAX];
    strlcpy(to, url, sizeof(to));
    if (!may_follow(t->url, to)) {
        strlcpy(t->status, tr("Zenith Web cannot open this kind of address."), sizeof(t->status));
        return;
    }
    if (in_new_tab) { new_tab(b, to, false); return; }
    t->refreshes = 0;
    navigate(b, t, to, NULL, 0, NAV_NEW);
}

static void send_form(struct browser *b)
{
    struct tab *t = current(b);
    struct web_submit *s = kmalloc(sizeof(*s));
    if (!s) return;
    if (web_form(t->doc, s) && may_follow(t->url, s->url)) {
        web_blur(t->doc);
        t->refreshes = 0;
        if (s->post) navigate(b, t, s->url, s->body, strlen(s->body), NAV_NEW);
        else navigate(b, t, s->url, NULL, 0, NAV_NEW);
    }
    kfree(s);
}

static void toggle_bookmark(struct browser *b)
{
    struct tab *t = current(b);
    if (!is_web(t->url) && !is_file(t->url)) return;
    t->bookmarked = !list_has("bookmarks", t->url);
    list_change("bookmarks", t->url, t->title, t->bookmarked);
    strlcpy(t->status, t->bookmarked ? tr("Bookmark added") : tr("Bookmark removed"), sizeof(t->status));
}

static void find_jump(struct browser *b, bool jump)
{
    struct tab *t = current(b);
    b->find_count = 0;
    if (!t->doc) return;
    int y = 0;
    b->find_count = web_find(t->doc, b->find.text, b->find_n, &y);
    if (b->find_count && b->find_n >= b->find_count) {
        b->find_n = 0;
        web_find(t->doc, b->find.text, 0, &y);
    }
    if (jump && b->find_count) {
        rect_t v = page_view(b, b->win->cw, b->win->ch);
        t->scroll = y - v.h / 3;
    }
}

static void open_find(struct browser *b)
{
    b->finding = true;
    b->focus = F_FIND;
    b->find.all = true;
    b->find.cur = (int)strlen(b->find.text);
    b->find_n = 0;
    find_jump(b, true);
}

static void close_find(struct browser *b)
{
    struct tab *t = current(b);
    int y;
    b->finding = false;
    b->focus = F_PAGE;
    if (t->doc) web_find(t->doc, "", 0, &y);
}

static void focus_address(struct browser *b)
{
    struct tab *t = current(b);
    const char *url = t->load ? t->load->url : t->url;
    strlcpy(b->addr.text, strcmp(url, "about:home") ? url : "", sizeof(b->addr.text));
    b->addr.cur = (int)strlen(b->addr.text);
    b->addr.all = true;
    b->focus = F_ADDR;
}

/* ---------------------------------------------------------------- a line of text being typed */

static void edit_insert(struct edit *e, const char *s, size_t n)
{
    size_t len = strlen(e->text);
    if (len + n >= sizeof(e->text)) return;
    memmove(e->text + e->cur + n, e->text + e->cur, len - (size_t)e->cur + 1);
    memcpy(e->text + e->cur, s, n);
    e->cur += (int)n;
}

static void edit_clear(struct edit *e) { e->text[0] = 0; e->cur = 0; e->all = false; }

/* true when the text changed */
static bool edit_key(struct edit *e, const struct gui_event *ev)
{
    bool ctrl = (ev->mods & MOD_CTRL) && !(ev->mods & MOD_ALTGR);
    int len = (int)strlen(e->text);
    e->cur = CLAMP(e->cur, 0, len);
    if (ctrl) {
        if (ev->key == KEY_A) e->all = true;
        else if ((ev->key == KEY_C || ev->key == KEY_X) && len) {
            clipboard_set(e->text, (size_t)len);
            if (ev->key == KEY_X) { edit_clear(e); return true; }
        } else if (ev->key == KEY_V) {
            char *c = clipboard_get();
            if (!c) return false;
            if (e->all) edit_clear(e);
            for (const char *p = c; *p; p++) if ((uint8_t)*p >= 32) edit_insert(e, p, 1);
            kfree(c);
            return true;
        }
        return false;
    }
    if (ev->key == KEY_BACKSPACE || ev->key == KEY_DELETE) {
        if (e->all) { edit_clear(e); return true; }
        if (ev->key == KEY_BACKSPACE && e->cur) {
            int k = utf8_prev_len(e->text, e->text + e->cur);
            memmove(e->text + e->cur - k, e->text + e->cur, (size_t)(len - e->cur) + 1);
            e->cur -= k;
            return true;
        }
        if (ev->key == KEY_DELETE && e->cur < len) {
            const char *p = e->text + e->cur;
            utf8_next(&p);
            memmove(e->text + e->cur, p, strlen(p) + 1);
            return true;
        }
        return false;
    }
    if (ev->key == KEY_LEFT) { if (e->cur) e->cur -= utf8_prev_len(e->text, e->text + e->cur); e->all = false; return false; }
    if (ev->key == KEY_RIGHT) {
        if (e->cur < len) { const char *p = e->text + e->cur; utf8_next(&p); e->cur = (int)(p - e->text); }
        e->all = false;
        return false;
    }
    if (ev->key == KEY_HOME) { e->cur = 0; e->all = false; return false; }
    if (ev->key == KEY_END) { e->cur = len; e->all = false; return false; }
    if (ev->ch >= 32 && ev->ch != 127) {
        if (e->all) edit_clear(e);
        char enc[4];
        int k = utf8_encode(ev->ch, enc);
        edit_insert(e, enc, (size_t)k);
        return true;
    }
    return false;
}

/* how far the text is moved left so the cursor stays in the field */
static int edit_shift(const struct edit *e, int width)
{
    int cx = font_text_width_n(font_ui_lg, e->text, e->cur);
    return cx > width - 4 ? cx - width + 4 : 0;
}

static void edit_click(struct edit *e, rect_t r, int mx)
{
    int x = r.x + 10 - edit_shift(e, r.w - 20);
    const char *p = e->text;
    while (*p) {
        const char *q = p;
        uint32_t cp = utf8_next(&q);
        int w = font_char_width(font_ui_lg, cp);
        if (mx < x + w / 2) break;
        x += w;
        p = q;
    }
    e->cur = (int)(p - e->text);
    e->all = false;
}

static void edit_draw(surface_t *s, rect_t r, const struct edit *e, bool focused, const char *shown, const char *placeholder)
{
    gfx_round_rect(s, r.x, r.y, r.w, r.h, 8, focused ? color_darken(theme.surface, 6) : theme.surface);
    gfx_round_outline(s, r.x, r.y, r.w, r.h, 8, focused ? theme.accent : ALPHA(0xFFFFFF, 30));
    surface_t sub = *s;
    sub.clip = rect_intersect(s->clip, R(r.x + 8, r.y, r.w - 16, r.h));
    int fh = font_height(font_ui_lg), ty = r.y + (r.h - fh) / 2;
    int x = r.x + 10;
    const char *text = focused ? e->text : shown;
    if (focused) x -= edit_shift(e, r.w - 20);
    if (focused && e->all && text[0]) gfx_fill(&sub, x, ty, font_text_width(font_ui_lg, text), fh, ALPHA(theme.accent, 110));
    if (text[0]) gfx_text(&sub, font_ui_lg, x, ty, text, theme.text);
    else if (placeholder) gfx_text(&sub, font_ui_lg, x, ty, placeholder, theme.text_faint);
    if (focused && !e->all) gfx_fill(&sub, x + font_text_width_n(font_ui_lg, text, e->cur), ty + 1, 2, fh - 2, theme.accent);
}

/* ---------------------------------------------------------------- the window */

static int tab_width(const struct browser *b, int w) { return MIN(200, (w - 48) / MAX(b->ntabs, 1)); }
static rect_t address_rect(int w) { return R(164, TABS_H + 6, w - 164 - 48, 34); }
static rect_t find_rect(int h) { return R(12, h - STATUS_H - FIND_H + 5, 300, 30); }

static void draw_tabs(struct browser *b, surface_t *s)
{
    int w = tab_width(b, s->w);
    gfx_fill(s, 0, 0, s->w, TABS_H, color_darken(theme.panel, 8));
    for (int i = 0; i < b->ntabs; i++) {
        struct tab *t = b->tabs[i];
        int x = 8 + i * w;
        bool on = i == b->cur;
        gfx_round_rect(s, x, 5, w - 3, TABS_H - 2, 8, on ? theme.panel : ALPHA(0xFFFFFF, 10));
        const char *title = t->load && !t->title[0] ? tr("Loading...") : t->title[0] ? t->title : tr("New tab");
        int left = x + 10;
        if (t->load) { gfx_circle(s, (float)left + 3, 20, 3.5f, theme.accent); left += 12; }
        if (w > 56) gfx_text_ellipsis(s, font_ui, left, 11, x + w - 26 - left, title, on ? theme.text : theme.text_dim);
        gfx_text(s, font_ui, x + w - 20, 11, "×", theme.text_dim);
    }
    gfx_text(s, font_ui_lg, 8 + b->ntabs * w + 10, 10, "+", theme.text);
    gfx_fill(s, 0, TABS_H, s->w, BAR_H, theme.panel);
}

static void draw_star(surface_t *s, float cx, float cy, bool filled)
{
    static const float at[10][2] = {
        { 0, -10 }, { 2.4f, -3.2f }, { 9.5f, -3.1f }, { 3.8f, 1.2f }, { 5.9f, 8.1f },
        { 0, 4 }, { -5.9f, 8.1f }, { -3.8f, 1.2f }, { -9.5f, -3.1f }, { -2.4f, -3.2f },
    };
    for (int i = 0; i < 10; i++) {
        const float *p = at[i], *q = at[(i + 1) % 10];
        if (filled) gfx_triangle(s, cx, cy, cx + p[0], cy + p[1], cx + q[0], cy + q[1], theme.warning);
        gfx_line_w(s, cx + p[0], cy + p[1], cx + q[0], cy + q[1], 1.4f, filled ? theme.warning : theme.text_dim);
    }
}

static void draw_scrollbar(struct browser *b, surface_t *s, rect_t v, struct tab *t)
{
    int content = t->doc ? web_height(t->doc) : 0;
    if (content <= v.h) return;
    int th = MAX(30, v.h * v.h / content);
    int ty = v.y + (v.h - th) * t->scroll / MAX(content - v.h, 1);
    gfx_fill(s, v.x + v.w - GUTTER, v.y, GUTTER, v.h, ALPHA(0x000000, 14));
    gfx_round_rect(s, v.x + v.w - GUTTER + 2, ty + 1, GUTTER - 4, th - 2, 4, ALPHA(0x000000, b->dragging ? 150 : 90));
}

static void clamp_scroll(struct tab *t, int view_h)
{
    int content = t->doc ? web_height(t->doc) : 0;
    t->scroll = CLAMP(t->scroll, 0, MAX(0, content - view_h));
}

static void br_paint(app_t *a, surface_t *s)
{
    struct browser *b = a->data;
    ui_t *u = &a->ui;
    int W = s->w, H = s->h;
    absorb(b);

    /* a page that wants to be somewhere else right away */
    struct tab *t = current(b);
    if (t->doc && !t->load && t->refreshes < 4) {
        const char *to = web_refresh_url(t->doc);
        if (to && !same_page(to, t->url) && may_follow(t->url, to)) {
            char url[URL_MAX];
            strlcpy(url, to, sizeof(url));
            t->refreshes++;
            navigate(b, t, url, NULL, 0, NAV_REPLACE);
        }
    }

    rect_t v = page_view(b, W, H);
    if (t->doc) {
        web_layout(t->doc, v.w);                        /* the scrollbar lies over the page */
        if (t->want_scroll >= 0) { t->scroll = t->want_scroll; t->want_scroll = -1; }
        if (t->anchor[0]) {
            int y = web_anchor(t->doc, t->anchor);
            if (y >= 0) t->scroll = y;
            t->anchor[0] = 0;
        }
        clamp_scroll(t, v.h);
        if (b->finding) find_jump(b, false);
        web_paint(t->doc, s, v, t->scroll, b->hover);
        draw_scrollbar(b, s, v, t);
    } else {
        gfx_fill(s, v.x, v.y, v.w, v.h, HEX(0xF7F8FC));
        if (t->load) gfx_text_center(s, font_ui_lg, v, tr("Loading..."), HEX(0x5A6078));
    }

    draw_tabs(b, s);
    if (ui_button(u, R(8, TABS_H + 7, 34, 32), "←", BTN_FLAT)) history_go(b, current(b), -1);
    if (ui_button(u, R(46, TABS_H + 7, 34, 32), "→", BTN_FLAT)) history_go(b, current(b), 1);
    if (current(b)->load) {
        if (ui_button(u, R(84, TABS_H + 7, 34, 32), "×", BTN_FLAT)) {
            stop_tab(current(b));
            strlcpy(current(b)->status, tr("Stopped"), sizeof(current(b)->status));
        }
    } else if (ui_icon_button(u, R(84, TABS_H + 7, 34, 32), ICON_RESTART, tr("Reload"))) {
        reload(b, current(b));
    }
    if (ui_icon_button(u, R(122, TABS_H + 7, 34, 32), ICON_HOME, tr("Home"))) follow(b, "about:home", false);
    t = current(b);
    if (ui_button(u, R(W - 42, TABS_H + 7, 34, 32), "", BTN_FLAT)) toggle_bookmark(b);
    draw_star(s, (float)W - 25, (float)TABS_H + 23, t->bookmarked);

    rect_t ar = address_rect(W);
    bool secure = t->tls[0] && !strncasecmp(t->url, "https://", 8) && !t->load && b->focus != F_ADDR;
    if (secure) {
        /* a small padlock in front of the address */
        int lx = ar.x + 10, ly = ar.y + 9;
        gfx_ring(s, (float)lx + 6, (float)ly + 6, 4.5f, 2, theme.success);
        gfx_round_rect(s, lx, ly + 6, 12, 10, 2, theme.success);
        ar.x += 22;
        ar.w -= 22;
    }
    const char *url = t->load ? t->load->url : t->url;
    edit_draw(s, ar, &b->addr, b->focus == F_ADDR, strcmp(url, "about:home") ? url : "", tr("Search or enter an address"));
    if (t->load) {
        int x = (int)(uptime_ms() / 3 % (uint64_t)(W + 200)) - 200;
        gfx_fill(s, MAX(0, x), TOP_H - 2, MIN(200, x + 200), 2, theme.accent);
    }

    if (b->finding) {
        int y = H - STATUS_H - FIND_H;
        gfx_fill(s, 0, y, W, FIND_H, theme.panel);
        edit_draw(s, find_rect(H), &b->find, b->focus == F_FIND, b->find.text, tr("Find on this page"));
        char count[48];
        snprintf(count, sizeof(count), "%d/%d", b->find_count ? b->find_n + 1 : 0, b->find_count);
        gfx_text(s, font_ui, 322, y + 12, count, theme.text_dim);
        if (ui_button(u, R(390, y + 5, 34, 30), "↑", BTN_SUBTLE) && b->find_count) {
            b->find_n = (b->find_n + b->find_count - 1) % b->find_count;
            find_jump(b, true);
        }
        if (ui_button(u, R(428, y + 5, 34, 30), "↓", BTN_SUBTLE) && b->find_count) {
            b->find_n = (b->find_n + 1) % b->find_count;
            find_jump(b, true);
        }
        if (ui_button(u, R(466, y + 5, 34, 30), "×", BTN_SUBTLE)) close_find(b);
    }

    gfx_fill(s, 0, H - STATUS_H, W, STATUS_H, theme.panel);
    char status[URL_MAX];
    mutex_lock(&b->lock);
    if (b->hover[0]) strlcpy(status, b->hover, sizeof(status));
    else if (b->dl_until > uptime_ms()) strlcpy(status, b->dl_status, sizeof(status));
    else strlcpy(status, current(b)->status, sizeof(status));
    mutex_unlock(&b->lock);
    surface_t ss = *s;
    ss.clip = rect_intersect(s->clip, R(0, H - STATUS_H, W - 10, STATUS_H));
    gfx_text_ellipsis(&ss, font_ui, 12, H - STATUS_H + 4, W - 24, status, theme.text_dim);

    bool busy = false;
    for (int i = 0; i < b->ntabs; i++) if (b->tabs[i]->load) busy = true;
    if (busy != b->timer_on) {
        b->timer_on = busy;
        wm_set_timer(b->win, busy ? 120 : 0);
    }
}

static void mouse_down(struct browser *b, const struct gui_event *ev, int W, int H)
{
    int x = ev->x, y = ev->y;
    b->pressed[0] = 0;
    b->pressed_control = NULL;
    if (y < TABS_H) {
        int w = tab_width(b, W), i = (x - 8) / MAX(w, 1);
        if (x >= 8 && i < b->ntabs) {
            if (ev->button == BTN_MIDDLE || (ev->button == BTN_LEFT && x >= 8 + i * w + w - 28)) close_tab(b, i);
            else if (ev->button == BTN_LEFT) select_tab(b, i);
        } else if (ev->button == BTN_LEFT && x >= 8 + b->ntabs * w && x < 8 + b->ntabs * w + 32) {
            if (new_tab(b, "about:home", true)) focus_address(b);
        }
        return;
    }
    if (ev->button != BTN_LEFT && ev->button != BTN_MIDDLE) return;
    rect_t ar = address_rect(W);
    if (y < TOP_H) {
        if (rect_has(ar, x, y)) {
            if (b->focus != F_ADDR) focus_address(b);
            else edit_click(&b->addr, ar, x);
        } else {
            b->focus = F_PAGE;
        }
        return;
    }
    rect_t v = page_view(b, W, H);
    if (b->finding && rect_has(find_rect(H), x, y)) {
        b->focus = F_FIND;
        edit_click(&b->find, find_rect(H), x);
        return;
    }
    if (!rect_has(v, x, y)) return;
    b->focus = F_PAGE;
    struct tab *t = current(b);
    if (!t->doc) return;
    int content = web_height(t->doc);
    if (x >= v.x + v.w - GUTTER && content > v.h) {
        int th = MAX(30, v.h * v.h / content), ty = v.y + (v.h - th) * t->scroll / MAX(content - v.h, 1);
        if (y < ty || y >= ty + th) t->scroll = (y - v.y - th / 2) * (content - v.h) / MAX(v.h - th, 1);
        clamp_scroll(t, v.h);
        b->dragging = true;
        b->drag_from = y;
        b->drag_scroll = t->scroll;
        return;
    }
    struct web_hit hit = web_hit(t->doc, x - v.x, y - v.y + t->scroll);
    if (hit.url) strlcpy(b->pressed, hit.url, sizeof(b->pressed));
    b->pressed_control = hit.control;
    if (!hit.control) web_blur(t->doc);
}

static void mouse_up(struct browser *b, const struct gui_event *ev, int W, int H)
{
    if (b->dragging) { b->dragging = false; return; }
    rect_t v = page_view(b, W, H);
    struct tab *t = current(b);
    if (!t->doc || !rect_has(v, ev->x, ev->y)) return;
    struct web_hit hit = web_hit(t->doc, ev->x - v.x, ev->y - v.y + t->scroll);
    if (hit.control && hit.control == b->pressed_control && ev->button == BTN_LEFT) {
        if (web_click(t->doc, hit.control) == WEB_ACT_SUBMIT) send_form(b);
    } else if (hit.url && b->pressed[0] && !strcmp(hit.url, b->pressed)) {
        follow(b, b->pressed, ev->button == BTN_MIDDLE || (ev->mods & MOD_CTRL));
    }
    b->pressed[0] = 0;
    b->pressed_control = NULL;
}

static void mouse_move(struct browser *b, const struct gui_event *ev, int W, int H)
{
    struct tab *t = current(b);
    rect_t v = page_view(b, W, H);
    if (b->dragging && t->doc) {
        int content = web_height(t->doc), th = MAX(30, v.h * v.h / MAX(content, 1));
        t->scroll = b->drag_scroll + (ev->y - b->drag_from) * (content - v.h) / MAX(v.h - th, 1);
        clamp_scroll(t, v.h);
        return;
    }
    b->hover[0] = 0;
    if (t->doc && rect_has(v, ev->x, ev->y) && ev->x < v.x + v.w - GUTTER) {
        struct web_hit hit = web_hit(t->doc, ev->x - v.x, ev->y - v.y + t->scroll);
        if (hit.url) strlcpy(b->hover, hit.url, sizeof(b->hover));
    }
}

static void key_down(struct browser *b, const struct gui_event *ev)
{
    struct tab *t = current(b);
    bool ctrl = (ev->mods & MOD_CTRL) && !(ev->mods & MOD_ALTGR);
    bool enter = ev->key == KEY_ENTER || ev->key == KEY_KPENTER;
    if (ctrl) {
        switch (ev->key) {
        case KEY_T: if (new_tab(b, "about:home", true)) focus_address(b); return;
        case KEY_W: close_tab(b, b->cur); return;
        case KEY_TAB: select_tab(b, (b->cur + ((ev->mods & MOD_SHIFT) ? b->ntabs - 1 : 1)) % b->ntabs); return;
        case KEY_L: focus_address(b); return;
        case KEY_D: toggle_bookmark(b); return;
        case KEY_F: open_find(b); return;
        case KEY_H: follow(b, "about:history", false); return;
        case KEY_R: reload(b, t); return;
        }
    }
    if (ev->mods & MOD_ALT) {
        if (ev->key == KEY_LEFT) history_go(b, t, -1);
        if (ev->key == KEY_RIGHT) history_go(b, t, 1);
        if (ev->key == KEY_HOME) follow(b, "about:home", false);
        return;
    }
    if (ev->key == KEY_F5) { reload(b, t); return; }
    if (b->focus == F_ADDR) {
        if (ev->key == KEY_ESC) b->focus = F_PAGE;
        else if (enter) {
            char url[URL_MAX];
            from_input(b->addr.text, url, sizeof(url));
            b->focus = F_PAGE;
            t->refreshes = 0;
            if (url[0]) navigate(b, t, url, NULL, 0, NAV_NEW);
        } else {
            edit_key(&b->addr, ev);
        }
        return;
    }
    if (b->focus == F_FIND) {
        if (ev->key == KEY_ESC) close_find(b);
        else if (enter) {
            if (b->find_count) b->find_n = (b->find_n + ((ev->mods & MOD_SHIFT) ? b->find_count - 1 : 1)) % b->find_count;
            find_jump(b, true);
        } else if (edit_key(&b->find, ev)) {
            b->find_n = 0;
            find_jump(b, true);
        }
        return;
    }
    if (t->doc && web_has_focus(t->doc)) {
        int act = WEB_ACT_NONE;
        if (ev->key == KEY_ESC) web_blur(t->doc);
        else if (ev->key == KEY_BACKSPACE) act = web_input(t->doc, 8);
        else if (enter) act = web_input(t->doc, 13);
        else if (ctrl && ev->key == KEY_V) {
            char *c = clipboard_get();
            for (const char *p = c; p && *p;) {
                uint32_t cp = utf8_next(&p);
                if (cp >= 32) web_input(t->doc, cp);
            }
            kfree(c);
        } else if (ev->ch >= 32 && !ctrl) {
            act = web_input(t->doc, ev->ch);
        }
        if (act == WEB_ACT_SUBMIT) send_form(b);
        return;
    }
    rect_t v = page_view(b, b->win->cw, b->win->ch);
    if (ev->key == KEY_ESC) {
        if (b->finding) close_find(b);
        else stop_tab(t);
    }
    if (ev->key == KEY_BACKSPACE) history_go(b, t, (ev->mods & MOD_SHIFT) ? 1 : -1);
    if (ev->key == KEY_DOWN) t->scroll += 48;
    if (ev->key == KEY_UP) t->scroll -= 48;
    if (ev->key == KEY_PAGEDOWN || (ev->key == KEY_SPACE && !(ev->mods & MOD_SHIFT))) t->scroll += v.h - 40;
    if (ev->key == KEY_PAGEUP || (ev->key == KEY_SPACE && (ev->mods & MOD_SHIFT))) t->scroll -= v.h - 40;
    if (ev->key == KEY_HOME) t->scroll = 0;
    if (ev->key == KEY_END && t->doc) t->scroll = web_height(t->doc);
    clamp_scroll(t, v.h);
}

static int br_event(app_t *a, struct gui_event *ev)
{
    struct browser *b = a->data;
    int W = b->win->cw, H = b->win->ch;
    switch (ev->type) {
    case EV_KEY_DOWN: key_down(b, ev); break;
    case EV_MOUSE_DOWN: mouse_down(b, ev, W, H); break;
    case EV_MOUSE_UP: mouse_up(b, ev, W, H); break;
    case EV_MOUSE_MOVE: mouse_move(b, ev, W, H); break;
    case EV_MOUSE_LEAVE: b->hover[0] = 0; break;
    case EV_MOUSE_WHEEL: {
        struct tab *t = current(b);
        t->scroll -= ev->wheel * 60;
        clamp_scroll(t, page_view(b, W, H).h);
        break;
    }
    }
    return 1;
}

int browser_main(void *arg)
{
    struct browser *b = kzalloc(sizeof(*b));
    if (!b) { kfree(arg); return 1; }
    b->lock = (mutex_t)MUTEX_INIT("browser");
    b->refs = 1;
    app_t a = { 0 };
    b->app = &a;
    a.data = b;
    a.win = wm_create("Zenith Web", 1000, 660, WF_RESIZABLE);
    if (!a.win) { kfree(b); kfree(arg); return 1; }
    b->win = a.win;
    wm_set_icon(a.win, ICON_BROWSER);
    wm_set_min_size(a.win, 560, 360);
    a.on_paint = br_paint;
    a.on_event = br_event;
    a.on_close = br_close;
    char *first = kmalloc(URL_MAX);
    if (first) from_input(arg ? (const char *)arg : "about:home", first, URL_MAX);
    kfree(arg);
    int r = 1;
    if (first && new_tab(b, first, true)) r = app_run(&a);
    else wm_destroy(a.win);
    kfree(first);

    for (int i = 0; i < b->ntabs; i++) {
        stop_tab(b->tabs[i]);
        free_tab(b->tabs[i]);
    }
    mutex_lock(&b->lock);
    b->closed = true;
    for (struct load *l = b->loads; l;) {
        struct load *next = l->next;
        l->stop = true;
        if (l->done) free_load(l);                      /* else its thread does */
        l = next;
    }
    b->loads = NULL;
    int left = --b->refs;
    mutex_unlock(&b->lock);
    if (!left) kfree(b);
    return r;
}
