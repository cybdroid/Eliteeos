/*
 * Layout and painting. The styled tree is turned into a list of things to
 * draw: block boxes are stacked (with collapsing margins), what is inline is
 * broken into lines, tables size their columns by their contents, flex rows
 * sit side by side. Widths that depend on contents are found by laying the
 * box out twice, very narrow and very wide, and looking how much it used.
 */
#include <gfx.h>
#include "internal.h"

enum { OP_RECT, OP_BORDER, OP_TEXT, OP_BULLET, OP_IMAGE, OP_CONTROL };
#define OPF_UNDERLINE 1
#define OPF_STRIKE    2

struct op {
    uint8_t kind, flags;
    uint8_t bw[4];
    uint16_t len;
    int x, y, w, h;
    color_t color;
    font_t *font;
    const char *text;
    const char *url;                /* where a click leads */
    struct node *node;              /* picture or form control */
};

#define MAX_OPS   120000
#define WIDE      20000

struct lay { struct web_doc *d; bool measuring; int depth; };

/* ---------------------------------------------------------------- the list */

static int add_op(struct lay *l, int kind, int x, int y, int w, int h)
{
    struct web_doc *d = l->d;
    if (d->nops >= d->capops) {
        if (d->capops >= MAX_OPS) return -1;
        int cap = d->capops ? d->capops * 2 : 1024;
        struct op *n = krealloc(d->ops, sizeof(*n) * (size_t)cap);
        if (!n) return -1;
        d->ops = n;
        d->capops = cap;
    }
    struct op *o = &d->ops[d->nops];
    memset(o, 0, sizeof(*o));
    o->kind = (uint8_t)kind;
    o->x = x; o->y = y; o->w = w; o->h = h;
    return d->nops++;
}

static void translate(struct web_doc *d, int from, int to, int dx, int dy)
{
    for (int i = from; i < to && i < d->nops; i++) { d->ops[i].x += dx; d->ops[i].y += dy; }
}

static font_t *pick_font(const struct style *st)
{
    int s = st->size;
    if (st->mono) return st->bold ? font_mono_bold : font_mono;
    if (st->bold) return s <= 13 ? font_ui_md : s <= 17 ? font_ui_bold : s <= 26 ? font_bold_lg : font_light;
    return s <= 13 ? font_ui : s <= 16 ? font_ui_lg : s <= 23 ? font_title : font_light;
}

static bool is_control(const struct node *n)
{
    return n->tag == T_INPUT || n->tag == T_BUTTON || n->tag == T_SELECT || n->tag == T_TEXTAREA;
}

static const char *link_of(struct lay *l, const struct node *n)
{
    for (; n; n = n->parent) {
        if (n->tag != T_A || n->is_text) continue;
        const char *h = node_attr(n, "href");
        if (!h || !strncasecmp(h, "javascript:", 11)) return NULL;
        char full[1024];
        web_resolve_url(l->d->base, h, full, sizeof(full));
        return arena_str(&l->d->lmem, full, strlen(full));
    }
    return NULL;
}

static bool blockish(struct node *n);

static bool has_block(struct node *n)
{
    if (!n->has_block) {
        n->has_block = 1;
        for (struct node *c = n->first; c; c = c->next)
            if (!c->is_text && c->style && c->style->display != D_NONE && blockish(c)) { n->has_block = 2; break; }
    }
    return n->has_block == 2;
}

static bool blockish(struct node *n)
{
    switch (n->style->display) {
    case D_BLOCK: case D_LIST_ITEM: case D_FLEX: case D_TABLE: case D_ROW_GROUP: case D_ROW: case D_CELL: case D_CAPTION:
        return true;
    case D_INLINE:
        return !is_control(n) && n->tag != T_IMG && has_block(n);      /* an <a> around blocks, say */
    default:
        return false;
    }
}

static bool only_space(const struct node *t)
{
    for (uint32_t i = 0; i < t->len; i++) if (!isspace((unsigned char)t->text[i])) return false;
    return true;
}

/* ---------------------------------------------------------------- lines */

enum { IT_WORD, IT_SPACE, IT_GAP, IT_BOX };

struct item {
    uint8_t kind, flags;
    int w, asc, desc;
    font_t *font;
    color_t color, bg;
    const char *s;
    int len;
    const char *url;
    int op0, op1;
};

struct line {
    struct item *it;
    int n, cap;
    int x, y, avail, w, max_w;
    int align;
    bool nowrap;
};

static void layout_box(struct lay *l, struct node *n, int x, int y, int w, int *h, int *used, int *decor);
static void inline_node(struct lay *l, struct line *ln, struct node *n, const struct style *ps, const char *url, color_t bg);

/* puts the first `count` items on the screen as one line */
static void emit_line(struct lay *l, struct line *ln, int count)
{
    int end = count;
    while (end && ln->it[end - 1].kind == IT_SPACE) end--;
    int w = 0, asc = 0, desc = 0;
    for (int i = 0; i < end; i++) {
        w += ln->it[i].w;
        asc = MAX(asc, ln->it[i].asc);
        desc = MAX(desc, ln->it[i].desc);
    }
    if (!end) return;
    int shift = 0;
    if (!l->measuring && ln->avail > w) shift = ln->align == AL_CENTER ? (ln->avail - w) / 2 : ln->align == AL_RIGHT ? ln->avail - w : 0;
    int x = ln->x + shift;
    for (int i = 0; i < end;) {
        struct item *a = &ln->it[i];
        if (a->kind == IT_BOX) {
            translate(l->d, a->op0, a->op1, x, ln->y + asc - a->asc);
            x += a->w;
            i++;
            continue;
        }
        if (a->kind == IT_GAP) { x += a->w; i++; continue; }
        /* neighbours that look the same become one piece of text */
        int j = i, run_w = 0, bytes = 0;
        while (j < end && (ln->it[j].kind == IT_WORD || ln->it[j].kind == IT_SPACE) && ln->it[j].font == a->font &&
               ln->it[j].color == a->color && ln->it[j].bg == a->bg && ln->it[j].url == a->url && (ln->it[j].flags & 0x7F) == (a->flags & 0x7F) &&
               bytes + ln->it[j].len < 4000) {
            run_w += ln->it[j].w;
            bytes += ln->it[j].len;
            j++;
        }
        if (j == i) { j = i + 1; run_w = a->w; bytes = a->len; }
        if (a->bg && !l->measuring) {
            int r = add_op(l, OP_RECT, x, ln->y + asc - a->asc, run_w, a->asc + a->desc);
            if (r >= 0) l->d->ops[r].color = a->bg;
        }
        char *s = arena_alloc(&l->d->lmem, (size_t)bytes + 1);
        int o = add_op(l, OP_TEXT, x, ln->y + asc - a->asc, run_w, a->asc + a->desc);
        if (s && o >= 0) {
            int k = 0;
            for (int q = i; q < j; q++) { memcpy(s + k, ln->it[q].s, (size_t)ln->it[q].len); k += ln->it[q].len; }
            struct op *op = &l->d->ops[o];
            op->text = s;
            op->len = (uint16_t)k;
            op->font = a->font;
            op->color = a->color;
            op->url = a->url;
            op->flags = a->flags & 0x7F;
        }
        x += run_w;
        i = j;
    }
    ln->y += asc + desc + 3;
    ln->max_w = MAX(ln->max_w, w);
}

static void line_break(struct lay *l, struct line *ln, int empty_height)
{
    bool nothing = true;
    for (int i = 0; i < ln->n; i++) if (ln->it[i].kind != IT_SPACE) nothing = false;
    if (nothing) ln->y += empty_height;
    else emit_line(l, ln, ln->n);
    ln->n = 0;
    ln->w = 0;
}

static void push_item(struct line *ln, const struct item *it)
{
    if (ln->n >= ln->cap) {
        int cap = ln->cap ? ln->cap * 2 : 64;
        struct item *n = krealloc(ln->it, sizeof(*n) * (size_t)cap);
        if (!n) return;
        ln->it = n;
        ln->cap = cap;
    }
    ln->it[ln->n++] = *it;
    ln->w += it->w;
}

static void add_item(struct lay *l, struct line *ln, const struct item *it)
{
    if (it->kind == IT_SPACE && !(it->flags & 0x80)) {                  /* collapsible */
        if (!ln->n || ln->it[ln->n - 1].kind == IT_SPACE) return;
    }
    if (!ln->nowrap && it->kind != IT_SPACE && ln->n && ln->w + it->w > ln->avail) {
        /* break at the last place that allows it: a space, or before or after a box */
        int at = -1;
        for (int i = ln->n; i > 0 && at < 0; i--) {
            const struct item *a = i < ln->n ? &ln->it[i] : it, *b = &ln->it[i - 1];
            if (b->kind == IT_SPACE || a->kind == IT_BOX || b->kind == IT_BOX) at = i;
        }
        if (at > 0) {
            emit_line(l, ln, at);
            while (at < ln->n && ln->it[at].kind == IT_SPACE) at++;
            memmove(ln->it, ln->it + at, sizeof(*ln->it) * (size_t)(ln->n - at));
            ln->n -= at;
            ln->w = 0;
            for (int i = 0; i < ln->n; i++) ln->w += ln->it[i].w;
        }
    }
    push_item(ln, it);
}

/* a word longer than the whole line is cut into pieces */
static void add_word(struct lay *l, struct line *ln, struct item *it)
{
    if (l->measuring || ln->nowrap || it->w <= ln->avail || it->len < 2) { add_item(l, ln, it); return; }
    const char *s = it->s, *end = s + it->len;
    while (s < end) {
        const char *p = s;
        int w = 0;
        while (p < end) {
            const char *q = p;
            uint32_t cp = utf8_next(&q);
            int cw = font_char_width(it->font, cp);
            if (w + cw > ln->avail && p > s) break;
            w += cw;
            p = q;
        }
        struct item piece = *it;
        piece.s = s;
        piece.len = (int)(p - s);
        piece.w = w;
        if (ln->n) line_break(l, ln, 0);
        add_item(l, ln, &piece);
        s = p;
    }
}

static void text_items(struct lay *l, struct line *ln, const struct node *t, const struct style *st, const char *url, color_t bg)
{
    struct item base;
    memset(&base, 0, sizeof(base));
    base.font = pick_font(st);
    base.asc = font_ascent(base.font);
    base.desc = font_height(base.font) - base.asc;
    base.color = st->hidden ? 0 : st->color;
    base.bg = st->hidden ? 0 : bg;
    base.url = st->hidden ? NULL : url;
    base.flags = (uint8_t)((st->underline ? OPF_UNDERLINE : 0) | (st->strike ? OPF_STRIKE : 0));
    const char *s = t->text, *end = s + t->len;
    if (st->upper) {
        char *u = arena_str(&l->d->lmem, s, t->len);
        if (u) { for (char *p = u; *p; p++) *p = (char)toupper((unsigned char)*p); s = u; end = u + t->len; }
    }
    ln->nowrap = st->white == WS_NOWRAP || st->white == WS_PRE;
    bool pre = st->white == WS_PRE || st->white == WS_PRE_WRAP;
    int space_w = font_char_width(base.font, ' ');
    while (s < end) {
        if (pre && *s == '\n') { line_break(l, ln, base.asc + base.desc + 3); s++; continue; }
        if (pre && *s == '\r') { s++; continue; }
        if (isspace((unsigned char)*s)) {
            struct item sp = base;
            sp.kind = IT_SPACE;
            int count = 0;
            if (pre) {
                while (s < end && (*s == ' ' || *s == '\t')) { count += *s == '\t' ? 4 : 1; s++; }
                if (!count) { s++; continue; }
                char *fill = arena_alloc(&l->d->lmem, (size_t)count + 1);
                if (!fill) return;
                memset(fill, ' ', (size_t)count);
                sp.s = fill;
                sp.len = count;
                sp.flags |= 0x80;                       /* stays even at the start of a line */
            } else {
                while (s < end && isspace((unsigned char)*s)) s++;
                sp.s = " ";
                sp.len = 1;
                count = 1;
            }
            sp.w = space_w * count;
            add_item(l, ln, &sp);
            continue;
        }
        const char *e = s;
        while (e < end && !isspace((unsigned char)*e) && e - s < 1000) e++;
        struct item w = base;
        w.kind = IT_WORD;
        w.s = s;
        w.len = (int)(e - s);
        w.w = font_text_width_n(w.font, s, w.len);
        add_word(l, ln, &w);
        s = e;
    }
}

/* ---------------------------------------------------------------- sizes */

static int extra_w(const struct style *st) { return st->p[1] + st->p[3] + st->bw[1] + st->bw[3]; }

static void measure(struct lay *l, struct node *n, int *minw, int *maxw)
{
    if (n->measured != l->d->gen) {
        bool was = l->measuring;
        int nops = l->d->nops, h, used, decor;
        l->measuring = true;
        layout_box(l, n, 0, 0, 1, &h, &used, &decor);
        n->minw = used;
        l->d->nops = nops;
        layout_box(l, n, 0, 0, WIDE, &h, &used, &decor);
        n->maxw = MAX(used, n->minw);
        l->d->nops = nops;
        l->measuring = was;
        n->measured = l->d->gen;
    }
    *minw = n->minw;
    *maxw = n->maxw;
}

/* the width of a box's border box in a space `avail` wide; shrink: only as wide as its contents */
static int box_width(struct lay *l, struct node *n, int avail, bool shrink)
{
    const struct style *st = n->style;
    int extra = extra_w(st), w;
    if (st->width != LEN_AUTO) w = st->width + (st->border_box || st->display == D_TABLE ? 0 : extra);
    else if (st->width_pct && !l->measuring) w = avail * st->width_pct / 100;
    else if (shrink) {
        int mn, mx;
        measure(l, n, &mn, &mx);
        w = mx <= avail ? mx : MAX(mn, avail);
    } else w = avail;
    if (st->max_width != LEN_AUTO) w = MIN(w, st->max_width + (st->border_box ? 0 : extra));
    if (st->max_width_pct && !l->measuring) w = MIN(w, avail * st->max_width_pct / 100);
    if (!l->measuring && w > avail) w = avail;
    return MAX(w, extra);
}

/* ---------------------------------------------------------------- things inside a line */

/* a box standing in a line; `base` is how far below its top the line's baseline runs through it */
static void add_box(struct lay *l, struct line *ln, int op0, int w, int h, int base)
{
    struct item it;
    memset(&it, 0, sizeof(it));
    it.kind = IT_BOX;
    it.w = w;
    it.asc = base;
    it.desc = h - base;
    it.op0 = op0;
    it.op1 = l->d->nops;
    add_item(l, ln, &it);
}

static void image_item(struct lay *l, struct line *ln, struct node *n, const struct style *ps, const char *url)
{
    const struct style *st = n->style;
    surface_t *img = n->image >= 0 ? l->d->images[n->image].surf : NULL;
    bool failed = n->image < 0 || l->d->images[n->image].failed;
    int w = st->width != LEN_AUTO ? st->width : st->width_pct && !l->measuring ? ln->avail * st->width_pct / 100 : 0;
    int h = st->height != LEN_AUTO ? st->height : 0;
    if (img) {
        if (!w && !h) { w = img->w; h = img->h; }
        else if (w && !h) h = img->h * w / MAX(img->w, 1);
        else if (h && !w) w = img->w * h / MAX(img->h, 1);
    }
    int max = ln->avail;
    if (st->max_width != LEN_AUTO) max = MIN(max, st->max_width);
    if (st->max_width_pct && !l->measuring) max = MIN(max, ln->avail * st->max_width_pct / 100);
    if (l->measuring && st->max_width_pct) max = MIN(max, WIDE);
    if (!l->measuring && w > max && w > 0) { h = h * max / w; w = max; }
    if (w <= 0 || h <= 0 || (failed && (w < 24 || h < 24))) {
        const char *alt = node_attr(n, "alt");
        if (failed && alt && *alt) {
            struct style s = *ps;
            s.italic = 1;
            s.size = 13;
            struct node t = { .is_text = 1, .text = alt, .len = (uint32_t)strlen(alt) };
            text_items(l, ln, &t, &s, url, 0);
        }
        return;
    }
    h = MIN(h, 4000);
    int op0 = l->d->nops;
    int o = add_op(l, OP_IMAGE, 0, 0, w, h);
    if (o >= 0) { l->d->ops[o].node = n; l->d->ops[o].url = url; }
    add_box(l, ln, op0, w, h, h);                       /* pictures stand on the baseline */
}

/* the text inside an element, spaces collapsed (button labels, options) */
static void inner_text(const struct node *n, char *out, size_t cap, size_t *o, int depth)
{
    for (const struct node *c = n->first; c && depth < 24; c = c->next) {
        if (!c->is_text) { inner_text(c, out, cap, o, depth + 1); continue; }
        for (uint32_t i = 0; i < c->len && *o + 1 < cap; i++) {
            if (!isspace((unsigned char)c->text[i])) out[(*o)++] = c->text[i];
            else if (*o && out[*o - 1] != ' ') out[(*o)++] = ' ';
        }
    }
    out[*o < cap ? *o : cap - 1] = 0;
}

static const char *input_type(const struct node *n)
{
    const char *t = node_attr(n, "type");
    if (n->tag == T_BUTTON) return t ? t : "submit";
    if (n->tag == T_SELECT) return "select";
    if (n->tag == T_TEXTAREA) return "textarea";
    return t ? t : "text";
}

static bool is_button(const char *t)
{
    return !strcasecmp(t, "submit") || !strcasecmp(t, "button") || !strcasecmp(t, "reset") || !strcasecmp(t, "image");
}

static bool is_texty(const char *t)
{
    static const char *const other[] = { "submit", "button", "reset", "image", "checkbox", "radio", "hidden", "file", "range", "color", "select" };
    for (unsigned i = 0; i < ARRAY_SIZE(other); i++) if (!strcasecmp(t, other[i])) return false;
    return true;
}

static struct node *option_at(struct node *n, int index, int *count)
{
    struct node *found = NULL;
    for (struct node *c = n->first; c; c = c->next) {
        if (c->is_text) continue;
        if (c->tag == T_OPTGROUP) {
            for (struct node *g = c->first; g; g = g->next)
                if (!g->is_text && g->tag == T_OPTION) { if ((*count)++ == index) found = g; }
        } else if (c->tag == T_OPTION) {
            if ((*count)++ == index) found = c;
        }
    }
    return found;
}

#define VALUE_CAP 2048

static void form_init(struct node *n)
{
    if (n->form_init) return;
    n->form_init = 1;
    n->checked = node_attr(n, "checked") != NULL;
    if (n->tag == T_SELECT) {
        int count = 0;
        option_at(n, -1, &count);
        n->selected = 0;
        for (int i = 0; i < count; i++) {
            int c = 0;
            struct node *o = option_at(n, i, &c);
            if (o && node_attr(o, "selected")) n->selected = (int16_t)i;
        }
        return;
    }
    if (!is_texty(input_type(n))) return;
    n->value = kmalloc(VALUE_CAP);
    if (!n->value) return;
    n->value[0] = 0;
    const char *v = node_attr(n, "value");
    if (n->tag == T_TEXTAREA) v = n->first && n->first->is_text ? n->first->text : "";
    if (v) strlcpy(n->value, v, VALUE_CAP);
}

static void button_label(struct node *n, char *out, size_t cap)
{
    size_t o = 0;
    out[0] = 0;
    if (n->tag == T_BUTTON) inner_text(n, out, cap, &o, 0);
    if (!out[0]) {
        const char *v = node_attr(n, "value");
        if (!v) v = node_attr(n, "alt");
        if (!v) v = node_attr(n, "aria-label");
        if (!v) v = n->tag == T_BUTTON ? "" : !strcasecmp(input_type(n), "reset") ? "Reset" : "Submit";
        strlcpy(out, v, cap);
    }
}

static void control_item(struct lay *l, struct line *ln, struct node *n)
{
    const struct style *st = n->style;
    const char *t = input_type(n);
    if (!strcasecmp(t, "hidden")) return;
    form_init(n);
    font_t *f = font_ui;
    int fh = font_height(f), w, h = fh + 10;
    if (!strcasecmp(t, "checkbox") || !strcasecmp(t, "radio")) w = h = 16;
    else if (is_button(t)) {
        char label[96];
        button_label(n, label, sizeof(label));
        w = font_text_width(f, label) + 24;
    } else if (n->tag == T_SELECT) {
        int count = 0;
        option_at(n, -1, &count);
        w = 60;
        for (int i = 0; i < count && i < 300; i++) {
            char text[96];
            size_t o = 0;
            int c = 0;
            struct node *op = option_at(n, i, &c);
            text[0] = 0;
            if (op) inner_text(op, text, sizeof(text), &o, 0);
            w = MAX(w, font_text_width(f, text) + 34);
        }
    } else if (n->tag == T_TEXTAREA) {
        const char *cols = node_attr(n, "cols"), *rows = node_attr(n, "rows");
        w = cols && atoi(cols) > 0 ? MIN(atoi(cols), 200) * 7 + 16 : 260;
        h = (rows && atoi(rows) > 0 ? MIN(atoi(rows), 40) : 3) * (fh + 3) + 10;
    } else {
        const char *size = node_attr(n, "size");
        w = size && atoi(size) > 0 ? MIN(atoi(size), 100) * 7 + 16 : 190;
    }
    if (st->width != LEN_AUTO && st->width > 10) w = st->width;
    else if (st->width_pct && !l->measuring) w = ln->avail * st->width_pct / 100;
    if (!l->measuring) w = MIN(w, ln->avail);
    int op0 = l->d->nops;
    int o = add_op(l, OP_CONTROL, 0, 0, w, h);
    if (o >= 0) l->d->ops[o].node = n;
    /* the text inside lines up with the text around */
    int base = h == 16 ? 13 : n->tag == T_TEXTAREA ? 5 + font_ascent(f) : (h - fh) / 2 + font_ascent(f);
    add_box(l, ln, op0, w + 4, h, base);
}

static void inline_node(struct lay *l, struct line *ln, struct node *n, const struct style *ps, const char *url, color_t bg)
{
    if (n->is_text) { text_items(l, ln, n, ps, url, bg); return; }
    const struct style *st = n->style;
    if (!st || st->display == D_NONE || l->depth > MAX_DEPTH) return;
    if (!l->measuring) n->y = ln->y;
    if (n->tag == T_BR) {
        font_t *f = pick_font(st);
        line_break(l, ln, font_height(f) + 3);
        return;
    }
    if (n->tag == T_A && node_attr(n, "href")) url = link_of(l, n);
    if (n->tag == T_IMG) { image_item(l, ln, n, ps, url); return; }
    if (is_control(n)) { if (!st->hidden) control_item(l, ln, n); return; }
    if (st->display == D_INLINE_BLOCK || st->display == D_TABLE || st->display == D_FLEX || blockish(n)) {
        int ml = st->m[3], mr = st->m[1], mt = st->m[0], mb = st->m[2];
        int w = box_width(l, n, MAX(ln->avail - ml - mr, 1), true), h, used, decor, op0 = l->d->nops;
        layout_box(l, n, ml, mt, w, &h, &used, &decor);
        for (int i = op0; i < l->d->nops; i++) if (!l->d->ops[i].url) l->d->ops[i].url = url;
        int base = mt + h + mb;                         /* or the baseline of the first text inside */
        for (int i = op0; i < l->d->nops; i++)
            if (l->d->ops[i].kind == OP_TEXT) { base = l->d->ops[i].y + font_ascent(l->d->ops[i].font); break; }
        add_box(l, ln, op0, ml + w + mr, mt + h + mb, CLAMP(base, 0, mt + h + mb));
        return;
    }
    if (st->bg) bg = st->bg;
    struct item gap = { .kind = IT_GAP, .w = st->m[3] + st->p[3] };
    if (gap.w > 0) push_item(ln, &gap);
    l->depth++;
    for (struct node *c = n->first; c; c = c->next) inline_node(l, ln, c, st, url, bg);
    l->depth--;
    gap.w = st->m[1] + st->p[1];
    if (gap.w > 0) push_item(ln, &gap);
}

/* ---------------------------------------------------------------- blocks */

static void block_child(struct lay *l, struct node *n, int x, int avail, int y, int *h, int *used);

/* the children of a box, inside its content area x..x+w from y down */
static void flow(struct lay *l, struct node *n, int x, int y, int w, int *h, int *used)
{
    struct line ln = { .x = x, .avail = w, .align = n->style->align };
    int cy = y, pend = 0, u = 0;
    bool open = false;
    const char *url = link_of(l, n);
    for (struct node *c = n->first; c; c = c->next) {
        if (!c->is_text && (!c->style || c->style->display == D_NONE)) continue;
        if (!c->is_text && blockish(c)) {
            if (open) {
                line_break(l, &ln, 0);
                cy = ln.y;
                open = false;
            }
            cy += MAX(pend, c->style->m[0]);
            int bh, bu;
            block_child(l, c, x, w, cy, &bh, &bu);
            cy += bh;
            pend = c->style->m[2];
            u = MAX(u, bu);
            continue;
        }
        if (!open) {
            if (c->is_text && n->style->white != WS_PRE && n->style->white != WS_PRE_WRAP && only_space(c)) continue;
            cy += pend;
            pend = 0;
            ln.y = cy;
            ln.n = 0;
            ln.w = 0;
            open = true;
        }
        inline_node(l, &ln, c, n->style, url, 0);
    }
    if (open) {
        line_break(l, &ln, 0);
        cy = ln.y;
    }
    cy += pend;
    *h = cy - y;
    *used = MAX(u, ln.max_w);
    kfree(ln.it);
}

/* a flex container laid out as a row */
static void flex_row(struct lay *l, struct node *n, int x, int y, int w, int *h, int *used)
{
    const struct style *st = n->style;
    struct child { struct node *n; int basis, min, w, ml, mr; bool fixed; } *ch = NULL;
    int nch = 0, cap = 0;
    for (struct node *c = n->first; c; c = c->next) {
        if (c->is_text || !c->style || c->style->display == D_NONE) continue;
        if (nch >= cap) {
            cap = cap ? cap * 2 : 16;
            struct child *grown = krealloc(ch, sizeof(*ch) * (size_t)cap);
            if (!grown || cap > 1024) { if (grown) ch = grown; break; }
            ch = grown;
        }
        struct child *k = &ch[nch++];
        k->n = c;
        k->ml = c->style->m[3];
        k->mr = c->style->m[1];
        int mx;
        measure(l, c, &k->min, &mx);
        k->fixed = c->style->width != LEN_AUTO || (c->style->width_pct && !l->measuring);
        k->basis = k->fixed ? box_width(l, c, w, false) : mx;
    }
    int cy = y, u = 0, gap = st->gap;
    for (int first = 0; first < nch;) {
        int last = first, sum = 0, summin = 0;
        while (last < nch) {
            int add = ch[last].basis + ch[last].ml + ch[last].mr + (last > first ? gap : 0);
            if (st->flex_wrap && last > first && sum + add > w) break;
            sum += add;
            summin += (ch[last].fixed ? ch[last].basis : ch[last].min) + ch[last].ml + ch[last].mr + (last > first ? gap : 0);
            last++;
        }
        int count = last - first, free = w - sum;
        for (int i = first; i < last; i++) {
            ch[i].w = ch[i].basis;
            if (free < 0 && !ch[i].fixed && sum > summin) {
                int room = MAX(w - summin, 0);
                ch[i].w = ch[i].min + (int)((long)room * (ch[i].basis - ch[i].min) / MAX(sum - summin, 1));
            }
        }
        int cx = x, spread = 0, pushers = 0;
        if (free > 0 && !l->measuring) {
            for (int i = first; i < last; i++) pushers += ch[i].n->style->auto_l;
            if (!pushers) {
                if (st->justify == JUSTIFY_CENTER) cx += free / 2;
                else if (st->justify == JUSTIFY_END) cx += free;
                else if (st->justify == JUSTIFY_BETWEEN && count > 1) spread = free / (count - 1);
            }
        }
        int rowh = 0, rowu = 0;
        for (int i = first; i < last; i++) {
            struct node *c = ch[i].n;
            if (pushers && c->style->auto_l) cx += free / pushers;
            cx += ch[i].ml;
            int cw = MAX(ch[i].w, 1), bh = 0;
            if (c->tag == T_IMG || is_control(c)) {
                struct line ln = { .x = cx, .avail = cw, .y = cy + c->style->m[0] };
                inline_node(l, &ln, c, st, link_of(l, n), 0);
                line_break(l, &ln, 0);
                bh = ln.y - cy;
                kfree(ln.it);
            } else {
                int bu, decor;
                layout_box(l, c, cx, cy + c->style->m[0], cw, &bh, &bu, &decor);
                bh += c->style->m[0] + c->style->m[2];
            }
            rowh = MAX(rowh, bh);
            rowu += cw + ch[i].ml + ch[i].mr + (i > first ? gap : 0);
            cx += cw + ch[i].mr + gap + spread;
        }
        u = MAX(u, rowu);
        cy += rowh + (last < nch ? gap : 0);
        first = last;
    }
    kfree(ch);
    *h = cy - y;
    *used = u;
}

static bool flex_usable(const struct node *n)
{
    for (const struct node *c = n->first; c; c = c->next)
        if (c->is_text && !only_space(c)) return false;        /* loose text: ordinary flow keeps it readable */
    return true;
}

static void list_marker(struct lay *l, struct node *n, int x, int y)
{
    const struct style *st = n->style;
    if (st->list_type == LIST_NONE || l->measuring || st->hidden) return;
    font_t *f = pick_font(st);
    if (st->list_type == LIST_NUMBER) {
        int num = 1;
        if (n->parent) {
            const char *start = node_attr(n->parent, "start");
            if (start) num = atoi(start);
            for (struct node *s = n->parent->first; s && s != n; s = s->next)
                if (!s->is_text && s->tag == T_LI) num++;
        }
        char b[16];
        int len = snprintf(b, sizeof(b), "%d.", num);
        int tw = font_text_width(f, b);
        int o = add_op(l, OP_TEXT, x - tw - 6, y, tw, font_height(f));
        if (o >= 0) {
            l->d->ops[o].text = arena_str(&l->d->lmem, b, (size_t)len);
            l->d->ops[o].len = (uint16_t)len;
            l->d->ops[o].font = f;
            l->d->ops[o].color = st->color;
            if (!l->d->ops[o].text) l->d->ops[o].len = 0;
        }
    } else {
        int o = add_op(l, OP_BULLET, x - 14, y + font_height(f) / 2 - 3, 6, 6);
        if (o >= 0) l->d->ops[o].color = st->color;
    }
}

static void decorations(struct lay *l, const struct node *n, int x, int y, int w, int *decor)
{
    const struct style *st = n->style;
    *decor = 0;
    if (l->measuring || st->hidden) return;
    if (st->bg && n->tag != T_BODY && n->tag != T_HTML) {
        int o = add_op(l, OP_RECT, x, y, w, 0);
        if (o >= 0) { l->d->ops[o].color = st->bg; (*decor)++; }
    }
    if (st->bw[0] | st->bw[1] | st->bw[2] | st->bw[3]) {
        int o = add_op(l, OP_BORDER, x, y, w, 0);
        if (o >= 0) { l->d->ops[o].color = st->bc; memcpy(l->d->ops[o].bw, st->bw, 4); (*decor)++; }
    }
}

struct cell { struct node *n; int row, col, span, rows; int op0, op1, decor, h; };
#define MAX_COLS 40
#define MAX_CELLS 6000

static void table_rows(struct node *n, struct node **rows, int *nrows, int max, int depth)
{
    for (struct node *c = n->first; c && *nrows < max; c = c->next) {
        if (c->is_text || !c->style || c->style->display == D_NONE) continue;
        if (c->style->display == D_ROW) rows[(*nrows)++] = c;
        else if (c->style->display == D_ROW_GROUP && depth < 2) table_rows(c, rows, nrows, max, depth + 1);
    }
}

/* a table: x/w is the border box it may use (the caller has applied margins) */
static void table_box(struct lay *l, struct node *n, int x, int y, int w, int *h, int *used, int *decor)
{
    const struct style *st = n->style;
    const char *sp = node_attr(n, "cellspacing");
    int space = sp ? CLAMP(atoi(sp), 0, 20) : 2;
    decorations(l, n, x, y, w, decor);
    int deco_first = l->d->nops - *decor;
    int cy = y + st->bw[0] + st->p[0], cx = x + st->bw[3] + st->p[3];
    int inner = MAX(w - extra_w(st), 1);

    /* captions go above */
    for (struct node *c = n->first; c; c = c->next) {
        if (c->is_text || !c->style || c->style->display != D_CAPTION) continue;
        int bh, bu, d2;
        layout_box(l, c, cx, cy, inner, &bh, &bu, &d2);
        cy += bh;
    }

    struct node **rows = kmalloc(sizeof(*rows) * 2000);
    struct cell *cells = kmalloc(sizeof(*cells) * MAX_CELLS);
    if (!rows || !cells) { kfree(rows); kfree(cells); *h = 0; *used = 0; return; }
    int nrows = 0, ncells = 0, ncols = 0;
    table_rows(n, rows, &nrows, 2000, 0);
    int busy[MAX_COLS];
    memset(busy, 0, sizeof(busy));
    for (int r = 0; r < nrows; r++) {
        int col = 0;
        for (struct node *c = rows[r]->first; c && ncells < MAX_CELLS; c = c->next) {
            if (c->is_text || !c->style || c->style->display == D_NONE) continue;
            while (col < MAX_COLS && busy[col] > 0) col++;
            if (col >= MAX_COLS) break;
            const char *cs = node_attr(c, "colspan"), *rs = node_attr(c, "rowspan");
            struct cell *k = &cells[ncells++];
            k->n = c;
            k->row = r;
            k->col = col;
            k->span = CLAMP(cs ? atoi(cs) : 1, 1, MAX_COLS - col);
            k->rows = CLAMP(rs ? atoi(rs) : 1, 1, 1000);
            for (int i = 0; i < k->span; i++) busy[col + i] = k->rows;
            col += k->span;
            ncols = MAX(ncols, col);
        }
        for (int i = 0; i < MAX_COLS; i++) if (busy[i] > 0) busy[i]--;
    }
    int *mn = kzalloc(sizeof(int) * MAX_COLS * 4), *mx = mn + MAX_COLS, *cw = mn + 2 * MAX_COLS, *fixed = mn + 3 * MAX_COLS;
    if (!mn || !ncols) { kfree(mn); kfree(rows); kfree(cells); goto done; }
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < ncells; i++) {
            struct cell *k = &cells[i];
            if ((k->span == 1) != (pass == 0)) continue;
            int a, b;
            measure(l, k->n, &a, &b);
            const struct style *cst = k->n->style;
            if (cst->width != LEN_AUTO) b = MAX(a, cst->width);
            if (cst->width_pct && !l->measuring) b = MAX(a, inner * cst->width_pct / 100);
            if (k->span == 1 && (cst->width != LEN_AUTO || cst->width_pct)) fixed[k->col] = 1;
            if (k->span == 1) {
                mn[k->col] = MAX(mn[k->col], a);
                mx[k->col] = MAX(mx[k->col], b);
            } else {
                int have_min = (k->span - 1) * space, have_max = have_min;
                for (int c = 0; c < k->span; c++) { have_min += mn[k->col + c]; have_max += mx[k->col + c]; }
                for (int c = 0; c < k->span; c++) {
                    if (a > have_min) mn[k->col + c] += (a - have_min + k->span - 1) / k->span;
                    if (b > have_max) mx[k->col + c] += (b - have_max + k->span - 1) / k->span;
                    mx[k->col + c] = MAX(mx[k->col + c], mn[k->col + c]);
                }
            }
        }
    long summin = 0, summax = 0;
    for (int i = 0; i < ncols; i++) { summin += mn[i]; summax += mx[i]; }
    int room = MAX(inner - (ncols + 1) * space, 1);
    bool sized = (st->width != LEN_AUTO || st->width_pct) && !l->measuring;
    long stretch = 0;                                  /* columns without a width of their own take what is left */
    for (int i = 0; i < ncols; i++) if (!fixed[i]) stretch += MAX(mx[i], 1);
    for (int i = 0; i < ncols; i++) {
        long extra = !sized ? 0 : stretch ? (fixed[i] ? 0 : (room - summax) * MAX(mx[i], 1) / stretch)
                                          : (room - summax) * MAX(mx[i], 1) / MAX(summax, 1);
        if (summax <= room) cw[i] = mx[i] + (int)extra;
        else if (summin >= room) cw[i] = mn[i];
        else cw[i] = mn[i] + (int)((long)(room - summin) * (mx[i] - mn[i]) / MAX(summax - summin, 1));
    }
    cy += space;
    int c = 0, total = space;
    for (int i = 0; i < ncols; i++) total += cw[i] + space;
    for (int r = 0; r < nrows; r++) {
        int rowh = 0, first = c, row_op = -1;
        const struct style *rst = rows[r]->style;
        if (rst->bg && !l->measuring) {
            row_op = add_op(l, OP_RECT, cx, cy, total, 0);
            if (row_op >= 0) l->d->ops[row_op].color = rst->bg;
        }
        for (; c < ncells && cells[c].row == r; c++) {
            struct cell *k = &cells[c];
            int kx = cx + space, kw = (k->span - 1) * space;
            for (int i = 0; i < k->col; i++) kx += cw[i] + space;
            for (int i = 0; i < k->span; i++) kw += cw[k->col + i];
            int bu;
            k->op0 = l->d->nops;
            layout_box(l, k->n, kx, cy, MAX(kw, 1), &k->h, &bu, &k->decor);
            k->op1 = l->d->nops;
            if (k->n->style->height != LEN_AUTO) k->h = MAX(k->h, k->n->style->height);
            rowh = MAX(rowh, k->h);
        }
        if (rows[r]->style->height != LEN_AUTO) rowh = MAX(rowh, rows[r]->style->height);
        for (int i = first; i < c; i++) {
            struct cell *k = &cells[i];
            for (int q = k->op0; q < k->op0 + k->decor && q < l->d->nops; q++) l->d->ops[q].h = rowh;
            int dy = k->n->style->valign == 1 ? (rowh - k->h) / 2 : k->n->style->valign == 2 ? rowh - k->h : 0;
            if (dy > 0) translate(l->d, k->op0 + k->decor, k->op1, 0, dy);
        }
        if (row_op >= 0) l->d->ops[row_op].h = rowh;
        if (!l->measuring) rows[r]->y = cy;
        cy += rowh + space;
    }
    *used = total + extra_w(st);
    kfree(mn);
    kfree(rows);
    kfree(cells);
    goto finish;
done:
    *used = extra_w(st);
finish:
    cy += st->p[2] + st->bw[2];
    *h = cy - y;
    for (int q = deco_first; q < deco_first + *decor && q < l->d->nops; q++) l->d->ops[q].h = *h;
}

/* one box of any kind; x, y, w are its border box, *h its height, *used the width its contents took */
static void layout_box(struct lay *l, struct node *n, int x, int y, int w, int *h, int *used, int *decor)
{
    const struct style *st = n->style;
    *h = 0;
    *used = 0;
    *decor = 0;
    if (l->depth > MAX_DEPTH) return;
    if (!l->measuring) n->y = y;
    l->depth++;
    if (st->display == D_TABLE) {
        table_box(l, n, x, y, w, h, used, decor);
        l->depth--;
        return;
    }
    decorations(l, n, x, y, w, decor);
    int first = l->d->nops - *decor;
    int cx = x + st->bw[3] + st->p[3], cy = y + st->bw[0] + st->p[0];
    int cw = MAX(w - extra_w(st), 1);
    if (st->display == D_LIST_ITEM) list_marker(l, n, cx, cy);
    int fh, fu;
    if ((st->display == D_FLEX) && flex_usable(n)) flex_row(l, n, cx, cy, cw, &fh, &fu);
    else flow(l, n, cx, cy, cw, &fh, &fu);
    int total = st->bw[0] + st->p[0] + fh + st->p[2] + st->bw[2];
    if (st->height != LEN_AUTO && n->tag != T_BODY && n->tag != T_HTML && st->height < 2000) total = MAX(total, st->height);
    for (int i = first; i < first + *decor && i < l->d->nops; i++) l->d->ops[i].h = total;
    *h = total;
    if (st->width != LEN_AUTO) *used = st->width + (st->border_box ? 0 : extra_w(st));
    else *used = fu + extra_w(st);
    if (st->max_width != LEN_AUTO) *used = MIN(*used, st->max_width + (st->border_box ? 0 : extra_w(st)));
    l->depth--;
}

/* a block in normal flow: place it by its margins */
static void block_child(struct lay *l, struct node *n, int x, int avail, int y, int *h, int *used)
{
    const struct style *st = n->style;
    int ml = st->m[3], mr = st->m[1];
    if (n->tag == T_HR) {
        if (!l->measuring) {
            int o = add_op(l, OP_RECT, x + ml, y, MAX(avail - ml - mr, 1), MAX(st->bw[0], 1));
            if (o >= 0) l->d->ops[o].color = st->bc;
            n->y = y;
        }
        *h = MAX(st->bw[0], 1);
        *used = ml + mr;
        return;
    }
    if (n->tag == T_IMG || is_control(n)) {
        struct line ln = { .x = x, .avail = avail, .y = y, .align = n->parent ? n->parent->style->align : AL_LEFT };
        if (st->auto_l && st->auto_r) ln.align = AL_CENTER;
        inline_node(l, &ln, n, n->parent ? n->parent->style : st, n->parent ? link_of(l, n->parent) : NULL, 0);
        line_break(l, &ln, 0);
        *h = ln.y - y;
        *used = ln.max_w;
        kfree(ln.it);
        return;
    }
    int room = MAX(avail - ml - mr, 1);
    bool table = st->display == D_TABLE;
    int w = box_width(l, n, room, table);
    int bx = x + ml;
    if (!l->measuring) {
        bool centred = n->parent && n->parent->tag == T_CENTER;
        if ((st->auto_l && st->auto_r) || centred) bx = x + MAX((avail - w) / 2, 0);
        else if (st->auto_l) bx = x + MAX(avail - w - mr, 0);
        else if (table && n->parent && n->parent->style->align == AL_CENTER) bx = x + MAX((avail - w) / 2, 0);
    }
    int u, decor;
    layout_box(l, n, bx, y, w, h, &u, &decor);
    *used = ml + u + mr;
}

void web_layout(struct web_doc *d, int width)
{
    if (!d->root || (!d->dirty && width == d->width)) return;
    d->width = MAX(width, 100);
    arena_free(&d->lmem);
    d->nops = 0;
    d->gen++;
    css_style_tree(d);
    if (!d->root->style) return;
    d->background = 0xFFFFFFFFu;
    if (d->root->style->bg) d->background = d->root->style->bg;
    if (d->body && d->body->style && d->body->style->bg) d->background = d->body->style->bg;
    struct lay l = { .d = d };
    int h = 0, used = 0;
    block_child(&l, d->root, 0, d->width, 0, &h, &used);
    d->height = h + 16;
    d->dirty = d->restyle = false;
    d->found_op = -1;
}

int web_height(struct web_doc *d) { return d->height; }

/* ---------------------------------------------------------------- painting */

static void frame(surface_t *s, int x, int y, int w, int h, color_t c)
{
    gfx_fill(s, x, y, w, 1, c);
    gfx_fill(s, x, y + h - 1, w, 1, c);
    gfx_fill(s, x, y, 1, h, c);
    gfx_fill(s, x + w - 1, y, 1, h, c);
}

static void draw_control(struct web_doc *d, surface_t *s, struct node *n, int x, int y, int w, int h)
{
    const char *t = input_type(n);
    font_t *f = font_ui;
    surface_t sub = *s;
    sub.clip = rect_intersect(s->clip, R(x + 2, y, w - 4, h));
    bool focus = d->focus == n;
    if (!strcasecmp(t, "checkbox") || !strcasecmp(t, "radio")) {
        if (!strcasecmp(t, "radio")) {
            gfx_circle(s, (float)x + 8, (float)y + 8, 7.5f, 0xFF7A8194u);
            gfx_circle(s, (float)x + 8, (float)y + 8, 6.5f, 0xFFFFFFFFu);
            if (n->checked) gfx_circle(s, (float)x + 8, (float)y + 8, 4, 0xFF2F5BD8u);
        } else {
            gfx_fill(s, x + 1, y + 1, 14, 14, n->checked ? 0xFF2F5BD8u : 0xFFFFFFFFu);
            frame(s, x + 1, y + 1, 14, 14, 0xFF7A8194u);
            if (n->checked) {
                gfx_line_w(s, (float)x + 4, (float)y + 8, (float)x + 7, (float)y + 11, 2, 0xFFFFFFFFu);
                gfx_line_w(s, (float)x + 7, (float)y + 11, (float)x + 12, (float)y + 5, 2, 0xFFFFFFFFu);
            }
        }
        return;
    }
    int ty = y + (MIN(h, font_height(f) + 10) - font_height(f)) / 2;
    if (is_button(t)) {
        char label[96];
        button_label(n, label, sizeof(label));
        gfx_round_rect(s, x, y, w, h, 5, 0xFFE4E7EFu);
        gfx_round_outline(s, x, y, w, h, 5, 0xFFB4BACBu);
        gfx_text(&sub, f, x + MAX((w - font_text_width(f, label)) / 2, 4), ty, label, 0xFF1D2238u);
        return;
    }
    gfx_round_rect(s, x, y, w, h, 5, 0xFFFFFFFFu);
    gfx_round_outline(s, x, y, w, h, 5, focus ? 0xFF7C3AEDu : 0xFFB4BACBu);
    if (n->tag == T_SELECT) {
        int c = 0;
        struct node *o = option_at(n, n->selected, &c);
        char text[96];
        size_t len = 0;
        text[0] = 0;
        if (o) inner_text(o, text, sizeof(text), &len, 0);
        gfx_text(&sub, f, x + 8, ty, text, 0xFF1D2238u);
        gfx_triangle(s, (float)(x + w - 16), (float)(y + h / 2 - 2), (float)(x + w - 8), (float)(y + h / 2 - 2),
                     (float)(x + w - 12), (float)(y + h / 2 + 3), 0xFF5A6078u);
        return;
    }
    const char *v = n->value ? n->value : "";
    bool hide = !strcasecmp(t, "password");
    if (!*v && !focus) {
        const char *ph = node_attr(n, "placeholder");
        if (ph) gfx_text(&sub, f, x + 8, ty, ph, 0xFF8A90A5u);
        return;
    }
    if (n->tag == T_TEXTAREA) {
        int ly = y + 5, last = x + 8;
        for (const char *p = v; ; ) {
            const char *nl = strchr(p, '\n');
            int len = nl ? (int)(nl - p) : (int)strlen(p);
            last = gfx_text_n(&sub, f, x + 8, ly, p, len, 0xFF1D2238u);
            if (!nl) break;
            p = nl + 1;
            ly += font_height(f) + 3;
        }
        if (focus) gfx_fill(&sub, MAX(last, x + 8) + 1, ly, 1, font_height(f), 0xFF1D2238u);
        return;
    }
    char stars[128];
    if (hide) {
        int k = 0;
        for (const char *p = v; *p && k < (int)sizeof(stars) - 1; ) { utf8_next(&p); stars[k++] = '*'; }
        stars[k] = 0;
        v = stars;
    }
    int tw = font_text_width(f, v), tx = x + 8;
    if (tw > w - 18) tx -= tw - (w - 18);                  /* the end stays in view */
    gfx_text(&sub, f, tx, ty, v, 0xFF1D2238u);
    if (focus) gfx_fill(&sub, tx + tw + 1, ty, 1, font_height(f), 0xFF1D2238u);
}

/* where the needle occurs in text[from..len), ignoring ASCII case; -1 if not */
static int find_in(const char *text, int len, const char *needle, int from)
{
    int n = (int)strlen(needle);
    for (int i = from; n && i + n <= len; i++)
        if (!strncasecmp(text + i, needle, (size_t)n)) return i;
    return -1;
}

void web_paint(struct web_doc *d, surface_t *s, rect_t view, int scroll, const char *hover_url)
{
    surface_t sub = *s;
    sub.clip = rect_intersect(s->clip, view);
    gfx_fill(&sub, view.x, view.y, view.w, view.h, d->background);
    for (int i = 0; i < d->nops; i++) {
        const struct op *o = &d->ops[i];
        int x = view.x + o->x, y = view.y + o->y - scroll;
        if (y >= view.y + view.h || y + o->h <= view.y) continue;
        switch (o->kind) {
        case OP_RECT:
            gfx_fill(&sub, x, y, o->w, o->h, o->color);
            break;
        case OP_BORDER:
            if (o->bw[0]) gfx_fill(&sub, x, y, o->w, o->bw[0], o->color);
            if (o->bw[2]) gfx_fill(&sub, x, y + o->h - o->bw[2], o->w, o->bw[2], o->color);
            if (o->bw[3]) gfx_fill(&sub, x, y, o->bw[3], o->h, o->color);
            if (o->bw[1]) gfx_fill(&sub, x + o->w - o->bw[1], y, o->bw[1], o->h, o->color);
            break;
        case OP_TEXT: {
            if (!o->color) break;
            color_t c = o->color;
            if (o->url && hover_url && !strcmp(o->url, hover_url)) c = 0xFF7C3AEDu;
            if (d->needle[0]) {
                for (int at = 0; (at = find_in(o->text, o->len, d->needle, at)) >= 0; at += (int)strlen(d->needle)) {
                    int hx = x + font_text_width_n(o->font, o->text, at);
                    int hw = font_text_width_n(o->font, o->text + at, (int)strlen(d->needle));
                    gfx_fill(&sub, hx, y, hw, o->h, i == d->found_op ? 0xFFFF9F43u : 0xFFFFE97Fu);
                }
            }
            gfx_text_n(&sub, o->font, x, y, o->text, o->len, c);
            if (o->flags & OPF_UNDERLINE) gfx_fill(&sub, x, y + font_ascent(o->font) + 2, o->w, 1, c);
            if (o->flags & OPF_STRIKE) gfx_fill(&sub, x, y + font_ascent(o->font) * 2 / 3, o->w, 1, c);
            break;
        }
        case OP_BULLET:
            gfx_circle(&sub, (float)x + 3, (float)y + 3, 2.6f, o->color);
            break;
        case OP_IMAGE: {
            surface_t *img = o->node->image >= 0 ? d->images[o->node->image].surf : NULL;
            if (img) gfx_blit_scaled(&sub, R(x, y, o->w, o->h), img, R(0, 0, img->w, img->h));
            else {
                gfx_fill(&sub, x, y, o->w, o->h, 0xFFE6E8F0u);
                frame(&sub, x, y, o->w, o->h, 0xFFCDD1DEu);
            }
            if (o->url && hover_url && !strcmp(o->url, hover_url)) frame(&sub, x, y, o->w, o->h, 0xFF2F5BD8u);
            break;
        }
        case OP_CONTROL:
            draw_control(d, &sub, o->node, x, y, o->w, o->h);
            break;
        }
    }
}

struct web_hit web_hit(struct web_doc *d, int x, int y)
{
    struct web_hit hit = { 0 };
    for (int i = d->nops - 1; i >= 0; i--) {
        const struct op *o = &d->ops[i];
        if (x < o->x || y < o->y || x >= o->x + o->w || y >= o->y + o->h) continue;
        if (o->kind == OP_CONTROL) { hit.control = o->node; return hit; }
        if (o->url) { hit.url = o->url; return hit; }
    }
    return hit;
}

int web_anchor(struct web_doc *d, const char *name)
{
    for (struct node *n = d->root; n;) {
        if (!n->is_text) {
            const char *nm = n->tag == T_A ? node_attr(n, "name") : NULL;
            if ((n->id && !strcmp(n->id, name)) || (nm && !strcmp(nm, name))) return n->y;
        }
        if (n->first) { n = n->first; continue; }
        while (n && !n->next) n = n->parent;
        if (n) n = n->next;
    }
    return -1;
}

int web_find(struct web_doc *d, const char *needle, int n, int *y)
{
    strlcpy(d->needle, needle, sizeof(d->needle));
    d->found_op = -1;
    int count = 0;
    if (!d->needle[0]) return 0;
    for (int i = 0; i < d->nops; i++) {
        const struct op *o = &d->ops[i];
        if (o->kind != OP_TEXT || !o->color) continue;
        for (int at = 0; (at = find_in(o->text, o->len, d->needle, at)) >= 0; at += (int)strlen(d->needle)) {
            if (count == n) { d->found_op = i; if (y) *y = o->y; }
            count++;
        }
    }
    return count;
}

/* ---------------------------------------------------------------- forms */

static struct node *form_of(struct node *n)
{
    while (n && n->tag != T_FORM) n = n->parent;
    return n;
}

static struct node *next_in(struct node *n, const struct node *stop)
{
    if (n->first) return n->first;
    while (n && n != stop && !n->next) n = n->parent;
    return n && n != stop ? n->next : NULL;
}

int web_click(struct web_doc *d, void *control)
{
    struct node *n = control;
    if (!n || node_attr(n, "disabled")) return WEB_ACT_NONE;
    form_init(n);
    const char *t = input_type(n);
    if (!strcasecmp(t, "checkbox")) { n->checked = !n->checked; return WEB_ACT_CHANGED; }
    if (!strcasecmp(t, "radio")) {
        const char *name = node_attr(n, "name");
        struct node *scope = form_of(n) ? form_of(n) : d->root;
        for (struct node *x = scope; x; x = next_in(x, scope)) {
            if (x->is_text || x->tag != T_INPUT || strcasecmp(input_type(x), "radio")) continue;
            const char *other = node_attr(x, "name");
            if (name && other && !strcmp(name, other)) { form_init(x); x->checked = 0; }
        }
        n->checked = 1;
        return WEB_ACT_CHANGED;
    }
    if (n->tag == T_SELECT) {
        int count = 0;
        option_at(n, -1, &count);
        if (count) n->selected = (int16_t)((n->selected + 1) % count);
        return WEB_ACT_CHANGED;
    }
    if (!strcasecmp(t, "submit") || !strcasecmp(t, "image")) {
        d->submit = n;
        return form_of(n) ? WEB_ACT_SUBMIT : WEB_ACT_NONE;
    }
    if (is_texty(t)) { d->focus = n; return WEB_ACT_CHANGED; }
    return WEB_ACT_NONE;
}

bool web_has_focus(struct web_doc *d) { return d->focus != NULL; }
void web_blur(struct web_doc *d) { d->focus = NULL; }

int web_input(struct web_doc *d, uint32_t ch)
{
    struct node *n = d->focus;
    if (!n || !n->value) return WEB_ACT_NONE;
    size_t len = strlen(n->value);
    if (ch == 8) {
        if (len) n->value[len - (size_t)utf8_prev_len(n->value, n->value + len)] = 0;
        return WEB_ACT_CHANGED;
    }
    if (ch == 13 && n->tag != T_TEXTAREA) {
        d->submit = n;
        return form_of(n) ? WEB_ACT_SUBMIT : WEB_ACT_NONE;
    }
    if (ch == 13) ch = '\n';
    else if (ch < 32 || ch == 127) return WEB_ACT_NONE;
    char enc[4];
    int k = utf8_encode(ch, enc);
    if (len + (size_t)k < VALUE_CAP) {
        memcpy(n->value + len, enc, (size_t)k);
        n->value[len + (size_t)k] = 0;
    }
    return WEB_ACT_CHANGED;
}

static void encode(char *out, size_t cap, size_t *o, const char *s)
{
    for (; *s && *o + 4 < cap; s++) {
        uint8_t c = (uint8_t)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '*') out[(*o)++] = (char)c;
        else if (c == ' ') out[(*o)++] = '+';
        else *o += (size_t)snprintf(out + *o, cap - *o, "%%%02X", c);
    }
    out[*o] = 0;
}

static void pair(struct web_submit *out, size_t *o, const char *name, const char *value)
{
    if (*o && *o + 2 < sizeof(out->body)) out->body[(*o)++] = '&';
    encode(out->body, sizeof(out->body), o, name);
    if (*o + 2 < sizeof(out->body)) out->body[(*o)++] = '=';
    encode(out->body, sizeof(out->body), o, value);
}

bool web_form(struct web_doc *d, struct web_submit *out)
{
    struct node *form = form_of(d->submit);
    if (!form) return false;
    memset(out, 0, sizeof(*out));
    size_t o = 0;
    for (struct node *n = form->first; n; n = next_in(n, form)) {
        if (n->is_text || !is_control(n)) continue;
        const char *name = node_attr(n, "name");
        if (!name || !*name || node_attr(n, "disabled")) continue;
        form_init(n);
        const char *t = input_type(n);
        if (is_button(t)) {
            const char *v = node_attr(n, "value");
            if (n == d->submit) pair(out, &o, name, v ? v : "");
        } else if (!strcasecmp(t, "checkbox") || !strcasecmp(t, "radio")) {
            const char *v = node_attr(n, "value");
            if (n->checked) pair(out, &o, name, v ? v : "on");
        } else if (n->tag == T_SELECT) {
            int c = 0;
            struct node *opt = option_at(n, n->selected, &c);
            if (!opt) continue;
            const char *v = node_attr(opt, "value");
            char text[256];
            size_t len = 0;
            text[0] = 0;
            if (!v) { inner_text(opt, text, sizeof(text), &len, 0); v = text; }
            pair(out, &o, name, v);
        } else if (!strcasecmp(t, "hidden")) {
            const char *v = node_attr(n, "value");
            pair(out, &o, name, v ? v : "");
        } else if (strcasecmp(t, "file")) {
            pair(out, &o, name, n->value ? n->value : "");
        }
    }
    const char *action = node_attr(form, "action"), *method = node_attr(form, "method");
    char target[1024];
    web_resolve_url(d->base, action && *action ? action : d->url, target, sizeof(target));
    out->post = method && !strcasecmp(method, "post");
    char *hash = strchr(target, '#');
    if (hash) *hash = 0;
    if (out->post) {
        strlcpy(out->url, target, sizeof(out->url));
    } else {
        char *q = strchr(target, '?');
        if (q) *q = 0;
        snprintf(out->url, sizeof(out->url), "%s?%s", target, out->body);
    }
    return true;
}

/* ---------------------------------------------------------------- the document */

static bool valid_utf8(const uint8_t *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        uint8_t c = s[i];
        int k = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (!k) return false;
        if (i + (size_t)k > n) return true;                     /* cut off at the end */
        for (int j = 1; j < k; j++) if ((s[i + j] & 0xC0) != 0x80) return false;
        i += (size_t)k;
    }
    return true;
}

static char *from_windows1252(const char *s, size_t n, size_t *out_n)
{
    static const uint16_t high[32] = {
        0x20AC, 0x81, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160, 0x2039, 0x152, 0x8D, 0x17D, 0x8F,
        0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x9D, 0x17E, 0x178,
    };
    char *o = kmalloc(n * 3 + 1);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        k += (size_t)utf8_encode(c >= 0x80 && c < 0xA0 ? high[c - 0x80] : c, o + k);
    }
    o[k] = 0;
    *out_n = k;
    return o;
}

struct web_doc *web_parse(const char *data, size_t len, const char *url, const char *content_type)
{
    struct web_doc *d = kzalloc(sizeof(*d));
    if (!d) return NULL;
    strlcpy(d->url, url, sizeof(d->url));
    strlcpy(d->base, url, sizeof(d->base));
    d->found_op = -1;
    char *converted = NULL;
    if (len >= 3 && !memcmp(data, "\xEF\xBB\xBF", 3)) { data += 3; len -= 3; }
    bool latin = content_type && (strstr_ci(content_type, "8859-1") || strstr_ci(content_type, "1252"));
    if (latin || !valid_utf8((const uint8_t *)data, len)) {
        converted = from_windows1252(data, len, &len);
        if (converted) data = converted;
    }
    bool plain = content_type && *content_type && !strstr_ci(content_type, "html") && !strstr_ci(content_type, "xml");
    if (!content_type || !*content_type) {
        size_t i = 0;
        while (i < len && isspace((unsigned char)data[i])) i++;
        plain = i >= len || data[i] != '<';
    }
    if (plain) {
        html_parse(d, "<body><pre></pre></body>", 24);
        struct node *pre = d->body ? d->body->first : NULL;
        struct node *t = pre ? arena_alloc(&d->mem, sizeof(*t)) : NULL;
        if (t) {
            t->is_text = 1;
            t->image = -1;
            t->text = arena_str(&d->mem, data, len);
            t->len = t->text ? (uint32_t)len : 0;
            t->parent = pre;
            pre->first = pre->last = t;
        }
    } else {
        html_parse(d, data, len);
    }
    kfree(converted);
    d->dirty = true;
    return d;
}

void web_free(struct web_doc *d)
{
    if (!d) return;
    for (struct node *n = d->root; n;) {
        if (n->value) { kfree(n->value); n->value = NULL; }
        if (n->first) { n = n->first; continue; }
        while (n && !n->next) n = n->parent;
        if (n) n = n->next;
    }
    for (int i = 0; i < d->nimages; i++) surface_free(d->images[i].surf);
    kfree(d->ops);
    arena_free(&d->lmem);
    arena_free(&d->mem);
    kfree(d);
}

const char *web_title(struct web_doc *d) { return d->title; }
const char *web_refresh_url(struct web_doc *d) { return d->refresh[0] ? d->refresh : NULL; }
int web_css_count(struct web_doc *d) { return d->ncss; }
const char *web_css_url(struct web_doc *d, int i) { return d->css[i].url; }

void web_add_css(struct web_doc *d, int i, const char *css, size_t len)
{
    if (i < 0 || i >= d->ncss || d->css[i].loaded || !css) return;
    d->css[i].loaded = 1;
    css_parse(d, css, len, d->css_slot[i]);
}

int web_image_count(struct web_doc *d) { return d->nimages; }
const char *web_image_url(struct web_doc *d, int i) { return d->images[i].url; }

void web_set_image(struct web_doc *d, int i, surface_t *img)
{
    if (i < 0 || i >= d->nimages) { surface_free(img); return; }
    surface_free(d->images[i].surf);
    d->images[i].surf = img;
    d->images[i].failed = !img;
    d->dirty = true;
}

/* ---------------------------------------------------------------- addresses */

void web_resolve_url(const char *base, const char *href, char *out, size_t n)
{
    char h[1024];
    while (isspace((unsigned char)*href)) href++;
    size_t k = 0;
    for (const char *p = href; *p && k + 1 < sizeof(h); p++) if (*p != '\n' && *p != '\r' && *p != '\t') h[k++] = *p;
    while (k && h[k - 1] == ' ') k--;
    h[k] = 0;
    /* "scheme:" first: already complete */
    const char *p = h;
    while (isalnum((unsigned char)*p) || *p == '+' || *p == '-' || *p == '.') p++;
    if (*p == ':' && p > h && isalpha((unsigned char)h[0])) { strlcpy(out, h, n); return; }
    const char *scheme_end = strstr(base, "://");
    const char *host = scheme_end ? scheme_end + 3 : base;
    const char *path = strchr(host, '/');
    size_t origin = path ? (size_t)(path - base) : strlen(base);
    char b[1024];
    strlcpy(b, base, sizeof(b));
    char *cut = strchr(b, '#');
    if (cut) *cut = 0;
    if (!h[0]) { strlcpy(out, b, n); return; }
    if (h[0] == '#') { snprintf(out, n, "%s%s", b, h); return; }
    if (h[0] == '/' && h[1] == '/') {
        int sl = scheme_end ? (int)(scheme_end - base) : 4;
        snprintf(out, n, "%.*s:%s", sl, scheme_end ? base : "http", h);
        return;
    }
    cut = strchr(b, '?');
    if (cut) *cut = 0;
    if (h[0] == '?') { snprintf(out, n, "%s%s", b, h); return; }
    /* the path: "/..." from the top, anything else next to the current page */
    char whole[2048];
    if (h[0] == '/') {
        strlcpy(whole, h, sizeof(whole));
    } else {
        const char *bp = origin < strlen(b) ? b + origin : "/";
        const char *slash = strrchr(bp, '/');
        snprintf(whole, sizeof(whole), "%.*s%s", slash ? (int)(slash - bp) + 1 : 0, bp, h);
        if (!slash) snprintf(whole, sizeof(whole), "/%s", h);
    }
    /* take out "." and ".." */
    char *tail = whole;
    while (*tail && *tail != '?' && *tail != '#') tail++;
    char rest[1024] = "";
    strlcpy(rest, tail, sizeof(rest));
    *tail = 0;
    char clean[2048];
    size_t o = 0;
    for (const char *s = whole; *s;) {
        const char *e = strchr(s + 1, '/');
        size_t l = e ? (size_t)(e - s) : strlen(s);             /* "/segment" */
        if (l == 3 && !memcmp(s, "/..", 3)) {
            while (o && clean[--o] != '/') { }
            if (!e && o + 1 < sizeof(clean)) clean[o++] = '/';
        } else if (l == 2 && !memcmp(s, "/.", 2)) {
            if (!e && o + 1 < sizeof(clean)) clean[o++] = '/';
        } else if (o + l < sizeof(clean)) {
            memcpy(clean + o, s, l);
            o += l;
        }
        s += l;
    }
    if (!o) clean[o++] = '/';
    clean[o] = 0;
    snprintf(out, n, "%.*s%s%s", (int)origin, b, clean, rest);
}
