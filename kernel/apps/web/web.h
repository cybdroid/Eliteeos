/*
 * The page engine of Zenith Web: HTML to a document tree, style sheets,
 * layout, painting and forms. It knows nothing about windows or the network,
 * so it also builds on the development machine (tests/host/web_test.c).
 */
#pragma once
#include <gfx.h>

typedef struct web_doc web_doc_t;

web_doc_t *web_parse(const char *data, size_t len, const char *url, const char *content_type);
void web_free(web_doc_t *d);
const char *web_title(web_doc_t *d);
const char *web_refresh_url(web_doc_t *d);            /* <meta http-equiv=refresh> without delay, or NULL */

/* style sheets the page links to: the caller fetches them and hands each one in under its number */
int web_css_count(web_doc_t *d);
const char *web_css_url(web_doc_t *d, int i);
void web_add_css(web_doc_t *d, int i, const char *css, size_t len);

int web_image_count(web_doc_t *d);
const char *web_image_url(web_doc_t *d, int i);
void web_set_image(web_doc_t *d, int i, surface_t *img);        /* takes ownership; NULL = it could not be had */

void web_layout(web_doc_t *d, int width);             /* does nothing while nothing changed */
int  web_height(web_doc_t *d);
void web_paint(web_doc_t *d, surface_t *s, rect_t view, int scroll, const char *hover_url);

struct web_hit { const char *url; void *control; };
struct web_hit web_hit(web_doc_t *d, int x, int y);   /* page coordinates */
int web_anchor(web_doc_t *d, const char *name);       /* where the element called so is, -1 if nowhere */

/* forms */
enum { WEB_ACT_NONE, WEB_ACT_CHANGED, WEB_ACT_SUBMIT };
int  web_click(web_doc_t *d, void *control);          /* focuses or toggles; SUBMIT when it sends the form */
bool web_has_focus(web_doc_t *d);
void web_blur(web_doc_t *d);
int  web_input(web_doc_t *d, uint32_t ch);            /* a typed character; 8 = backspace, 13 = enter */
struct web_submit { char url[1024]; char body[4096]; bool post; };
bool web_form(web_doc_t *d, struct web_submit *out);  /* what the last SUBMIT sends */

/* find on page: how often the text occurs; *y is where occurrence number n (from 0) is */
int web_find(web_doc_t *d, const char *needle, int n, int *y);

/* "href" as seen from a page at "base" */
void web_resolve_url(const char *base, const char *href, char *out, size_t n);
