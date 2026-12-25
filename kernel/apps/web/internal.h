/* What the parts of the page engine share: the document tree and the computed styles. */
#pragma once
#include <kernel.h>
#include <mm.h>
#include "web.h"

#define MAX_NODES   60000
#define MAX_DEPTH   96              /* deeper elements become siblings: layout is recursive */
#define MAX_CSS     16
#define MAX_IMAGES  128

/* memory that is given back all at once */
struct arena { struct ablock *head; };
void *arena_alloc(struct arena *a, size_t n);                  /* zeroed; NULL when memory is out */
char *arena_str(struct arena *a, const char *s, size_t n);     /* a NUL terminated copy */
void arena_free(struct arena *a);

enum tag {
    T_UNKNOWN, T_HTML, T_HEAD, T_BODY, T_TITLE, T_META, T_LINK, T_STYLE, T_SCRIPT, T_NOSCRIPT, T_BASE,
    T_DIV, T_P, T_SPAN, T_A, T_BR, T_HR, T_IMG, T_INPUT, T_BUTTON, T_TEXTAREA, T_SELECT, T_OPTION, T_OPTGROUP,
    T_LABEL, T_FORM, T_FIELDSET, T_LEGEND, T_UL, T_OL, T_MENU, T_LI, T_DL, T_DT, T_DD,
    T_H1, T_H2, T_H3, T_H4, T_H5, T_H6, T_PRE, T_CODE, T_KBD, T_SAMP, T_TT, T_BLOCKQUOTE,
    T_B, T_STRONG, T_I, T_EM, T_CITE, T_VAR, T_DFN, T_U, T_INS, T_S, T_STRIKE, T_DEL, T_SMALL, T_BIG, T_SUB, T_SUP,
    T_MARK, T_CENTER, T_FONT, T_NOBR, T_WBR, T_ABBR,
    T_TABLE, T_CAPTION, T_THEAD, T_TBODY, T_TFOOT, T_TR, T_TD, T_TH, T_COL, T_COLGROUP,
    T_HEADER, T_FOOTER, T_NAV, T_MAIN, T_SECTION, T_ARTICLE, T_ASIDE, T_FIGURE, T_FIGCAPTION, T_ADDRESS,
    T_DETAILS, T_SUMMARY, T_DIALOG, T_IFRAME, T_SVG, T_CANVAS, T_VIDEO, T_AUDIO, T_TEMPLATE, T_OBJECT, T_MAP, T_AREA,
    T_COUNT
};

enum display {
    D_INLINE, D_BLOCK, D_NONE, D_INLINE_BLOCK, D_LIST_ITEM, D_FLEX, D_TABLE, D_ROW_GROUP, D_ROW, D_CELL, D_CAPTION
};
enum { WS_NORMAL_, WS_NOWRAP, WS_PRE, WS_PRE_WRAP };
enum { AL_LEFT, AL_CENTER, AL_RIGHT };
enum { LIST_DISC, LIST_NUMBER, LIST_NONE };
enum { JUSTIFY_START, JUSTIFY_CENTER, JUSTIFY_END, JUSTIFY_BETWEEN };
#define LEN_AUTO (-32000)

struct style {
    uint8_t display, white, align, valign;          /* valign for cells: 0 top, 1 middle, 2 bottom */
    uint8_t bold, italic, underline, strike, mono, hidden, upper, list_type;
    uint8_t auto_l, auto_r, justify, flex_wrap, border_box;
    uint16_t size;                                  /* font size in px */
    color_t color, bg;                              /* bg 0 = see-through */
    int16_t m[4], p[4];                             /* top right bottom left */
    uint8_t bw[4];
    color_t bc;
    int16_t width, max_width, height;               /* px, LEN_AUTO if not set */
    int16_t width_pct, max_width_pct;               /* percent, 0 if not set */
    int16_t gap;
};

struct attr { const char *name, *value; };

struct node {
    uint8_t is_text, tag;
    uint16_t nattrs, depth;
    const char *name;                               /* element name, lower case */
    struct node *parent, *first, *last, *next;
    struct attr *attrs;
    const char *id, *cls;
    const char *text;
    uint32_t len;
    struct style *style;
    /* layout */
    int y;
    int minw, maxw;
    uint32_t measured;                              /* layout generation the two widths belong to */
    uint8_t has_block;                              /* 0 unknown, 1 no, 2 yes */
    int image;                                      /* index of the picture, -1 */
    /* form controls */
    char *value;                                    /* what was typed (kmalloc'd) */
    uint8_t checked, form_init;
    int16_t selected;
};

/* a style sheet rule */
struct simple {
    uint8_t tag;                                    /* T_UNKNOWN with name==NULL: any */
    const char *name, *id;
    const char *cls[4];
    const char *attr, *attr_value;
    uint8_t ncls, flags;
};
#define SF_LINK  1
#define SF_ROOT  2
#define SF_FIRST 4
#define SF_LAST  8

struct decl { const char *name, *value; uint8_t important; struct decl *next; };

struct rule {
    struct simple *parts;                           /* left to right */
    uint8_t *child;                                 /* child[i]: parts[i] must be the parent of parts[i+1] */
    int nparts;
    uint32_t spec, order;
    struct decl *decls;
    struct rule *next;                              /* in its bucket */
};

#define B_ID     64
#define B_CLASS  256
struct var { const char *name, *value; struct var *next; };

struct sheet {
    struct rule *by_id[B_ID], *by_class[B_CLASS], *by_tag[T_COUNT], *any;
    int nrules;
    struct var *vars[64];                           /* custom properties (--name), page wide */
};

struct op;

struct image { char *url; surface_t *surf; uint8_t failed; };

struct web_doc {
    struct arena mem;                               /* tree and style sheets */
    struct arena lmem;                              /* styles and layout, redone as a whole */
    struct node *root, *body;
    int nnodes;
    char url[1024], base[1024], title[160];
    char refresh[1024];
    struct sheet sheet;
    struct { char *url; uint8_t loaded; } css[MAX_CSS];
    int ncss, nsheets;                              /* sheets seen, in document order */
    uint8_t css_slot[MAX_CSS];                      /* which sheet number a linked file is */
    struct image images[MAX_IMAGES];
    int nimages;
    /* layout */
    struct op *ops;
    int nops, capops;
    int width, height;
    color_t background;
    uint32_t gen;
    bool dirty, restyle;
    /* forms and find */
    struct node *focus, *submit;
    char needle[96];
    int found_op;
};

int tag_of(const char *name);
const char *node_attr(const struct node *n, const char *name);
void html_parse(struct web_doc *d, const char *s, size_t n);

void css_parse(struct web_doc *d, const char *css, size_t n, int slot);
void css_style_tree(struct web_doc *d);             /* computes node->style for every element */
bool css_color(const char *s, color_t *out);
