/*
 * The page engine of Zenith Web on the development machine.
 *   web_test                      runs the checks
 *   web_test page.html out.ppm [width]   renders a page to look at
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include "../../kernel/apps/web/web.h"

/* what the engine and the graphics code take from the kernel */
void *kmalloc(size_t n) { return malloc(n); }
void *kzalloc(size_t n) { return calloc(1, n); }
void *krealloc(void *p, size_t n) { return realloc(p, n); }
void kfree(void *p) { free(p); }
void klog(const char *fmt, ...) { (void)fmt; }
void panic(const char *fmt, ...) { fprintf(stderr, "panic: %s\n", fmt); exit(1); }
void *memset32(uint32_t *d, uint32_t v, size_t n) { for (size_t i = 0; i < n; i++) d[i] = v; return d; }
char *strstr_ci(const char *h, const char *n)
{
    size_t l = strlen(n);
    for (; *h; h++) if (!strncasecmp(h, n, l)) return (char *)h;
    return NULL;
}

double k_pow(double a, double b) { return pow(a, b); }
double k_sqrt(double x) { return sqrt(x); }
double k_fabs(double x) { return fabs(x); }
double k_floor(double x) { return floor(x); }
double k_fmod(double a, double b) { return fmod(a, b); }
double k_sin(double x) { return sin(x); }
double k_cos(double x) { return cos(x); }
double k_atan2(double y, double x) { return atan2(y, x); }

static int fails, checks;
#define CHECK(cond, what) do { checks++; if (!(cond)) { fails++; printf("FAIL: %s (line %d)\n", what, __LINE__); } } while (0)

static web_doc_t *page(const char *html, int width)
{
    web_doc_t *d = web_parse(html, strlen(html), "http://example.test/dir/page.html", "text/html");
    web_layout(d, width);
    return d;
}

static int anchor_y(web_doc_t *d, const char *name) { return web_anchor(d, name); }

/* the first place whose click leads to `url` */
static bool link_at(web_doc_t *d, const char *url, int *x, int *y)
{
    for (int py = 0; py < web_height(d); py += 2)
        for (int px = 0; px < 800; px += 3) {
            struct web_hit h = web_hit(d, px, py);
            if (h.url && !strcmp(h.url, url)) { *x = px; *y = py; return true; }
        }
    return false;
}

static void *control_at(web_doc_t *d, int nth)
{
    void *seen[32];
    int n = 0;
    for (int py = 0; py < web_height(d); py += 2)
        for (int px = 0; px < 800; px += 3) {
            struct web_hit h = web_hit(d, px, py);
            if (!h.control) continue;
            int i = 0;
            while (i < n && seen[i] != h.control) i++;
            if (i == n && n < 32) seen[n++] = h.control;
        }
    return nth < n ? seen[nth] : NULL;
}

static void resolve(const char *base, const char *href, const char *want)
{
    char out[1024];
    web_resolve_url(base, href, out, sizeof(out));
    CHECK(!strcmp(out, want), want);
    if (strcmp(out, want)) printf("      got %s\n", out);
}

static void checks_run(void)
{
    const char *b = "https://host.test:8443/a/b/c.html?x=1#top";
    resolve(b, "d.html", "https://host.test:8443/a/b/d.html");
    resolve(b, "../d.html", "https://host.test:8443/a/d.html");
    resolve(b, "./", "https://host.test:8443/a/b/");
    resolve(b, "/e?q=/../x", "https://host.test:8443/e?q=/../x");
    resolve(b, "//other.test/f", "https://other.test/f");
    resolve(b, "?y=2", "https://host.test:8443/a/b/c.html?y=2");
    resolve(b, "#s", "https://host.test:8443/a/b/c.html?x=1#s");
    resolve(b, "mailto:a@b.test", "mailto:a@b.test");
    resolve("http://h.test", "p", "http://h.test/p");

    web_doc_t *d = page("<title> A  &amp; B </title><h1 id=t>Head</h1><p>one two <a href='next.html'>the link</a> three</p>"
                        "<div id=low style='margin-top:40px'>low</div>", 800);
    CHECK(!strcmp(web_title(d), "A & B"), "title with entity and spaces");
    CHECK(anchor_y(d, "t") >= 8 && anchor_y(d, "low") > anchor_y(d, "t") + 60, "blocks are stacked with margins");
    int x, y;
    CHECK(link_at(d, "http://example.test/dir/next.html", &x, &y), "link is clickable at its resolved address");
    CHECK(web_find(d, "THE LINK", 0, &y) == 1 && y > 0, "find ignores case");
    CHECK(web_find(d, "e", 0, &y) >= 4, "find counts every occurrence");
    web_free(d);

    d = page("<style>.gone{display:none} #w p{margin:0} div > .c{color:red}</style>"
             "<div class=gone><a href=hidden.html>x</a></div><a href=shown.html>y</a>", 800);
    CHECK(!link_at(d, "http://example.test/dir/hidden.html", &x, &y), "display:none hides");
    CHECK(link_at(d, "http://example.test/dir/shown.html", &x, &y), "the rest is there");
    web_free(d);

    d = page("<style>:root{--w:300px}#box{width:var(--w);margin:0 auto}</style><body style='margin:0'><div id=box><a href=c>centre</a></div>", 800);
    CHECK(link_at(d, "http://example.test/dir/c", &x, &y) && x >= 248 && x < 262, "custom property, width and auto margins");
    web_free(d);

    d = page("<body style='margin:0'><table width=600 cellspacing=0><tr><td width=200>a</td><td><a href=r>right</a></td></tr></table>", 800);
    CHECK(link_at(d, "http://example.test/dir/r", &x, &y) && x >= 195 && x < 260, "table columns");
    web_free(d);

    d = page("<body style='margin:0'><nav style='display:flex;justify-content:space-between'><a href=l>left</a><a href=r>right</a></nav>", 600);
    int lx, ly;
    CHECK(link_at(d, "http://example.test/dir/l", &lx, &ly) && link_at(d, "http://example.test/dir/r", &x, &y) && y == ly && x > 550,
          "flex row, pushed to both sides");
    web_free(d);

    d = page("<form action=/search><input name=q value='a b'><input type=hidden name=h value='&amp;1'><input type=checkbox name=c checked>"
             "<select name=s><option value=1>one<option value=2 selected>two</select><input type=submit value=Go name=go></form>", 800);
    void *text = control_at(d, 0);
    CHECK(text && web_click(d, text) == WEB_ACT_CHANGED && web_has_focus(d), "text field takes the focus");
    web_input(d, 8);
    web_input(d, 0xE4);
    CHECK(web_input(d, 13) == WEB_ACT_SUBMIT, "enter sends the form");
    static struct web_submit s;
    CHECK(web_form(d, &s) && !s.post, "form data");
    CHECK(!strcmp(s.url, "http://example.test/search?q=a+%C3%A4&h=%261&c=on&s=2"), "form is encoded");
    if (strstr(s.url, "search")) { if (strcmp(s.url, "http://example.test/search?q=a+%C3%A4&h=%261&c=on&s=2")) printf("      got %s\n", s.url); }
    web_free(d);

    d = page("<form method=post><input type=password name=p><button name=b value=ok>Send it</button></form>", 800);
    void *button = control_at(d, 1);
    CHECK(button && web_click(d, button) == WEB_ACT_SUBMIT && web_form(d, &s) && s.post && !strcmp(s.body, "p=&b=ok") &&
          !strcmp(s.url, "http://example.test/dir/page.html"), "post form, button value");
    web_free(d);

    d = web_parse("Gr\xFC\xDF dich\nline 2", 17, "http://x.test/a.txt", "text/plain");
    web_layout(d, 400);
    CHECK(web_find(d, "Gr\xC3\xBC\xC3\x9F", 0, &y) == 1, "Windows-1252 text is converted");
    CHECK(web_find(d, "line 2", 0, &y) == 1 && y > 10, "plain text keeps its lines");
    web_free(d);

    d = page("<meta http-equiv=refresh content='0; url=/there'>", 300);
    CHECK(web_refresh_url(d) && !strcmp(web_refresh_url(d), "http://example.test/there"), "refresh");
    web_free(d);

    d = page("<link rel=stylesheet href=a.css><p id=p>text</p><div id=after>x</div>", 500);
    CHECK(web_css_count(d) == 1 && !strcmp(web_css_url(d, 0), "http://example.test/dir/a.css"), "linked sheet is named");
    int before = web_anchor(d, "after");
    web_add_css(d, 0, "#p{margin-bottom:100px}", 23);
    web_layout(d, 500);
    CHECK(web_anchor(d, "after") >= before + 60, "linked sheet takes effect");
    web_free(d);

    /* hostile input must not crash or hang */
    static char big[200000];
    size_t n = 0;
    for (int i = 0; i < 3000 && n + 32 < sizeof(big); i++) n += (size_t)sprintf(big + n, "<div><span><table><tr><td>");
    d = web_parse(big, n, "http://x.test/", "text/html");
    web_layout(d, 300);
    CHECK(web_height(d) > 0, "very deep nesting");
    web_free(d);
    srand(1);
    for (int round = 0; round < 3000; round++) {
        static const char *bits[] = { "<", ">", "/", "div", "table", "tr", "td", "p", "a href=", "\"", "'", "=", " ", "x", "&", ";",
                                      "{", "}", "style", "<style>", "@media", "(", ")", ":", ".", "#", "input", "select", "option",
                                      "form", "li", "ul", "img src=", "colspan=99", "-->", "<!--", "\xff", "\xc3" };
        char buf[600];
        size_t l = 0;
        int count = rand() % 80;
        for (int i = 0; i < count && l + 12 < sizeof(buf); i++) l += (size_t)sprintf(buf + l, "%s", bits[rand() % (sizeof(bits) / sizeof(bits[0]))]);
        d = web_parse(buf, l, "http://x.test/", "text/html");
        web_layout(d, 100 + rand() % 500);
        web_find(d, "x", 0, &y);
        web_hit(d, rand() % 300, rand() % 100);
        web_free(d);
    }
    CHECK(1, "random input");
}

int main(int argc, char **argv)
{
    fonts_init();
    if (argc < 3) {
        checks_run();
        printf("%d of %d page engine checks passed\n", checks - fails, checks);
        return fails != 0;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    static char data[4 << 20];
    size_t len = fread(data, 1, sizeof(data), f);
    fclose(f);
    int width = argc > 3 ? atoi(argv[3]) : 900;
    web_doc_t *d = web_parse(data, len, "http://example.test/", "text/html");
    web_layout(d, width);
    for (int i = 0; i < web_css_count(d); i++) {
        const char *name = strrchr(web_css_url(d, i), '/');
        char path[1024];
        snprintf(path, sizeof(path), "%.*s%s", (int)(strrchr(argv[1], '/') ? strrchr(argv[1], '/') - argv[1] + 1 : 0), argv[1], name ? name + 1 : "");
        FILE *c = fopen(path, "rb");
        if (!c) continue;
        static char css[2 << 20];
        size_t cl = fread(css, 1, sizeof(css), c);
        fclose(c);
        web_add_css(d, i, css, cl);
    }
    web_layout(d, width);
    int height = web_height(d) < 4000 ? (web_height(d) < 600 ? 600 : web_height(d)) : 4000;
    surface_t *s = surface_new(width, height);
    web_paint(d, s, R(0, 0, width, height), 0, NULL);
    FILE *o = fopen(argv[2], "wb");
    fprintf(o, "P6 %d %d 255\n", width, height);
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) {
            uint32_t p = s->px[y * s->stride + x];
            unsigned char rgb[3] = { (unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p };
            fwrite(rgb, 1, 3, o);
        }
    fclose(o);
    printf("%s: %d x %d, title \"%s\"\n", argv[1], width, web_height(d), web_title(d));
    return 0;
}
